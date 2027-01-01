// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../Api.hpp"
#include "../Driver/DriverSet.hpp"

// The ODBC overloads of the leaf binders reach the driver's API through these.
// See SqlOdbcPrelude.hpp's header comment for why this replaces a direct <Windows.h> include.
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    #include "../Driver/Odbc/Diagnostics.hpp"
    #include "../Driver/Odbc/SqlOdbcPrelude.hpp"
#endif

#include "../SqlBindingTypes.hpp"
#include "../SqlError.hpp"
#include "../SqlServerType.hpp"

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <typeinfo>
#include <utility>

namespace Lightweight
{

/// @defgroup DataTypes Data Types
///
/// @brief Special purpose data types for SQL data binding.

/// @brief A step a binder plans to run before every fetch into the output column it binds.
///
/// Plain data rather than a type-erased callable, so planning one never allocates, not even when a
/// column is bound anew for every row. @ref run receives the step itself (so it can update
/// @ref boundData and @ref boundSize) and the statement the column is bound on. Only a driver whose bound
/// columns are filled by the driver itself plans one (the ODBC driver's binders); the native SQLite3 driver
/// reads every bound column afresh for each row and plans none.
struct SqlOutputColumnPreFetch
{
    /// Runs the step. Returns @c SqlResult::Success, or the failing result (the fetch then fails with it).
    SqlResult (*run)(SqlOutputColumnPreFetch& step, Driver::StatementHandle& statement) = nullptr;
    /// The bound object the step works on.
    void* target = nullptr;
    /// The column's length/indicator buffer.
    SqlIndicator* indicator = nullptr;
    /// The storage the column is currently bound to.
    void const* boundData = nullptr;
    /// The element count the column is currently bound with.
    std::size_t boundSize = 0;
    /// The 1-based column index.
    SqlColumnIndex column = 0;
    /// The driver's C type code the column is bound as.
    std::int16_t cType = 0;
};

namespace detail
{
    /// @brief Elements a growable container is bound with at least, where the driver can read a bound
    /// column again (see @ref SqlDataBinderCallback::MinimumOutputColumnSize).
    inline constexpr std::size_t DefaultBoundColumnSize = 255;

    /// @brief Throws SQLSTATE 22003 for a value of column @p column that the variable it is read into cannot
    /// hold, as a driver that checks the range reports it.
    /// @param column The 1-based column index.
    /// @param value The value as read.
    /// @param lowest The smallest value the variable accepts.
    /// @param highest The largest value the variable accepts.
    template <typename Value, typename Bound>
    [[noreturn]] void ThrowNumericValueOutOfRange(SqlColumnIndex column, Value value, Bound lowest, Bound highest)
    {
        throw SqlException(SqlErrorInfo {
            .nativeErrorCode = 0,
            .sqlState = "22003",
            .message = std::format(
                "Numeric value out of range: column {} holds {}, outside [{}, {}].", column, value, lowest, highest),
        });
    }

    /// @brief Whether @p serverType's driver may report a boolean true as -1; forwards to
    /// @c SqlQueryFormatter::BooleanTrueMayBeMinusOne.
    /// @param serverType The backend.
    /// @return The formatter's answer; @c false for a backend without a formatter.
    [[nodiscard]] LIGHTWEIGHT_API bool BooleanTrueMayBeMinusOne(SqlServerType serverType) noexcept;

    /// @brief The @c bool a number read for a @c bool stands for: 0 is @c false, 1 is @c true, and -1 is @c true
    /// where @p minusOneIsTrue (a driver that reports a boolean true as -1).
    /// @param value The number.
    /// @param column The 1-based column index, for the error.
    /// @param minusOneIsTrue Whether -1 is the dialect's form of a boolean true.
    /// @return The @c bool.
    /// @throws SqlException 22003 for any other number, as SQL Server's driver fails it.
    [[nodiscard]] inline bool BoolFromInteger(std::int64_t value, SqlColumnIndex column, bool minusOneIsTrue)
    {
        if (value == 1 || (value == -1 && minusOneIsTrue))
            return true;
        if (value != 0)
            ThrowNumericValueOutOfRange(column, value, minusOneIsTrue ? -1 : 0, 1);
        return false;
    }

    /// @brief The @c bool a floating-point number read for a @c bool stands for, as ODBC converts a number to
    /// @c SQL_C_BIT: its integral part where the number is in [0, 2).
    /// @param value The number.
    /// @param column The 1-based column index, for the error.
    /// @return The @c bool.
    /// @throws SqlException 22003 for a number outside [0, 2) or NaN.
    [[nodiscard]] inline bool BoolFromFloatingPoint(double value, SqlColumnIndex column)
    {
        if (!(value >= 0.0 && value < 2.0))
            ThrowNumericValueOutOfRange(column, value, 0, 1);
        return value >= 1.0;
    }

    /// @brief Whether @p serverType's driver converts the @c int8_t and @c uint32_t C types over their full
    /// range; forwards to @c SqlQueryFormatter::ConvertsNarrowIntegerCTypes, which the binders cannot include.
    /// @param serverType The backend.
    /// @return @c true where those binders bind in place; @c false where they stage a wider C type.
    [[nodiscard]] LIGHTWEIGHT_API bool ConvertsNarrowIntegerCTypes(SqlServerType serverType) noexcept;

    /// @brief Whether @p serverType's driver reports a cell its column type cannot convert as NULL; forwards to
    /// @c SqlQueryFormatter::ReportsUnconvertibleCellsAsNull.
    /// @param serverType The backend.
    /// @return The formatter's answer; @c false for a backend without a formatter.
    [[nodiscard]] LIGHTWEIGHT_API bool ReportsUnconvertibleCellsAsNull(SqlServerType serverType) noexcept;
} // namespace detail

/// The staging a statement keeps for one bound output column whose binder converts a staged value per row (see
/// @c SqlDataBinderCallback::ProvideOutputColumnStaging): the value the driver writes, and what the binder's
/// post-fetch step needs to convert it.
struct SqlOutputColumnStaging
{
    alignas(std::int64_t) std::array<std::byte, sizeof(std::int64_t)> value {}; //!< The value the driver writes.
    void* target = nullptr;                                                     //!< The bound variable.
    SqlIndicator* indicator = nullptr;                                          //!< The column's indicator.
    SqlColumnIndex column = 0;                                                  //!< The 1-based column index.
    std::uint8_t kind = 0;                 //!< Which C type the binder bound, in the binder's own terms.
    bool booleanTrueMayBeMinusOne = false; //!< The dialect's form of a boolean true, for the @c bool binder.
};

/// Callback interface for SqlDataBinder to allow post-processing of output columns.
///
/// This is needed because the SQLBindCol() function does not allow to specify a callback function to be called
/// after the data has been fetched from the database. This is needed to trim strings to the correct size, for
/// example.
class LIGHTWEIGHT_API SqlDataBinderCallback
{
  public:
    /// Default constructor.
    SqlDataBinderCallback() = default;
    /// Default move constructor.
    SqlDataBinderCallback(SqlDataBinderCallback&&) = default;
    /// Default copy constructor.
    SqlDataBinderCallback(SqlDataBinderCallback const&) = default;
    /// Default move assignment operator.
    SqlDataBinderCallback& operator=(SqlDataBinderCallback&&) = default;
    /// Default copy assignment operator.
    SqlDataBinderCallback& operator=(SqlDataBinderCallback const&) = default;

    virtual ~SqlDataBinderCallback() = default;

    /// Plans a callback to be called after the statement has been executed.
    ///
    /// @see SqlDataBinder::PostExecute()
    virtual void PlanPostExecuteCallback(std::function<void()>&&) = 0;

    /// Keeps @p buffer alive for as long as input parameter @p column stays bound to it.
    ///
    /// An input binder that binds a copy it made (a converted string, a truncated timestamp) hands
    /// the copy over here. The driver reads the bound buffer at every execution until the parameter
    /// is bound again, so the copy must survive repeated executions of the same binding. It is
    /// released when the parameter is bound again after an execution (one that failed as well), or
    /// when the statement drops its parameter bindings (a new query is prepared, a direct query
    /// replaces a prepared one, or the statement goes away). Buffers handed over for the same
    /// parameter before its next execution are all kept, so a binder that delegates to another
    /// binder may hand over its own buffer as well.
    ///
    /// The default implementation keeps the buffer only until the next execution, which suits a
    /// callback that never executes the statement more than once per binding.
    ///
    /// @param column The 1-based index of the input parameter bound to @p buffer.
    /// @param buffer The storage the parameter is bound to.
    virtual void KeepInputParameterAlive(SqlColumnIndex column, std::shared_ptr<void const> buffer)
    {
        (void) column;
        PlanPostExecuteCallback([buffer = std::move(buffer)] {});
    }

    /// Plans a callback to be called after every row fetched into the output column being bound.
    ///
    /// The callback stays registered as long as the column binding: it runs after each fetch until the
    /// column is bound again or its binding is dropped (a new query is prepared or executed directly).
    ///
    /// @see SqlDataBinder::PostProcessOutputColumn()
    virtual void PlanPostProcessOutputColumn(std::function<void()>&&) = 0;

    /// Plans a step to run before every row is fetched into the output column being bound.
    ///
    /// A binder that binds straight into a growable container uses this to restore the bound buffer
    /// that the previous row's post-processing shrank to that row's length, and to re-bind the column
    /// should the container's storage have moved. Steps of one column run in reverse order of
    /// planning, so a wrapping binder (e.g. @c std::optional) prepares its storage before the binder
    /// it wraps. Same lifetime as @ref PlanPostProcessOutputColumn.
    ///
    /// @param step The step; its @c run function reports a failure through its return code, which
    ///             then fails the fetch.
    virtual void PlanPreFetchOutputColumn(SqlOutputColumnPreFetch const& step) = 0;

    /// The size a growable container bound to output column @p column has at least, without terminator.
    ///
    /// A value longer than the bound buffer is read again by the binder's post-processing. Where the driver can
    /// do that for a bound column (see @c SqlConnection::ReadsBoundColumnsAgain) this is
    /// @c detail::DefaultBoundColumnSize. Where it cannot (MS SQL Server), it is the column's declared length, so
    /// every value the column can hold fits, asked of the driver once per result set and column; a column too
    /// long for that (a MAX column) gets @c detail::DefaultBoundColumnSize, and a longer value fails the fetch.
    ///
    /// @param column The 1-based column index.
    /// @param length Which declared length counts the container's elements.
    /// @return The minimum number of elements to bind.
    [[nodiscard]] virtual std::size_t MinimumOutputColumnSize(SqlColumnIndex column, SqlOutputColumnLength length)
    {
        (void) column;
        (void) length;
        return detail::DefaultBoundColumnSize;
    }

    /// Provides a pointer to a single indicator for a single input parameter.
    ///
    /// @note The caller is responsible for filling the indicator with the length of the data or
    /// SQL_NULL_DATA.
    /// @note The indicator stays valid as long as the parameter's binding: it belongs to the parameter being
    /// bound and is reused once that parameter has been bound again, as the buffer of
    /// @ref ProvideBatchStagingBuffer() is.
    ///
    /// @return A pointer to the indicator.
    virtual SqlIndicator* ProvideInputIndicator() = 0;

    /// Provides a pointer to a contiguous array of indicators for a batch of input parameters.
    ///
    /// @note The caller is responsible for filling the indicators with the lengths of the data or
    /// SQL_NULL_DATA.
    /// @note The indicators must remain valid until the statement is executed.
    ///
    /// @param rowCount The number of rows in the batch.
    /// @return A pointer to the first element of the indicator array.
    virtual SqlIndicator* ProvideInputIndicators(size_t rowCount) = 0;

    /// Provides a pointer to a contiguous, suitably aligned scratch byte buffer that stays valid for as
    /// long as the parameter bound to it can be executed.
    ///
    /// The buffer of a single-row bind belongs to the parameter being bound: executing the same binding again
    /// reads it unchanged, and it is reused only for that parameter once it has been bound again (in place by
    /// an execute that binds every parameter anew, otherwise by the bind after next). The buffer of a batch bind
    /// lives until the batch has executed. It is used by binders that need scratch
    /// storage beside the bound values, for example a row-strided NULL/length indicator array for native
    /// row-wise array binding of @c std::optional columns.
    ///
    /// @note The buffer contents are unspecified; the caller is responsible for initializing it.
    /// @note The returned storage is aligned to at least @c alignof(std::max_align_t).
    /// @note Row-wise callers request @c ~rowStride*rowCount bytes to hold only @c rowCount @c SQLLEN
    /// indicators. This over-allocation is intrinsic to ODBC row-wise binding, which strides the
    /// @c StrLen_or_IndPtr array by @c SQL_ATTR_PARAM_BIND_TYPE (the row stride) — there is no separate
    /// indicator stride — so a tightly packed indicator array would require descriptor-level binding.
    ///
    /// @param byteCount The number of bytes to provide.
    /// @return A pointer to the first byte of the buffer.
    virtual std::byte* ProvideBatchStagingBuffer(std::size_t byteCount) = 0;

    /// @return The server type of the database.
    [[nodiscard]] virtual SqlServerType ServerType() const noexcept = 0;

    /// @return The driver name of the database.
    [[nodiscard]] virtual std::string const& DriverName() const noexcept = 0;

    /// @return How the narrow (@c char) string binders exchange text with the driver.
    [[nodiscard]] virtual detail::NarrowTextBinding NarrowTextBindingMode() const noexcept
    {
        return detail::NarrowTextBindingOf(ServerType());
    }

    /// Resolves the SQL type the server declares for an input parameter of the prepared statement.
    ///
    /// A binder that has no value to derive the type from - a NULL - uses this to bind with a type
    /// the target column accepts. Unlike a bare @c SQLDescribeParam() on the statement handle, it
    /// answers regardless of how many parameters are already bound.
    ///
    /// @param column The 1-based parameter index.
    /// @return The declared SQL type, or @c std::nullopt when it cannot be determined.
    [[nodiscard]] virtual std::optional<std::int16_t> DescribeInputParameterType(SqlColumnIndex column) noexcept
    {
        (void) column;
        return std::nullopt;
    }

    /// The SQL type code the driver describes for result column @p column (for ODBC the concise type
    /// @c SQLDescribeCol reports, see @c Driver::Odbc::DescribeResultColumnSqlType()), asked of the driver once per
    /// result set and column, so a binder that picks its read by the column's type for every row's cell
    /// (SqlVariant) asks nothing after the first row. A driver without such codes keeps none.
    /// @param column The 1-based column index.
    /// @return The SQL type code, or @c std::nullopt when the callback keeps none or the driver cannot describe the
    ///         column (the binder then asks the driver itself, and reports its error).
    [[nodiscard]] virtual std::optional<std::int16_t> DescribeResultColumnType(SqlColumnIndex column) const noexcept
    {
        (void) column;
        return std::nullopt;
    }

    /// Records why a binder refused to bind a value, which it then answers with @c SQL_ERROR: the driver
    /// posted no diagnostic for it, so the error the caller raises is this one.
    ///
    /// @param error The SQLSTATE and message to report.
    virtual void ReportInputParameterError(SqlErrorInfo const& error) noexcept
    {
        (void) error;
    }

    /// Whether the driver converts an @c int8_t bound as @c SQL_C_STINYINT and a @c uint32_t bound as
    /// @c SQL_C_ULONG over the type's full range (see @c SqlQueryFormatter::ConvertsNarrowIntegerCTypes); the
    /// binders of those types stage a wider C type where it does not. A statement answers from its connection,
    /// which decides it once per connect.
    /// @return @c true where those binders bind in place.
    [[nodiscard]] virtual bool ConvertsNarrowIntegerCTypes() const noexcept
    {
        return detail::ConvertsNarrowIntegerCTypes(ServerType());
    }

    /// Provides the staging of output column @p column, which stays valid as long as the callback: a binder that
    /// converts a staged value per row binds its value there instead of the variable, keeps what its post-fetch
    /// step needs in it, so that step captures only a pointer (no allocation per bind), and binding the same column
    /// again reuses it.
    /// @param column The 1-based column index.
    /// @return The staging, or @c nullptr when the callback keeps none (the binder then allocates its own).
    [[nodiscard]] virtual SqlOutputColumnStaging* ProvideOutputColumnStaging(SqlColumnIndex column)
    {
        (void) column;
        return nullptr;
    }

    /// Whether the driver may report a boolean true as -1 (see @c SqlQueryFormatter::BooleanTrueMayBeMinusOne). A
    /// statement answers from its connection, which decides it once per connect.
    /// @return @c true where a @c bool read takes -1 as @c true.
    [[nodiscard]] virtual bool BooleanTrueMayBeMinusOne() const noexcept
    {
        return detail::BooleanTrueMayBeMinusOne(ServerType());
    }
};

namespace detail
{
    /// Prepares the staging of output column @p fields.column for a binder that binds its value there and converts
    /// it into @p fields.target after every fetch with @p Convert: the statement's staging of the column, else one
    /// the planned step owns. With the statement's staging the step captures one pointer, so it fits
    /// @c std::function's inline buffer and binding the column again allocates nothing. Everything the conversion
    /// needs is in @p fields: nothing is written to the staging once the step is handed to @p cb.
    /// @tparam Convert The conversion, called with the staging after every fetch.
    /// @param cb The binder callback.
    /// @param fields The column, variable, indicator and conversion details; its @c value is ignored.
    /// @return The address of the staged value, which the binder binds; valid as long as the planned step.
    template <auto Convert>
    std::byte* PlanStagedOutputColumn(SqlDataBinderCallback& cb, SqlOutputColumnStaging const& fields)
    {
        if (auto* const slot = cb.ProvideOutputColumnStaging(fields.column); slot != nullptr)
        {
            *slot = fields;
            slot->value = {};
            auto* const bound = slot->value.data();
            auto step = [slot] {
                Convert(*slot);
            };
            // libstdc++ keeps a callable inline only if it is trivially copyable and fits two pointers.
            static_assert(sizeof(step) <= 2 * sizeof(void*) && std::is_trivially_copyable_v<decltype(step)>,
                          "kept within std::function's inline buffer");
            cb.PlanPostProcessOutputColumn(step);
            return bound;
        }
        auto staging = std::make_shared<SqlOutputColumnStaging>(fields);
        staging->value = {};
        auto* const bound = staging->value.data();
        auto step = [staging = std::move(staging)] {
            Convert(*staging);
        };
        cb.PlanPostProcessOutputColumn(std::move(step));
        return bound;
    }
} // namespace detail

namespace detail
{
    /// @brief Whether a date or timestamp with year @p year can be written so that it reads back: a negative
    /// year cannot (SQLite stores text no reader accepts, SQL Server rejects it, PostgreSQL makes it a BC date
    /// its driver reads back without the sign). Years 0 to 9999 are written as before.
    /// @param year The year to write.
    /// @return @c true if it can be written.
    [[nodiscard]] constexpr bool IsWritableYear(std::int16_t year) noexcept
    {
        return year >= 0;
    }

    /// @brief The error of writing a date or timestamp with year @p year, which IsWritableYear() refuses.
    /// @param year The refused year.
    /// @return SQLSTATE 22008 (datetime field overflow) and a message naming the year.
    [[nodiscard]] inline SqlErrorInfo UnwritableYearError(std::int16_t year)
    {
        return SqlErrorInfo {
            .nativeErrorCode = 0,
            .sqlState = "22008",
            .message = std::format("A date with the year {} cannot be written: no supported database stores a negative "
                                   "year so that it reads back.",
                                   year),
        };
    }

    /// @brief Refuses a date or timestamp of year @p year that cannot be written (see IsWritableYear()),
    /// reporting why to @p cb.
    /// @return @c true if the value was refused: the binder then answers @c SQL_ERROR.
    [[nodiscard]] inline bool RefuseUnwritableYear(std::int16_t year, SqlDataBinderCallback& cb) noexcept
    {
        if (IsWritableYear(year))
            return false;
        try
        {
            cb.ReportInputParameterError(UnwritableYearError(year));
        }
        catch (...)
        {
            cb.ReportInputParameterError(SqlErrorInfo {});
        }
        return true;
    }

    /// @brief Refuses an array of dates or timestamps at @p first, laid out @p stride bytes apart, of which one
    /// cannot be written; rows whose @p indicators slot says NULL are skipped.
    /// @return @c true if a value was refused.
    template <typename Value>
    [[nodiscard]] bool RefuseUnwritableYears(Value const* first,
                                             std::size_t stride,
                                             std::size_t rowCount,
                                             SqlIndicator const* indicators,
                                             SqlDataBinderCallback& cb) noexcept
    {
        auto const* const bytes = reinterpret_cast<std::byte const*>(first);
        for (auto const row: std::views::iota(std::size_t { 0 }, rowCount))
        {
            if (indicators != nullptr
                && *reinterpret_cast<SqlIndicator const*>(reinterpret_cast<std::byte const*>(indicators) + (row * stride))
                       == SqlNullData)
                continue;
            if (RefuseUnwritableYear(reinterpret_cast<Value const*>(bytes + (row * stride))->sqlValue.year, cb))
                return true;
        }
        return false;
    }

    /// @brief The year @p year if a date or timestamp of that year cannot be written (see IsWritableYear()).
    /// @param year The year to write.
    /// @return @p year if it is refused, otherwise @c std::nullopt.
    [[nodiscard]] constexpr std::optional<std::int16_t> UnwritableYearOf(std::int16_t year) noexcept
    {
        if (IsWritableYear(year))
            return std::nullopt;
        return year;
    }
} // namespace detail

template <typename>
struct SqlDataBinder;

namespace detail
{
    /// @brief Whether @c SqlDataBinder<T> declares a member named @c UnwritableYear, whatever its signature.
    template <typename T>
    concept SqlBinderDeclaresUnwritableYear = requires { &SqlDataBinder<T>::UnwritableYear; }
                                              || requires(T const& value) { SqlDataBinder<T>::UnwritableYear(value); };

    /// @brief Whether @c SqlDataBinder<T> has the @c UnwritableYear hook with the signature it is called with,
    /// @c noexcept included.
    template <typename T>
    concept SqlBinderHasUnwritableYearHook = requires(T const& value) {
        { SqlDataBinder<T>::UnwritableYear(value) } noexcept -> std::same_as<std::optional<std::int16_t>>;
    };

    /// @brief Whether @c SqlDataBinder<T> has the @c UnwritableYear hook; a member of that name with another
    /// signature fails to compile rather than being skipped, which would store the rows before a refused one.
    /// @return @c true if the hook is there.
    template <typename T>
    consteval bool CheckedUnwritableYearHook() noexcept
    {
        static_assert(SqlBinderHasUnwritableYearHook<T> || !SqlBinderDeclaresUnwritableYear<T>,
                      "SqlDataBinder<T>::UnwritableYear must be declared as "
                      "static std::optional<std::int16_t> UnwritableYear(T const& value) noexcept "
                      "(see docs/data-binder.md)");
        return SqlBinderHasUnwritableYearHook<T>;
    }
} // namespace detail

/// @brief Whether the binder of @p T can tell, before anything is bound, that a value of @p T holds a date or
/// timestamp whose year cannot be written (see detail::IsWritableYear()): the dates themselves and the
/// wrappers that bind through them. A batch that executes row by row checks every row through it first, so
/// that no row is stored when one would be refused; a type without it costs nothing.
///
/// The hook is @c static @c std::optional<std::int16_t> @c UnwritableYear(T const& value) @c noexcept. A binder
/// that declares a member of that name with another signature (another return type, or one that is not
/// @c noexcept) fails to compile.
template <typename T>
concept SqlBinderChecksYear = detail::CheckedUnwritableYearHook<T>();
// Default traits for output string parameters
// This needs to be implemented for each string type that should be used as output parameter via
// SqlDataBinder<>. An std::string specialization is provided below. Feel free to add more specializations for
// other string types, such as CString, etc.
template <typename>
struct SqlBasicStringOperations;

// -----------------------------------------------------------------------------------------------

namespace detail
{

    /// @brief Hands @p buffer to @p cb as the storage of input parameter @p column once its bind succeeded.
    ///
    /// A failed bind leaves the parameter's previous binding in place, so the buffers that binding
    /// reads must stay alive: only a successful bind may replace them.
    ///
    /// @param cb The data binder callback that keeps the buffer alive.
    /// @param column The 1-based parameter index.
    /// @param buffer The storage the parameter was bound to.
    /// @param bindResult The result of the bind.
    /// @return @p bindResult.
    inline SqlResult KeepAliveIfBound(SqlDataBinderCallback& cb,
                                      SqlColumnIndex column,
                                      std::shared_ptr<void const> buffer,
                                      SqlResult bindResult)
    {
        if (Succeeded(bindResult))
            cb.KeepInputParameterAlive(column, std::move(buffer));
        return bindResult;
    }

    /// @brief Column size to declare for a variable-length parameter of @p length characters or bytes.
    ///
    /// ODBC defines a column size of 0 as invalid; strict drivers reject it with HY104 when an empty
    /// string or binary is bound, so the declared size never drops below 1. The bound data length is unaffected.
    [[nodiscard]] constexpr std::size_t NonZeroColumnSize(std::size_t length) noexcept
    {
        return std::max<std::size_t>(length, 1);
    }

    /// @brief Column size to declare for a variable-length binary parameter of @p length bytes.
    /// @param length The length of the value.
    /// @return The length, at least 1 (see NonZeroColumnSize()); or 0 for more than SQL Server's `VARBINARY(n)` holds,
    /// which its driver reads as `VARBINARY(MAX)`. As `SQL_LONGVARBINARY` it would be an `image`, which compares with
    /// nothing.
    [[nodiscard]] constexpr std::size_t VarBinaryColumnSize(std::size_t length) noexcept
    {
        constexpr auto MaxBoundedLength = std::size_t { 8000 };
        return length > MaxBoundedLength ? 0 : NonZeroColumnSize(length);
    }

    /// @brief Satisfied when @p T is the same type as at least one of @p Us.
    ///
    /// Mirrors @c Lightweight::detail::OneOf, but lives in the DataBinder layer so the low-level binder
    /// headers can use it without reaching up to the higher-level Utils.hpp.
    template <typename T, typename... Us>
    concept IsAnyOf = (std::same_as<T, Us> || ...);

    /// @brief Writes bytes for a person to read: printable ASCII characters as they are, others as `\xHH`.
    /// @param bytes The bytes.
    /// @return The text.
    [[nodiscard]] inline std::string PrintableBytes(std::span<std::uint8_t const> bytes)
    {
        auto text = std::string {};
        for (auto const byte: bytes)
        {
            if (byte >= 0x20 && byte <= 0x7E)
                text += static_cast<char>(byte);
            else
                text += std::format("\\x{:02X}", byte);
        }
        return text;
    }

    /// @brief Buffer operations of a contiguous container exposing @c data(), @c size() and
    /// @c resize() (e.g. @c SqlBinary), shaped like the @c SqlBasicStringOperations traits.
    struct ContainerBufferOperations
    {
        /// @return The container's storage.
        template <typename Container>
        static auto* Data(Container* container) noexcept
        {
            return container->data();
        }

        /// @return The container's element count.
        template <typename Container>
        static std::size_t Size(Container const* container) noexcept
        {
            return container->size();
        }

        /// Resizes the container to @p size elements.
        template <typename Container>
        static void Resize(Container* container, SqlIndicator size)
        {
            container->resize(static_cast<std::size_t>(size));
        }
    };

    /// @brief The largest declared column length a growable container is grown to when bound: SQL
    /// Server's largest VARCHAR / VARBINARY short of MAX. A longer or MAX column starts at
    /// @ref DefaultBoundColumnSize.
    inline constexpr std::size_t MaxDeclaredBoundColumnSize = 8000;

    /// @brief Fails the fetch of a bound value whose re-read the driver reported inconsistently, or that grew
    /// beyond @ref MaxUnknownLengthValueBytes.
    ///
    /// @param column The 1-based column index.
    /// @param sqlState 22001 for a value too long to read, HY000 for a driver report that contradicts itself.
    /// @param reason What went wrong, for the message.
    [[noreturn]] inline void ThrowBoundValueMisread(SqlColumnIndex column,
                                                    std::string_view sqlState,
                                                    std::string_view reason)
    {
        throw SqlException(SqlErrorInfo {
            .nativeErrorCode = 0,
            .sqlState = std::string { sqlState },
            .message = std::format("Column {}: the bound value could not be read in full: {}", column, reason),
        });
    }

    /// @brief The most bytes a bound value of unknown length is grown to while it is read again; a longer value
    /// fails the fetch with 22001 instead of exhausting memory.
    inline constexpr std::size_t MaxUnknownLengthValueBytes = std::size_t { 1 } << 30;

    /// @brief Byte offset of the contained value within a @c std::optional<T>.
    ///
    /// Used by the row-wise batch binders to address the inner value of each row's optional in place. The
    /// offset is 0 on all known standard libraries, but is computed rather than assumed so the address
    /// arithmetic does not bake in that assumption. It is derived from the integer addresses of a probe
    /// optional and its contained value (rather than @c byte* subtraction) to keep the computation defined.
    ///
    /// @tparam T The contained value type.
    /// @return The offset, in bytes, of the contained value within the optional.
    template <typename T>
    [[nodiscard]] inline std::size_t OptionalValueOffset() noexcept
    {
        std::optional<T> const probe { T {} };
        return static_cast<std::size_t>(reinterpret_cast<std::uintptr_t>(std::addressof(*probe))
                                        - reinterpret_cast<std::uintptr_t>(std::addressof(probe)));
    }

    // clang-format off
template <typename T>
concept HasGetStringAndGetLength = requires(T const& t) {
    { t.GetLength() } -> std::same_as<int>;
    { t.GetString() } -> std::same_as<char const*>;
};

template <typename T>
concept HasGetStringAndLength = requires(T const& t)
{
    { t.Length() } -> std::same_as<int>;
    { t.GetString() } -> std::same_as<char const*>;
};
    // clang-format on

    template <typename>
    struct SqlViewHelper;

    template <typename T>
    concept HasSqlViewHelper = requires(T const& t) {
        { SqlViewHelper<T>::View(t) } -> std::convertible_to<std::string_view>;
    };

    template <typename CharT>
    struct SqlViewHelper<std::basic_string<CharT>>
    {
        static LIGHTWEIGHT_FORCE_INLINE std::basic_string_view<CharT> View(std::basic_string<CharT> const& str) noexcept
        {
            return { str.data(), str.size() };
        }
    };

    template <detail::HasGetStringAndGetLength CStringLike>
    struct SqlViewHelper<CStringLike>
    {
        static LIGHTWEIGHT_FORCE_INLINE std::string_view View(CStringLike const& str) noexcept
        {
            return { str.GetString(), static_cast<size_t>(str.GetLength()) };
        }
    };

    template <detail::HasGetStringAndLength StringLike>
    struct SqlViewHelper<StringLike>
    {
        static LIGHTWEIGHT_FORCE_INLINE std::string_view View(StringLike const& str) noexcept
        {
            return { str.GetString(), static_cast<size_t>(str.Length()) };
        }
    };

} // namespace detail

// -----------------------------------------------------------------------------------------------

namespace Driver::detail
{
    /// @brief Whether @c SqlDataBinder<T> provides @c InputParameter for statement handle struct @p Stmt.
    template <typename T>
    struct InputParameterBinderFor
    {
        /// The trait over a statement handle struct, for @ref AnyEnabledStatement.
        template <typename Stmt>
        struct Trait
        {
            /// Whether the binder function exists for @p Stmt.
            static constexpr bool value =
                requires(Stmt& stmt, SqlColumnIndex column, T const& input, SqlDataBinderCallback& cb) {
                    { SqlDataBinder<T>::InputParameter(stmt, column, input, cb) } -> std::same_as<SqlResult>;
                };
        };
    };

    /// @brief Whether @c SqlDataBinder<T> provides @c OutputColumn for statement handle struct @p Stmt.
    template <typename T>
    struct OutputColumnBinderFor
    {
        /// The trait over a statement handle struct, for @ref AnyEnabledStatement.
        template <typename Stmt>
        struct Trait
        {
            /// Whether the binder function exists for @p Stmt.
            static constexpr bool value =
                requires(Stmt& stmt, SqlColumnIndex column, T* result, SqlIndicator* indicator, SqlDataBinderCallback& cb) {
                    { SqlDataBinder<T>::OutputColumn(stmt, column, result, indicator, cb) } -> std::same_as<SqlResult>;
                };
        };
    };

    /// @brief Whether @c SqlDataBinder<T> provides @c GetColumn for statement handle struct @p Stmt.
    template <typename T>
    struct GetColumnBinderFor
    {
        /// The trait over a statement handle struct, for @ref AnyEnabledStatement.
        template <typename Stmt>
        struct Trait
        {
            /// Whether the binder function exists for @p Stmt.
            static constexpr bool value = requires(
                Stmt& stmt, SqlColumnIndex column, T* result, SqlIndicator* indicator, SqlDataBinderCallback const& cb) {
                { SqlDataBinder<T>::GetColumn(stmt, column, result, indicator, cb) } -> std::same_as<SqlResult>;
            };
        };
    };

    /// @brief Whether the binder of range @p T's elements provides @c InputParameter for statement handle
    /// struct @p Stmt.
    template <typename T>
    struct InputParameterBatchBinderFor
    {
        /// The trait over a statement handle struct, for @ref AnyEnabledStatement.
        template <typename Stmt>
        struct Trait
        {
            /// Whether the binder function exists for @p Stmt.
            static constexpr bool value = requires(Stmt& stmt, SqlColumnIndex column, SqlDataBinderCallback& cb) {
                {
                    SqlDataBinder<std::ranges::range_value_t<T>>::InputParameter(
                        stmt, column, std::declval<std::ranges::range_value_t<T>>(), cb)
                } -> std::same_as<SqlResult>;
            };
        };
    };

    /// Whether @c SqlDataBinder<T>::InputParameter exists for @p Stmt and does not throw.
    template <typename Stmt, typename T>
    inline constexpr bool NothrowInputParameter =
        requires(Stmt& stmt, SqlColumnIndex column, T const& input, SqlDataBinderCallback& cb) {
            { SqlDataBinder<T>::InputParameter(stmt, column, input, cb) } noexcept;
        };

    /// Whether @c SqlDataBinder<T>::OutputColumn exists for @p Stmt and does not throw.
    template <typename Stmt, typename T>
    inline constexpr bool NothrowOutputColumn =
        requires(Stmt& stmt, SqlColumnIndex column, T* result, SqlIndicator* indicator, SqlDataBinderCallback& cb) {
            { SqlDataBinder<T>::OutputColumn(stmt, column, result, indicator, cb) } noexcept;
        };

    /// Whether @c SqlDataBinder<T>::GetColumn exists for @p Stmt and does not throw.
    template <typename Stmt, typename T>
    inline constexpr bool NothrowGetColumn =
        requires(Stmt& stmt, SqlColumnIndex column, T* result, SqlIndicator* indicator, SqlDataBinderCallback const& cb) {
            { SqlDataBinder<T>::GetColumn(stmt, column, result, indicator, cb) } noexcept;
        };

    /// @brief Throws SqlException(NotSupportedByDriver(driver, "binding a value of type <typeName>")).
    ///
    /// Out of line, so the binder dispatch functions carry no throw code on the path a driver supports.
    /// @param driver The driver whose statement lacks the binder function.
    /// @param typeName The name of the C++ type, as @c typeid reports it.
    [[noreturn]] LIGHTWEIGHT_API void ThrowBindingNotSupported(SqlDriverId driver, char const* typeName);
} // namespace Driver::detail

/// @brief Whether @c SqlDataBinder<T> can bind @p T as an input parameter on at least one enabled driver.
template <typename T>
concept SqlInputParameterBinder = Driver::AnyEnabledStatement<Driver::detail::InputParameterBinderFor<T>::template Trait>;

/// @brief Whether @c SqlDataBinder<T> can bind @p T as an output column on at least one enabled driver.
template <typename T>
concept SqlOutputColumnBinder = Driver::AnyEnabledStatement<Driver::detail::OutputColumnBinderFor<T>::template Trait>;

/// @brief Whether the elements of range @p T can be bound as input parameters on at least one enabled driver.
template <typename T>
concept SqlInputParameterBatchBinder =
    Driver::AnyEnabledStatement<Driver::detail::InputParameterBatchBinderFor<T>::template Trait>;

/// @brief Opt-in trait marking a value type as bindable in a native ODBC row-wise parameter array.
///
/// A type qualifies when it is fixed-width, stored inline, bound via a plain @c SQLBindParameter with
/// no per-call heap conversion, and identically across all supported backends — so its address can be
/// handed to ODBC and strided by @c SQL_ATTR_PARAM_BIND_TYPE. The primary template is @c false; each
/// eligible binder header specializes it to @c true (primitives, date/time/datetime, numeric).
///
/// @note @c SqlGuid is intentionally NOT marked: on SQLite it is bound via a per-value text conversion,
/// which cannot be expressed as a zero-copy row-wise array — GUID columns use the soft batch path.
template <typename T>
inline constexpr bool SqlIsNativeRowBindableValue = false;

/// @brief Opt-in trait marking a value type as an @c SqlNumeric specialization.
///
/// Numeric values are row-wise bindable, but @c std::optional<SqlNumeric> is not (the contained value
/// is not bound at a uniform offset/representation across backends), so the optional batch path
/// excludes them via this trait.
template <typename T>
inline constexpr bool SqlIsNumericValue = false;

/// @brief Whether @p T is a @c std::optional specialization.
///
/// Defined locally rather than reusing @c Lightweight::IsSpecializationOf (Utils.hpp) or the DataMapper
/// @c IsStdOptional (Field.hpp): this low-level binder header is deliberately kept free of dependencies on
/// those higher-level headers, so it carries its own minimal optional traits.
template <typename T>
inline constexpr bool SqlIsStdOptional = false;

template <typename T>
inline constexpr bool SqlIsStdOptional<std::optional<T>> = true;

/// @brief Whether @c SqlDataBinder<T> can read @p T from a result column on at least one enabled driver.
template <typename T>
concept SqlGetColumnNativeType = Driver::AnyEnabledStatement<Driver::detail::GetColumnBinderFor<T>::template Trait>;

template <typename T>
concept SqlDataBinderSupportsInspect = requires(T const& value) {
    { SqlDataBinder<std::remove_cvref_t<T>>::Inspect(value) } -> std::convertible_to<std::string>;
};

// clang-format off
template <typename StringType, typename CharType>
concept SqlBasicStringBinderConcept = requires(StringType* str) {
    { SqlBasicStringOperations<StringType>::Data(str) } -> std::same_as<CharType*>;
    { SqlBasicStringOperations<StringType>::Size(str) } -> std::same_as<std::size_t>;
    { SqlBasicStringOperations<StringType>::Reserve(str, size_t {}) } -> std::same_as<void>;
    { SqlBasicStringOperations<StringType>::Resize(str, SqlIndicator {}) } -> std::same_as<void>;
    { SqlBasicStringOperations<StringType>::Clear(str) } -> std::same_as<void>;
};
// clang-format on

} // namespace Lightweight

// {{{ The binder half of the driver dispatch
namespace Lightweight::Driver
{

/// @brief Binds @p value as input parameter @p column through @c SqlDataBinder<T>::InputParameter.
///
/// Compiles to exactly that call when the binder provides it for @p stmt's driver; otherwise throws
/// SqlException(NotSupportedByDriver(<driver>, "binding a value of type <T>")).
/// @param stmt The driver's statement handle struct.
/// @param column The 1-based parameter index.
/// @param value The value; it must stay alive as long as the binding is executed.
/// @param cb The binder callback.
/// @return The binder's result.
template <typename Stmt, typename T>
    requires detail::EnabledStatementStruct<Stmt>
inline LIGHTWEIGHT_FORCE_INLINE SqlResult
BindInputParameter(Stmt& stmt,
                   SqlColumnIndex column,
                   T const& value,
                   SqlDataBinderCallback& cb) noexcept(detail::NothrowInputParameter<Stmt, T>)
{
    if constexpr (detail::InputParameterBinderFor<T>::template Trait<Stmt>::value)
        return SqlDataBinder<T>::InputParameter(stmt, column, value, cb);
    else
    {
        // Only "another enabled driver binds T, this one does not" is a run-time error; a type no enabled
        // driver can bind stays a compile error.
        static_assert(AnyEnabledStatement<detail::InputParameterBinderFor<T>::template Trait>,
                      "No enabled driver can bind this type.");
        detail::ThrowBindingNotSupported(detail::DriverOfStatementT<Stmt>::Id, typeid(T).name());
    }
}

/// @brief Binds @p result as output column @p column through @c SqlDataBinder<T>::OutputColumn.
///
/// Compiles to exactly that call when the binder provides it for @p stmt's driver; otherwise throws
/// SqlException(NotSupportedByDriver(<driver>, "binding a value of type <T>")).
/// @param stmt The driver's statement handle struct.
/// @param column The 1-based result column.
/// @param result Where fetched values are stored.
/// @param indicator The column's indicator.
/// @param cb The binder callback.
/// @return The binder's result.
template <typename Stmt, typename T>
    requires detail::EnabledStatementStruct<Stmt>
inline LIGHTWEIGHT_FORCE_INLINE SqlResult
BindOutputColumn(Stmt& stmt, SqlColumnIndex column, T* result, SqlIndicator* indicator, SqlDataBinderCallback& cb) noexcept(
    detail::NothrowOutputColumn<Stmt, T>)
{
    if constexpr (detail::OutputColumnBinderFor<T>::template Trait<Stmt>::value)
        return SqlDataBinder<T>::OutputColumn(stmt, column, result, indicator, cb);
    else
    {
        // Only "another enabled driver binds T, this one does not" is a run-time error; a type no enabled
        // driver can bind stays a compile error.
        static_assert(AnyEnabledStatement<detail::OutputColumnBinderFor<T>::template Trait>,
                      "No enabled driver can bind this type.");
        detail::ThrowBindingNotSupported(detail::DriverOfStatementT<Stmt>::Id, typeid(T).name());
    }
}

/// @brief Reads result column @p column of the current row into @p result through
/// @c SqlDataBinder<T>::GetColumn.
///
/// Compiles to exactly that call when the binder provides it for @p stmt's driver; otherwise throws
/// SqlException(NotSupportedByDriver(<driver>, "binding a value of type <T>")).
/// @param stmt The driver's statement handle struct.
/// @param column The 1-based result column.
/// @param result Receives the value.
/// @param indicator Receives the column's indicator.
/// @param cb The binder callback.
/// @return The binder's result.
template <typename Stmt, typename T>
    requires detail::EnabledStatementStruct<Stmt>
inline LIGHTWEIGHT_FORCE_INLINE SqlResult
ReadColumn(Stmt& stmt, SqlColumnIndex column, T* result, SqlIndicator* indicator, SqlDataBinderCallback const& cb) noexcept(
    detail::NothrowGetColumn<Stmt, T>)
{
    if constexpr (detail::GetColumnBinderFor<T>::template Trait<Stmt>::value)
        return SqlDataBinder<T>::GetColumn(stmt, column, result, indicator, cb);
    else
    {
        // Only "another enabled driver binds T, this one does not" is a run-time error; a type no enabled
        // driver can bind stays a compile error.
        static_assert(AnyEnabledStatement<detail::GetColumnBinderFor<T>::template Trait>,
                      "No enabled driver can bind this type.");
        detail::ThrowBindingNotSupported(detail::DriverOfStatementT<Stmt>::Id, typeid(T).name());
    }
}

} // namespace Lightweight::Driver
// }}}
