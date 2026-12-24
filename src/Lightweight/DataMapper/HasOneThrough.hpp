// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../SqlStatement.hpp"
#include "../Utils.hpp"
#include "Error.hpp"
#include "Record.hpp"

#include <compare>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>

namespace Lightweight
{

/// @brief Represents a one-to-one relationship through a join table.
///
/// The `OtherTable` parameter is the record reached through the join table.
/// The `ThroughSpec` parameter is the join table, which references the current record. It is named
/// with the @ref Through marker, so that the reader can tell it apart from the referenced record:
///
/// @code
/// struct Account;
/// struct AccountHistory;
/// struct Supplier
/// {
///     Field<int, PrimaryKey::AutoAssign> id;
///     HasOneThrough<AccountHistory, Through<Account>> accountHistory;
/// };
/// @endcode
///
/// Both foreign keys are located by matching the relationship *type*. When either record holds more
/// than one foreign key into the same table, name the column to single one out - see
/// the RelationSelector concept and the example on @ref HasManyThrough.
///
/// @tparam OtherTable The record type reached through the join table.
/// @tparam ThroughSpec The join record, wrapped as `Through<T>`. Naming the record bare is deprecated.
/// @tparam TheOwnerSelector Singles out the join record's foreign key pointing at the *owning* record.
/// @tparam TheThroughSelector Singles out @p OtherTable's foreign key pointing at the join record.
///
/// @see DataMapper, Field, HasManyThrough, Through, RelationSelector
/// @ingroup DataMapper
template <typename OtherTable,
          typename ThroughSpec,
          auto TheOwnerSelector = AutoDetectRelation,
          auto TheThroughSelector = AutoDetectRelation>
class HasOneThrough
{
    static_assert(RelationSelector<TheOwnerSelector> && RelationSelector<TheThroughSelector>,
                  "The selector template arguments of HasOneThrough must be foreign key column names "
                  "(a SqlRealName) or std::nullopt to resolve the relationship automatically.");

    static_assert(!IsThrough<OtherTable>,
                  "The referenced record of HasOneThrough must not be wrapped in Through<>, "
                  "only the join record is.");

  public:
    /// The record type of the "through" side of the relationship.
    using ThroughRecord = ThroughRecordOf<ThroughSpec>;

    /// The record type of the "Other" side of the relationship.
    using ReferencedRecord = OtherTable;

    /// Singles out the join record's foreign key pointing at the record owning this relationship.
    static constexpr auto OwnerSelector = TheOwnerSelector;

    /// Singles out @ref ReferencedRecord's foreign key pointing at @ref ThroughRecord.
    static constexpr auto ThroughSelector = TheThroughSelector;

    /// Emplaces the given record into this relationship.
    LIGHTWEIGHT_FORCE_INLINE constexpr void EmplaceRecord(std::shared_ptr<ReferencedRecord> record)
    {
        _record = std::move(record);
        _loadError.reset();
    }

    /// @brief Retrieves the record in this relationship, loading it on first access.
    ///
    /// Never throws for an unavailable record: the reason comes back as the error instead.
    ///
    /// @return The record; or @ref RelationError::NotFound when there is none,
    ///         @ref RelationError::NotConfigured when there is no loader (a hand-built record, or one read
    ///         with `loadRelations = false`), @ref RelationError::Outdated when the default connection
    ///         string changed since the record was read, @ref RelationError::QueryFailed when the load
    ///         query failed.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE RelationResult<std::reference_wrapper<ReferencedRecord>> Record()
    {
        return Load().transform([this] { return std::reference_wrapper<ReferencedRecord> { *_record }; });
    }

    /// @copydoc Record()
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE RelationResult<std::reference_wrapper<ReferencedRecord const>> Record() const
    {
        return Load().transform([this] { return std::reference_wrapper<ReferencedRecord const> { *_record }; });
    }

    /// Checks if the record is loaded.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE constexpr bool IsLoaded() const noexcept
    {
        return _record.get() != nullptr;
    }

    /// Unloads the record from memory, so the next access loads it again.
    LIGHTWEIGHT_FORCE_INLINE void Unload() noexcept
    {
        _record.reset();
        _loadError.reset();
    }

    /// @brief Retrieves the record in this relationship, loading it on first access.
    /// @throws SqlRequireLoadedError The record is unavailable; @ref Record() reports why without throwing.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE ReferencedRecord& operator*()
    {
        LoadOrThrow();
        return *_record;
    }

    /// @copydoc operator*()
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE ReferencedRecord const& operator*() const
    {
        LoadOrThrow();
        return *_record;
    }

    /// @brief Retrieves the record in this relationship, loading it on first access.
    /// @throws SqlRequireLoadedError The record is unavailable; @ref Record() reports why without throwing.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE ReferencedRecord* operator->()
    {
        LoadOrThrow();
        return _record.get();
    }

    /// @copydoc operator->()
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE ReferencedRecord const* operator->() const
    {
        LoadOrThrow();
        return _record.get();
    }

    /// Default three-way comparison operator.
    std::weak_ordering operator<=>(HasOneThrough const& other) const noexcept = default;

    /// Carries the deferred load, installed by the DataMapper.
    struct Loader
    {
        /// Loads the referenced record: @ref RelationError::NotFound when there is none.
        std::function<RelationResult<std::shared_ptr<ReferencedRecord>>()> loadReference {};

        /// Loaders carry no comparable state of their own, so any two are considered equivalent.
        std::weak_ordering operator<=>(Loader const& /*other*/) const noexcept
        {
            return std::weak_ordering::equivalent;
        }

        /// Loaders carry no comparable state of their own, so any two compare equal. Without this operator
        /// the defaulted comparison of the enclosing class is deleted.
        bool operator==(Loader const& /*other*/) const noexcept
        {
            return true;
        }
    };

    /// Used internally to configure on-demand loading of the record.
    void SetAutoLoader(Loader loader)
    {
        _loader = std::move(loader);
    }

  private:
    /// Loads the record unless it already is, or its unavailability is already known.
    ///
    /// @ref RelationError::NotFound and @ref RelationError::Outdated are remembered until the record is
    /// emplaced or unloaded; a failed query is retried on the next access.
    [[nodiscard]] RelationResult<void> Load() const
    {
        if (IsLoaded())
            return {};
        if (_loadError)
            return std::unexpected { *_loadError };
        if (!_loader.loadReference)
            return std::unexpected { RelationError::NotConfigured };

        auto loaded = _loader.loadReference();
        if (!loaded)
        {
            if (loaded.error() != RelationError::QueryFailed)
                _loadError = loaded.error();
            return std::unexpected { loaded.error() };
        }
        _record = std::move(*loaded);
        return {};
    }

    void LoadOrThrow() const
    {
        if (auto const loaded = Load(); !loaded)
            throw SqlRequireLoadedError(Reflection::TypeNameOf<std::remove_cvref_t<decltype(*this)>>, loaded.error());
    }

    Loader _loader {};

    // We use shared_ptr to not require ReferencedRecord to be declared before HasOneThrough.
    mutable std::shared_ptr<ReferencedRecord> _record {};
    mutable std::optional<RelationError> _loadError {};
};

namespace detail
{
    template <typename T>
    struct IsHasOneThrough: std::false_type
    {
    };

    template <typename OtherTable, typename ThroughSpec, auto OwnerSelector, auto ThroughSelector>
    struct IsHasOneThrough<HasOneThrough<OtherTable, ThroughSpec, OwnerSelector, ThroughSelector>>: std::true_type
    {
    };
} // namespace detail

template <typename T>
constexpr bool IsHasOneThrough = detail::IsHasOneThrough<std::remove_cvref_t<T>>::value;

} // namespace Lightweight
