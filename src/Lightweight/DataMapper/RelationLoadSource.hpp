// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../Api.hpp"
#include "../SqlConnectInfo.hpp"
#include "Error.hpp"

#include <cstdint>
#include <memory>
#include <string_view>

namespace Lightweight
{

class DataMapper;

namespace detail
{
    /// Where the lazy relation loaders of a record obtain the data mapper they run their query on.
    ///
    /// Every data mapper carries one and hands it to the loaders it installs, which keep it alive by
    /// shared ownership. @c Borrow() is called from exactly one place: the loader lambdas that
    /// @c DataMapper::ConfigureRelationAutoLoading installs, when a relation is first touched.
    ///
    /// Implementations:
    /// - @c Pool::PoolRelationLoadSource (Pool.hpp) - attached by @c Pool::MakeEntry to every mapper the
    ///   pool creates, via @ref AdoptRelationLoadSource; borrows from that pool.
    /// - @c GlobalPoolLoadSource (DataMapper.cpp) - chosen by @c DataMapper::RelationLoadSourceForLoaders
    ///   for a plain mapper on the default connect info; forwards to @ref GlobalDataMapperPool.
    /// - @c ConnectInfoLoadSource (DataMapper.cpp) - chosen for a plain mapper on any other connect info;
    ///   reconnects from it.
    /// - @c DefaultPinnedLoadSource (DataMapper.cpp) - wraps the first two, see
    ///   @ref PinToDefaultConnectInfo.
    /// - the source @ref MakeUnsharedInMemoryLoadSource makes for each mapper on a private in-memory SQLite
    ///   database, plain or pooled; it never loads, since no other connection reaches that database.
    ///
    /// A record may therefore outlive the mapper - or pool lease - it was read through, and still load its
    /// relations from the same database: a pooled mapper's source borrows from its pool, and a plain
    /// mapper's source reconnects from its connect info.
    class RelationLoadSource
    {
      public:
        RelationLoadSource() = default;
        RelationLoadSource(RelationLoadSource const&) = delete;
        RelationLoadSource(RelationLoadSource&&) = delete;
        RelationLoadSource& operator=(RelationLoadSource const&) = delete;
        RelationLoadSource& operator=(RelationLoadSource&&) = delete;
        virtual ~RelationLoadSource() = default;

        /// Borrows a data mapper for one load.
        ///
        /// Held exclusively until the last copy of the returned pointer is released, which gives the
        /// mapper back to where it came from (a pool, or this source), so no two loads ever share its
        /// connection or statement.
        ///
        /// @return The borrowed mapper (never null); @ref RelationError::Outdated when the records this
        ///         source serves belong to a default connect info the application has switched
        ///         away from; @ref RelationError::QueryFailed when connecting failed.
        [[nodiscard]] virtual RelationResult<std::shared_ptr<DataMapper>> Borrow() = 0;
    };

    /// Whether a mapper connected from @p connectInfo follows the default connect info for its relation loads: it is not a
    /// private in-memory database and equals SqlConnection::DefaultConnectInfo(). The one routing predicate, exported so
    /// the decision is testable without connecting.
    /// @param connectInfo The connect info the mapper was connected from.
    /// @return Whether its relation loads go to the process-wide pool.
    [[nodiscard]] LIGHTWEIGHT_API bool FollowsDefaultConnectInfo(SqlConnectInfo const& connectInfo);

    /// Wraps @p inner, a source that follows the default connect info (a pool), so that it only
    /// serves records read while the default was @p connectInfo.
    ///
    /// @param inner The default-following source to borrow from.
    /// @param connectInfo The connect info the records' mapper was connected from.
    /// @param generation The @ref SqlConnection::DefaultConnectInfoGeneration that connect info was
    ///                   current under; lets an unchanged default skip the comparison.
    /// @return A source whose @c Borrow() reports @ref RelationError::Outdated - without connecting -
    ///         once the default no longer is @p connectInfo.
    [[nodiscard]] LIGHTWEIGHT_API std::shared_ptr<RelationLoadSource> PinToDefaultConnectInfo(
        std::shared_ptr<RelationLoadSource> inner, SqlConnectInfo connectInfo, std::uint32_t generation);

    /// Makes the source of one mapper on a private in-memory database: each Borrow() reports RelationError::QueryFailed
    /// at once and connects nowhere; the first one also warns through SqlLogger::OnWarning with
    /// UnsharedInMemoryLoadMessage, so that touching a relation of every record a mapper read warns once, not once per
    /// record.
    /// @return A new source, for one mapper.
    [[nodiscard]] LIGHTWEIGHT_API std::shared_ptr<RelationLoadSource> MakeUnsharedInMemoryLoadSource();

    /// The warning a source of @ref MakeUnsharedInMemoryLoadSource reports for the first load it refuses.
    inline constexpr std::string_view UnsharedInMemoryLoadMessage =
        "A relation cannot be loaded from a private in-memory SQLite database: every connection to it opens a new, empty "
        "one. Open it as file::memory:?cache=shared (with SqliteOpenFlags::Uri) to share it between connections.";

    /// Makes @p source the relation-load source of @p dataMapper, for the records it reads from now on.
    ///
    /// Used by whatever owns a data mapper on behalf of others - a pool - so that records read through
    /// it load their relations from the same owner.
    ///
    /// @param dataMapper The mapper to configure.
    /// @param source The source its auto-loaders will borrow from; null restores the default choice.
    inline void AdoptRelationLoadSource(DataMapper& dataMapper, std::shared_ptr<RelationLoadSource> source) noexcept;
} // namespace detail

} // namespace Lightweight
