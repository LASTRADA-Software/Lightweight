// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "Api.hpp"
#include "SqlBindingTypes.hpp"

#include <cstdint>
#include <format>
#include <optional>
#include <source_location>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace Lightweight
{

/// @ingroup CoreApi
/// @brief Represents a SQL error as reported by the database driver.
///
/// NOTE: This is a simple wrapper around the driver's diagnostics. It is not meant to be
/// comprehensive, but rather to provide a simple way to convert SQL return codes to
/// std::error_code.
///
/// The code below is DRAFT and may be subject to change.
struct SqlErrorInfo
{
    /// The driver's native error code.
    std::int32_t nativeErrorCode {};
    /// The SQLSTATE diagnostic code (5 characters).
    std::string sqlState = "     "; // 5 characters + null terminator
    /// The human-readable error message.
    std::string message;
};

/// @brief How a failed return code should surface to the caller.
///
/// @see Driver::ClassifyResult
enum class SqlFailureAction : std::uint8_t
{
    /// The call succeeded; the caller should carry on.
    None,

    /// Throw @c std::invalid_argument - a soft failure the caller is expected to recover from.
    ThrowInvalidArgument,

    /// Throw @c SqlException - a genuine SQL error.
    ThrowSqlException,
};

class SqlException: public std::runtime_error
{
  public:
    LIGHTWEIGHT_API explicit SqlException(SqlErrorInfo info,
                                          std::source_location location = std::source_location::current());

    // NOLINTNEXTLINE(readability-identifier-naming)
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE SqlErrorInfo const& info() const noexcept
    {
        return _info;
    }

  private:
    SqlErrorInfo _info;
};

enum class SqlError : std::int16_t
{
    SUCCESS = std::to_underlying(SqlResult::Success),
    SUCCESS_WITH_INFO = std::to_underlying(SqlResult::SuccessWithInfo),
    NODATA = std::to_underlying(SqlResult::NoData),
    FAILURE = std::to_underlying(SqlResult::Error),
    INVALID_HANDLE = std::to_underlying(SqlResult::InvalidHandle),
    STILL_EXECUTING = std::to_underlying(SqlResult::StillExecuting),
    NEED_DATA = std::to_underlying(SqlResult::NeedData),
    PARAM_DATA_AVAILABLE = std::to_underlying(SqlResult::ParamDataAvailable),
    NO_DATA_FOUND = std::to_underlying(SqlResult::NoData),
    UNSUPPORTED_TYPE = 1'000,
    INVALID_ARGUMENT = 1'001,
    TRANSACTION_ERROR = 1'002,
};

struct SqlErrorCategory: std::error_category
{
    // NOLINTNEXTLINE(readability-identifier-naming)
    static SqlErrorCategory const& get() noexcept
    {
        static SqlErrorCategory const category;
        return category;
    }

    [[nodiscard]] char const* name() const noexcept override
    {
        return "Lightweight";
    }

    [[nodiscard]] std::string message(int code) const override
    {
        using namespace std::string_literals;
        switch (static_cast<SqlError>(code))
        {
            case SqlError::SUCCESS:
                return "SQL_SUCCESS"s;
            case SqlError::SUCCESS_WITH_INFO:
                return "SQL_SUCCESS_WITH_INFO"s;
            case SqlError::NODATA:
                return "SQL_NO_DATA"s;
            case SqlError::FAILURE:
                return "SQL_ERROR"s;
            case SqlError::INVALID_HANDLE:
                return "SQL_INVALID_HANDLE"s;
            case SqlError::STILL_EXECUTING:
                return "SQL_STILL_EXECUTING"s;
            case SqlError::NEED_DATA:
                return "SQL_NEED_DATA"s;
            case SqlError::PARAM_DATA_AVAILABLE:
                return "SQL_PARAM_DATA_AVAILABLE"s;
            case SqlError::UNSUPPORTED_TYPE:
                return "SQL_UNSUPPORTED_TYPE"s;
            case SqlError::INVALID_ARGUMENT:
                return "SQL_INVALID_ARGUMENT"s;
            case SqlError::TRANSACTION_ERROR:
                return "SQL_TRANSACTION_ERROR"s;
        }
        return std::format("SQL error code {}", code);
    }
};

} // namespace Lightweight

// Register our enum as an error code so we can constructor error_code from it
template <>
struct std::is_error_code_enum<Lightweight::SqlError>: public std::true_type
{
};

/// Tells the compiler that MyErr pairs with MyCategory
// NOLINTNEXTLINE(readability-identifier-naming)
inline std::error_code make_error_code(Lightweight::SqlError e)
{
    return { static_cast<int>(e), Lightweight::SqlErrorCategory::get() };
}

template <>
struct std::formatter<Lightweight::SqlError>: formatter<std::string>
{
    auto format(Lightweight::SqlError value, format_context& ctx) const -> format_context::iterator
    {
        // Use the shared singleton instead of default-constructing a fresh category for every
        // format call — the singleton is the same instance returned by `make_error_code()`.
        return formatter<std::string>::format(Lightweight::SqlErrorCategory::get().message(static_cast<int>(value)), ctx);
    }
};

template <>
struct std::formatter<Lightweight::SqlErrorInfo>: formatter<std::string>
{
    auto format(Lightweight::SqlErrorInfo const& info, format_context& ctx) const -> format_context::iterator
    {
        return formatter<std::string>::format(std::format("{} ({}) - {}", info.sqlState, info.nativeErrorCode, info.message),
                                              ctx);
    }
};
