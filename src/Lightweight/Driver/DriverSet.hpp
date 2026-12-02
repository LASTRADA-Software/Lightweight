// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../Api.hpp"
#include "Concept.hpp"

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    #include "Odbc/Connection.hpp"
    #include "Odbc/Handles.hpp"
    #include "Odbc/Statement.hpp"
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    #include "Sqlite3/Connection.hpp"
    #include "Sqlite3/Handles.hpp"
    #include "Sqlite3/Statement.hpp"
#endif

#include <array>
#include <concepts>
#include <cstddef>
#include <functional>
#include <type_traits>
#include <utility>
#include <variant>

namespace Lightweight::Driver
{

namespace detail
{
    /// @brief A compile-time list of drivers.
    template <SqlDriver... Drivers>
    struct DriverList
    {
    };

    /// @brief Concatenates driver lists.
    template <typename... Lists>
    struct ConcatDriverLists;

    template <>
    struct ConcatDriverLists<>
    {
        using Type = DriverList<>;
    };

    template <SqlDriver... Drivers>
    struct ConcatDriverLists<DriverList<Drivers...>>
    {
        using Type = DriverList<Drivers...>;
    };

    template <SqlDriver... First, SqlDriver... Second, typename... Rest>
    struct ConcatDriverLists<DriverList<First...>, DriverList<Second...>, Rest...>
    {
        using Type = ConcatDriverLists<DriverList<First..., Second...>, Rest...>::Type;
    };

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// The ODBC driver, if enabled.
    using OdbcDrivers = DriverList<Odbc::Driver>;
#else
    using OdbcDrivers = DriverList<>;
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// The native SQLite3 driver, if enabled.
    using Sqlite3Drivers = DriverList<Sqlite3::Driver>;
#else
    using Sqlite3Drivers = DriverList<>;
#endif

    /// The drivers this library was built with, in @ref SqlDriverId order.
    using EnabledDrivers = ConcatDriverLists<OdbcDrivers, Sqlite3Drivers>::Type;

    // The traits over a driver list that the binder concepts and templates instantiate are function templates deduced
    // from the list, not class templates with partial specializations: an application importing the Lightweight module
    // instantiates them for its own types, and GCC 14 does not find a partial specialization from the module's global
    // module fragment there (it reported the primary template as incomplete). The lists the library itself names
    // (ConcatDriverLists, HandleFor, and BasicHandle<Role, D> for a single driver) are instantiated inside the module,
    // through the non-dependent StatementHandle and ConnectionHandle, and keep their partial specializations; the
    // importer only instantiates member templates (Visit) of those already instantiated classes.

    /// @brief Whether @p Trait holds for the statement handle struct of at least one driver of @p drivers.
    /// @return The disjunction over the drivers; @c false for an empty list.
    template <template <typename> typename Trait, typename... Drivers>
    constexpr bool AnyStatementOf(DriverList<Drivers...> /*drivers*/) noexcept
    {
        return (Trait<typename Drivers::Statement>::value || ...);
    }

    /// @brief Selects a driver's statement handle struct.
    struct StatementRole
    {
        /// The handle struct of driver @p D.
        template <SqlDriver D>
        using Type = D::Statement;
    };

    /// @brief Selects a driver's connection handle struct.
    struct ConnectionRole
    {
        /// The handle struct of driver @p D.
        template <SqlDriver D>
        using Type = D::Connection;
    };

    /// @brief The driver among an empty list whose @p Role handle struct is @p Struct: none.
    /// @return @c std::type_identity<void>.
    template <typename Role, typename Struct>
    constexpr auto FindDriverOf(DriverList<> /*drivers*/) noexcept -> std::type_identity<void>
    {
        return {};
    }

    /// @brief The driver among @p D and @p Rest whose @p Role handle struct is @p Struct.
    /// @return @c std::type_identity of that driver, or of @c void if there is none.
    template <typename Role, typename Struct, typename D, typename... Rest>
    constexpr auto FindDriverOf(DriverList<D, Rest...> /*drivers*/) noexcept
    {
        if constexpr (std::same_as<Struct, typename Role::template Type<D>>)
            return std::type_identity<D> {};
        else
            return FindDriverOf<Role, Struct>(DriverList<Rest...> {});
    }

    /// @brief The driver among @p List whose statement handle struct is @p StatementStruct; @c void if none.
    template <typename StatementStruct, typename List>
    using DriverOfStatement = decltype(FindDriverOf<StatementRole, StatementStruct>(List {}))::type;

    /// @brief The driver among @p List whose connection handle struct is @p ConnectionStruct; @c void if none.
    template <typename ConnectionStruct, typename List>
    using DriverOfConnection = decltype(FindDriverOf<ConnectionRole, ConnectionStruct>(List {}))::type;

    /// @brief Whether @p StatementStruct is the statement handle struct of an enabled driver.
    template <typename StatementStruct>
    concept EnabledStatementStruct =
        !std::is_void_v<DriverOfStatement<std::remove_const_t<StatementStruct>, EnabledDrivers>>;

    /// @brief The enabled driver whose statement handle struct is @p StatementStruct (possibly const).
    template <EnabledStatementStruct StatementStruct>
    using DriverOfStatementT = DriverOfStatement<std::remove_const_t<StatementStruct>, EnabledDrivers>;

    /// @brief A tagged handle: always one of @p Drivers' handle structs for @p Role.
    ///
    /// The handle is bound to exactly one driver at all times; "empty" means its struct holds no native
    /// resource (it equals the value-initialized struct), not that it holds no driver. The handle never
    /// owns or frees what it holds; its owner does. Moving leaves the source empty, bound to the same driver.
    template <typename Role, SqlDriver... Drivers>
    class BasicHandle;

    /// @brief The single-driver handle: just the driver's struct, with no tag.
    ///
    /// @ref Visit is a direct call and the handle is exactly the size of the struct.
    template <typename Role, SqlDriver D>
    class BasicHandle<Role, D>
    {
      public:
        /// The handle struct held.
        using Value = Role::template Type<D>;

        /// Constructs an empty handle.
        BasicHandle() noexcept = default;

        /// @brief Constructs a handle holding @p value.
        /// @param value The driver's handle struct; a value-initialized one makes an empty handle.
        explicit BasicHandle(Value value) noexcept:
            m_value { value }
        {
        }

        BasicHandle(BasicHandle const&) = delete;
        BasicHandle& operator=(BasicHandle const&) = delete;

        /// Takes over what @p other holds, leaving @p other empty.
        BasicHandle(BasicHandle&& other) noexcept:
            m_value { std::exchange(other.m_value, Value {}) }
        {
        }

        /// Takes over what @p other holds, leaving @p other empty. What this handle held is forgotten.
        BasicHandle& operator=(BasicHandle&& other) noexcept
        {
            m_value = std::exchange(other.m_value, Value {});
            return *this;
        }

        ~BasicHandle() noexcept = default;

        /// @return Whether the held struct holds no native resource, i.e. equals a value-initialized one.
        [[nodiscard]] bool IsEmpty() const noexcept
        {
            return m_value == Value {};
        }

        /// Forgets the native resource the handle holds, without freeing it. The driver is kept.
        void Reset() noexcept
        {
            m_value = Value {};
        }

        /// @brief The id of the driver the handle is bound to.
        ///
        /// Non-static like the several-drivers handle's, so callers spell it the same for either handle.
        /// @return The driver's id; valid on an empty handle too.
        [[nodiscard]] constexpr SqlDriverId DriverId() const noexcept
        {
            return D::Id;
        }

        /// @brief Calls @p f with the held driver struct; valid on an empty handle too.
        /// @param f The callable; it is invoked with a reference to the struct.
        /// @return What @p f returns.
        template <typename F>
        LIGHTWEIGHT_FORCE_INLINE decltype(auto) Visit(F&& f)
        {
            return std::invoke(std::forward<F>(f), m_value);
        }

        /// @copydoc Visit(F&&)
        template <typename F>
        LIGHTWEIGHT_FORCE_INLINE decltype(auto) Visit(F&& f) const
        {
            return std::invoke(std::forward<F>(f), m_value);
        }

      private:
        Value m_value {};
    };

    /// @brief The several-drivers handle: a tag and the struct of the driver it names.
    ///
    /// @ref Visit branches on the tag; there is no function-pointer table. A default-constructed handle is
    /// bound to the first driver.
    template <typename Role, SqlDriver... Drivers>
    class BasicHandle
    {
        static_assert(sizeof...(Drivers) > 1, "The single-driver handle is the partial specialization above.");

        using Storage = std::variant<typename Role::template Type<Drivers>...>;

      public:
        /// Constructs an empty handle bound to the first driver.
        BasicHandle() noexcept = default;

        /// @brief Constructs a handle bound to @p value's driver, holding @p value.
        /// @param value One driver's handle struct; a value-initialized one makes an empty handle for
        ///              that driver.
        template <typename Value>
            requires((std::same_as<Value, typename Role::template Type<Drivers>> || ...))
        explicit BasicHandle(Value value) noexcept:
            m_storage { std::in_place_type<Value>, value }
        {
        }

        BasicHandle(BasicHandle const&) = delete;
        BasicHandle& operator=(BasicHandle const&) = delete;

        /// Takes over what @p other holds, leaving @p other empty and bound to the same driver.
        BasicHandle(BasicHandle&& other) noexcept:
            m_storage { other.m_storage }
        {
            other.Reset();
        }

        /// Takes over what @p other holds, leaving @p other empty and bound to the same driver. What this
        /// handle held is forgotten.
        BasicHandle& operator=(BasicHandle&& other) noexcept
        {
            if (this == &other)
                return *this;
            m_storage = other.m_storage;
            other.Reset();
            return *this;
        }

        ~BasicHandle() noexcept = default;

        /// @return Whether the held struct holds no native resource, i.e. equals a value-initialized one.
        [[nodiscard]] bool IsEmpty() const noexcept
        {
            return Visit([](auto const& value) { return value == std::remove_cvref_t<decltype(value)> {}; });
        }

        /// Forgets the native resource the handle holds, without freeing it. The driver is kept.
        void Reset() noexcept
        {
            Visit([](auto& value) { value = std::remove_cvref_t<decltype(value)> {}; });
        }

        /// @return The id of the driver the handle is bound to; valid on an empty handle too.
        [[nodiscard]] SqlDriverId DriverId() const noexcept
        {
            static constexpr auto ids = std::array<SqlDriverId, sizeof...(Drivers)> { Drivers::Id... };
            return ids[m_storage.index()];
        }

        /// @brief Calls @p f with the held driver struct; valid on an empty handle too.
        /// @param f The callable; it is invoked with a reference to the struct, whichever driver's it is.
        /// @return What @p f returns; it must return the same type for every driver.
        template <typename F>
        [[nodiscard]] decltype(auto) Visit(F&& f)
        {
            return Dispatch<0>(m_storage, std::forward<F>(f));
        }

        /// @copydoc Visit(F&&)
        template <typename F>
        [[nodiscard]] decltype(auto) Visit(F&& f) const
        {
            return Dispatch<0>(m_storage, std::forward<F>(f));
        }

      private:
        /// Compares the tag with alternative @p I, and either calls @p f with it or tries the next one.
        /// The last alternative needs no comparison: the storage always holds one of them.
        template <std::size_t I, typename S, typename F>
        static decltype(auto) Dispatch(S& storage, F&& f)
        {
            if constexpr (I + 1 == sizeof...(Drivers))
                return std::invoke(std::forward<F>(f), *std::get_if<I>(&storage));
            else
            {
                if (storage.index() == I)
                    return std::invoke(std::forward<F>(f), *std::get_if<I>(&storage));
                return Dispatch<I + 1>(storage, std::forward<F>(f));
            }
        }

        Storage m_storage {};
    };

    /// @brief The tagged handle type for @p Role over the drivers in @p List.
    template <typename Role, typename List>
    struct HandleFor;

    template <typename Role, SqlDriver... Drivers>
    struct HandleFor<Role, DriverList<Drivers...>>
    {
        static_assert(sizeof...(Drivers) > 0, "The library must be built with at least one driver.");
        using Type = BasicHandle<Role, Drivers...>;
    };
} // namespace detail

/// @brief Whether @p Trait holds for the statement handle struct of at least one enabled driver.
///
/// @p Trait is a class template over a statement handle struct with a @c bool member @c value, e.g. "the
/// binder of some type provides an input parameter function for this statement struct". A binder concept
/// asks for at least one driver rather than all of them, so that a type only one driver can bind (such as
/// an ODBC-only raw column) is still a binder there.
template <template <typename> typename Trait>
inline constexpr bool AnyEnabledStatement = detail::AnyStatementOf<Trait>(detail::EnabledDrivers {});

/// @brief A statement's tagged driver handle: always one enabled driver's @c Statement struct, possibly empty.
///
/// With one enabled driver it is exactly that driver's struct; it never owns or frees the handle.
using StatementHandle = detail::HandleFor<detail::StatementRole, detail::EnabledDrivers>::Type;

/// @brief A connection's tagged driver handle: always one enabled driver's @c Connection struct, possibly empty.
///
/// With one enabled driver it is exactly that driver's struct; it never owns or frees the handle.
using ConnectionHandle = detail::HandleFor<detail::ConnectionRole, detail::EnabledDrivers>::Type;

/// @brief Calls @p f with the driver struct @p handle holds, by reference.
/// @param handle The handle; it may be empty, @p f then sees the value-initialized struct of its driver.
/// @param f The callable.
/// @return What @p f returns.
template <typename F>
inline LIGHTWEIGHT_FORCE_INLINE decltype(auto) Visit(StatementHandle& handle, F&& f)
{
    return handle.Visit(std::forward<F>(f));
}

/// @copydoc Visit(StatementHandle&, F&&)
template <typename F>
inline LIGHTWEIGHT_FORCE_INLINE decltype(auto) Visit(StatementHandle const& handle, F&& f)
{
    return handle.Visit(std::forward<F>(f));
}

/// @copydoc Visit(StatementHandle&, F&&)
template <typename F>
inline LIGHTWEIGHT_FORCE_INLINE decltype(auto) Visit(ConnectionHandle& handle, F&& f)
{
    return handle.Visit(std::forward<F>(f));
}

/// @copydoc Visit(StatementHandle&, F&&)
template <typename F>
inline LIGHTWEIGHT_FORCE_INLINE decltype(auto) Visit(ConnectionHandle const& handle, F&& f)
{
    return handle.Visit(std::forward<F>(f));
}

} // namespace Lightweight::Driver
