// SPDX-License-Identifier: Apache-2.0

#include "DataMapper.hpp"
#include "Pool.hpp"

#include <atomic>
#include <cstdint>
#include <format>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace Lightweight
{

namespace
{
    /// Relation-load source of a plain mapper connected from the default connect info: loads
    /// borrow from @ref GlobalDataMapperPool. It is reached only when a load actually runs, so merely
    /// reading records neither constructs the pool nor opens its initial connections.
    class GlobalPoolLoadSource final: public detail::RelationLoadSource
    {
      public:
        [[nodiscard]] RelationResult<std::shared_ptr<DataMapper>> Borrow() override
        {
            return GlobalDataMapperPool().LoadSourceForRelations()->Borrow();
        }

        /// @return The one instance, shared by every such mapper.
        [[nodiscard]] static std::shared_ptr<detail::RelationLoadSource> const& Instance()
        {
            static auto const instance =
                std::shared_ptr<detail::RelationLoadSource> { std::make_shared<GlobalPoolLoadSource>() };
            return instance;
        }
    };

    /// Serves loads from a default-following source (a pool) only while the default is still the
    /// connect info the records were read with; once the application switched it, reports
    /// @ref RelationError::Outdated without connecting anywhere.
    class DefaultPinnedLoadSource final: public detail::RelationLoadSource
    {
      public:
        DefaultPinnedLoadSource(std::shared_ptr<detail::RelationLoadSource> inner,
                                SqlConnectInfo connectInfo,
                                std::uint32_t generation) noexcept:
            _inner { std::move(inner) },
            _connectInfo { std::move(connectInfo) },
            _generation { generation }
        {
        }

        [[nodiscard]] RelationResult<std::shared_ptr<DataMapper>> Borrow() override
        {
            // The generation spares the comparison while the default is untouched; switching away and
            // back again leaves the same connect info, and the same database, so that still loads.
            if (SqlConnection::DefaultConnectInfoGeneration() != _generation
                && SqlConnection::DefaultConnectInfo() != _connectInfo)
                return std::unexpected { RelationError::Outdated };

            // A switch between the check above and the borrow would hand out a connection to the new
            // database; the connection itself says which one it is.
            return _inner->Borrow().and_then(
                [this](std::shared_ptr<DataMapper> borrowed) -> RelationResult<std::shared_ptr<DataMapper>> {
                    if (borrowed->Connection().ConnectInfo() != _connectInfo)
                        return std::unexpected { RelationError::Outdated };
                    return borrowed;
                });
        }

      private:
        std::shared_ptr<detail::RelationLoadSource> _inner;
        SqlConnectInfo _connectInfo;
        std::uint32_t _generation;
    };

    /// Relation-load source of one mapper on a private in-memory SQLite database. No other connection
    /// reaches that database: a new one opens another, empty database - or, taken from a pool, one
    /// holding rows of its own. So every load fails at once and connects nowhere; the first one says why.
    class UnsharedInMemorySource final: public detail::RelationLoadSource
    {
      public:
        [[nodiscard]] RelationResult<std::shared_ptr<DataMapper>> Borrow() override
        {
            if (!_warned.exchange(true, std::memory_order_relaxed))
                SqlLogger::GetLogger().OnWarning(detail::UnsharedInMemoryLoadMessage);
            return std::unexpected { RelationError::QueryFailed };
        }

      private:
        /// Whether a load was refused already, so that the warning is not repeated; loads may run on any thread.
        std::atomic<bool> _warned { false };
    };

    /// Relation-load source of a plain (non-pooled) mapper connected from a connect info other than
    /// the current default: loads reconnect from it, so a record read from a second database
    /// resolves its relations there too.
    ///
    /// Connections are kept for reuse between loads. An idle mapper does not hold its source (the
    /// records do), which is what keeps the two from owning each other.
    class ConnectInfoLoadSource final:
        public detail::RelationLoadSource,
        public std::enable_shared_from_this<ConnectInfoLoadSource>
    {
      public:
        explicit ConnectInfoLoadSource(SqlConnectInfo connectInfo):
            _connectInfo { std::move(connectInfo) }
        {
        }

        [[nodiscard]] RelationResult<std::shared_ptr<DataMapper>> Borrow() override
        {
            auto mapper = TakeIdle();
            if (!mapper)
            {
                try
                {
                    mapper = std::make_unique<DataMapper>(_connectInfo);
                }
                catch (std::exception const& error)
                {
                    {
                        auto const lock = std::scoped_lock { _mutex };
                        --_outstanding;
                    }
                    SqlLogger::GetLogger().OnWarning(std::format("Connecting for a relation load failed: {}", error.what()));
                    return std::unexpected { RelationError::QueryFailed };
                }
            }
            detail::AdoptRelationLoadSource(*mapper, shared_from_this());
            // Should allocating the control block fail, the deleter still runs, so the mapper comes back.
            return std::shared_ptr<DataMapper> { mapper.release(),
                                                 [self = shared_from_this()](DataMapper* borrowed) noexcept {
                                                     self->GiveBack(std::unique_ptr<DataMapper> { borrowed });
                                                 } };
        }

      private:
        /// Counts the mapper about to be lent, and reserves room for it to come back: every lent mapper
        /// has an idle slot waiting, so @ref GiveBack - run from a deleter - never has to allocate.
        ///
        /// Idle connections the driver reports dead (the server restarted, the network dropped) are
        /// discarded rather than lent, the way the pool's validate-on-borrow does it; otherwise every
        /// later load through this source would fail on them for as long as its records live.
        [[nodiscard]] std::unique_ptr<DataMapper> TakeIdle()
        {
            auto dead = std::vector<std::unique_ptr<DataMapper>> {}; // disconnected after the lock is released
            auto const lock = std::scoped_lock { _mutex };
            _idle.reserve(_idle.size() + _outstanding + 1);
            ++_outstanding;
            while (!_idle.empty())
            {
                auto mapper = std::move(_idle.back());
                _idle.pop_back();
                if (mapper->Connection().IsAlive())
                    return mapper;
                dead.push_back(std::move(mapper));
            }
            return nullptr;
        }

        void GiveBack(std::unique_ptr<DataMapper> mapper) noexcept
        {
            detail::AdoptRelationLoadSource(*mapper, nullptr); // see the class comment
            auto const lock = std::scoped_lock { _mutex };
            --_outstanding;
            _idle.push_back(std::move(mapper)); // within the capacity TakeIdle() reserved
        }

        SqlConnectInfo _connectInfo;
        std::mutex _mutex;
        std::vector<std::unique_ptr<DataMapper>> _idle;
        std::size_t _outstanding {};
    };
} // namespace

bool detail::FollowsDefaultConnectInfo(SqlConnectInfo const& connectInfo)
{
    return !IsPrivateInMemoryDatabase(connectInfo) && connectInfo == SqlConnection::DefaultConnectInfo();
}

std::shared_ptr<detail::RelationLoadSource> detail::PinToDefaultConnectInfo(std::shared_ptr<RelationLoadSource> inner,
                                                                            SqlConnectInfo connectInfo,
                                                                            std::uint32_t generation)
{
    return std::make_shared<DefaultPinnedLoadSource>(std::move(inner), std::move(connectInfo), generation);
}

std::shared_ptr<detail::RelationLoadSource> detail::MakeUnsharedInMemoryLoadSource()
{
    return std::make_shared<UnsharedInMemorySource>();
}

std::shared_ptr<detail::RelationLoadSource> const& DataMapper::RelationLoadSourceForLoaders()
{
    if (!_relationLoadSource)
    {
        auto const& connectInfo = _connection.ConnectInfo();
        // Read before the default connect info, as everywhere else: a switch in between can only make
        // the pin look stale early (one comparison per load), never current late.
        auto const generation = SqlConnection::DefaultConnectInfoGeneration();
        if (IsPrivateInMemoryDatabase(connectInfo))
            _relationLoadSource = detail::MakeUnsharedInMemoryLoadSource();
        else if (detail::FollowsDefaultConnectInfo(connectInfo))
            _relationLoadSource = detail::PinToDefaultConnectInfo(GlobalPoolLoadSource::Instance(), connectInfo, generation);
        else
            _relationLoadSource = std::make_shared<ConnectInfoLoadSource>(connectInfo);
    }
    return _relationLoadSource;
}

} // namespace Lightweight
