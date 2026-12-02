// SPDX-License-Identifier: Apache-2.0

// Fast-path pins that depend on SqlLogger::OnExecuteNativeBatch being reported by the column-major
// native batch (ExecuteBatchNative). That hook call was added together with this file, so unlike
// FastPathTests.cpp these cases cannot run against the library from before it.

#include "FastPathSupport.hpp"
#include "Utils.hpp"

#include <Lightweight/Lightweight.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>

using namespace Lightweight;
using FastPath::BatchPath;

namespace
{

/// Runs a column-major batch of an @c int key and a column of @p T and checks, from the logger hooks
/// alone, that it took @p expected.
/// @param label The column value type under test, for the failure message.
/// @param expected The path the type must take.
template <typename T>
void CheckColumnMajorHook(std::string_view label, BatchPath expected)
{
    INFO("column-major value type: " << label);
    auto const observed = FastPath::RunColumnMajorBatch<T>();
    CHECK(observed.probe.nativeBatches == (expected == BatchPath::Native ? 1U : 0U));
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture, "FastPath: column-major native batch reports OnExecuteNativeBatch", "[FastPath]")
{
    UNSUPPORTED_DRIVER(SqlConnection {}, SqlDriverId::Sqlite3); // no native batch: every row is bound, stepped and reset
    // Same table as the statistics-based column-major case in FastPathTests.cpp, observed via the hook.
    FastPath::ForEachColumnMajorCase([](auto const& row) {
        using T = std::remove_cvref_t<decltype(row)>::Type;
        DYNAMIC_SECTION(row.label)
        {
            CheckColumnMajorHook<T>(row.label, row.expected);
        }
    });
}
