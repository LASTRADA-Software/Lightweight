// SPDX-License-Identifier: Apache-2.0

#include "../DataBinder/Core.hpp"
#include "Dispatch.hpp"

#include <format>
#include <string>
#include <string_view>

namespace Lightweight::Driver
{

SqlErrorInfo NotSupportedByDriver(SqlDriverId driver, std::string_view operation)
{
    return SqlErrorInfo {
        .nativeErrorCode = 0,
        .sqlState = std::string { SqlStateNotSupportedByDriver },
        .message = std::format("{} is not supported by the {} driver", operation, NameOf(driver)),
    };
}

void detail::ThrowBindingNotSupported(SqlDriverId driver, char const* typeName)
{
    throw SqlException(NotSupportedByDriver(driver, std::format("binding a value of type {}", typeName)));
}

SqlFailureAction ClassifyResult(SqlResult result, SqlErrorInfo const& errorInfo) noexcept
{
    if (Succeeded(result))
        return SqlFailureAction::None;

    // Invalid Descriptor Index (07009) is expected when accessing optional ODBC columns
    // that some drivers don't return. Don't report this as an error - the calling code
    // handles it gracefully by catching the exception and using default values.
    if (errorInfo.sqlState == "07009")
        return SqlFailureAction::ThrowInvalidArgument;

    return SqlFailureAction::ThrowSqlException;
}

} // namespace Lightweight::Driver
