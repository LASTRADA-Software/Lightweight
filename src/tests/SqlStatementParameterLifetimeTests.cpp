// SPDX-License-Identifier: Apache-2.0

#include "Utils.hpp"

#include <Lightweight/DataBinder/SqlDynamicNumeric.hpp>
#include <Lightweight/DataBinder/SqlGuid.hpp>
#include <Lightweight/DataBinder/SqlRawColumn.hpp>
#include <Lightweight/Lightweight.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace Lightweight;

namespace
{

/// An integer whose input binder binds a copy of it, and reports that copy to @c observer.
struct CopiedInteger
{
    int value {};
    std::weak_ptr<int const>* observer {};
};

/// An integer whose input binder makes a copy, as @ref CopiedInteger does, but whose bind fails.
struct UnbindableInteger
{
    int value {};
    std::weak_ptr<int const>* observer {};
};

/// A row of the numeric-parameter query, row-wise fetchable (its size is a multiple of SQLLEN's alignment).
struct IdRecord
{
    std::int64_t id {};
};

} // namespace

namespace Lightweight
{

/// Binds a heap copy of the value, as the converting binders do, and hands it to the statement.
template <>
struct SqlDataBinder<CopiedInteger>
{
    static SQLRETURN InputParameter(SQLHSTMT stmt,
                                    SQLUSMALLINT column,
                                    CopiedInteger const& value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        auto const copy = std::make_shared<int>(value.value);
        *value.observer = copy;
        return detail::KeepAliveIfBound(
            cb,
            column,
            copy,
            SQLBindParameter(stmt, column, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER, 0, 0, copy.get(), 0, nullptr));
    }
};

/// Makes a copy of the value, then fails the bind the way a driver rejecting the parameter would.
template <>
struct SqlDataBinder<UnbindableInteger>
{
    static SQLRETURN InputParameter(SQLHSTMT /*stmt*/,
                                    SQLUSMALLINT column,
                                    UnbindableInteger const& value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        auto const copy = std::make_shared<int>(value.value);
        *value.observer = copy;
        return detail::KeepAliveIfBound(cb, column, copy, SQL_ERROR);
    }
};

} // namespace Lightweight

namespace
{

/// Creates the table @p tableName with the integer column "id" and the column "value" of type @p valueType.
void CreateTable(SqlStatement& stmt, std::string_view tableName, SqlColumnTypeDefinition const& valueType)
{
    stmt.MigrateDirect([&](auto& migration) {
        migration.CreateTable(tableName)
            .RequiredColumn("id", SqlColumnTypeDefinitions::Integer {})
            .Column("value", valueType);
    });
}

/// Reads the "value" column of the row with the given @p id of table @p tableName.
template <typename T>
T ReadValue(SqlStatement& stmt, std::string_view tableName, int id)
{
    auto const value =
        stmt.ExecuteDirectScalar<T>(std::format(R"(SELECT "value" FROM "{}" WHERE "id" = {})", tableName, id));
    REQUIRE(value.has_value());
    return value.value_or(T {});
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture, "A binder's copy lives as long as its parameter binding", "[SqlStatement]")
{
    auto stmt = SqlStatement {};
    CreateTable(stmt, "CopiedValues", SqlColumnTypeDefinitions::Integer {});
    stmt.Prepare(R"(INSERT INTO "CopiedValues" ("id", "value") VALUES (?, ?))");

    auto const firstId = 1;
    auto firstCopy = std::weak_ptr<int const> {};
    auto const firstValue = CopiedInteger { .value = 7, .observer = &firstCopy };
    stmt.BindInputParameter(1, firstId);
    stmt.BindInputParameter(2, firstValue);
    (void) stmt.Execute();
    CHECK_FALSE(firstCopy.expired());

    // Executing the same binding again reads the copy again.
    auto const secondId = 2;
    stmt.BindInputParameter(1, secondId);
    (void) stmt.Execute();
    CHECK_FALSE(firstCopy.expired());
    CHECK(ReadValue<int>(stmt, "CopiedValues", 1) == 7);
    CHECK(ReadValue<int>(stmt, "CopiedValues", 2) == 7);
    CHECK(firstCopy.expired()); // executing another query directly drops the parameter bindings

    // Binding the parameter anew after an execution releases the previous copy.
    stmt.Prepare(R"(INSERT INTO "CopiedValues" ("id", "value") VALUES (?, ?))");
    auto const thirdId = 3;
    stmt.BindInputParameter(1, thirdId);
    stmt.BindInputParameter(2, firstValue);
    (void) stmt.Execute();
    auto const executedCopy = firstCopy;
    auto secondCopy = std::weak_ptr<int const> {};
    auto const secondValue = CopiedInteger { .value = 8, .observer = &secondCopy };
    stmt.BindInputParameter(2, secondValue);
    CHECK(executedCopy.expired());
    CHECK_FALSE(secondCopy.expired());

    // Preparing another query drops every parameter binding, and with it the copy.
    stmt.Prepare(R"(SELECT COUNT(*) FROM "CopiedValues")");
    CHECK(secondCopy.expired());
}

TEST_CASE_METHOD(SqlTestFixture, "Copies handed over for one parameter before it executes are all kept", "[SqlStatement]")
{
    auto stmt = SqlStatement {};
    CreateTable(stmt, "CopiedTwice", SqlColumnTypeDefinitions::Integer {});
    stmt.Prepare(R"(INSERT INTO "CopiedTwice" ("id", "value") VALUES (1, ?))");

    auto firstCopy = std::weak_ptr<int const> {};
    auto secondCopy = std::weak_ptr<int const> {};
    auto const firstValue = CopiedInteger { .value = 1, .observer = &firstCopy };
    auto const secondValue = CopiedInteger { .value = 2, .observer = &secondCopy };
    stmt.BindInputParameter(1, firstValue);
    stmt.BindInputParameter(1, secondValue);
    (void) stmt.Execute();
    CHECK_FALSE(firstCopy.expired());
    CHECK_FALSE(secondCopy.expired());
    CHECK(ReadValue<int>(stmt, "CopiedTwice", 1) == 2);
}

TEST_CASE_METHOD(SqlTestFixture, "A bound GUID can be executed again", "[SqlStatement],[SqlGuid]")
{
    auto stmt = SqlStatement {};
    CreateTable(stmt, "ReboundGuids", SqlColumnTypeDefinitions::Guid {});
    stmt.Prepare(R"(INSERT INTO "ReboundGuids" ("id", "value") VALUES (?, ?))");

    auto const firstId = 1;
    auto const guid = SqlGuid::Create();
    stmt.BindInputParameter(1, firstId);
    stmt.BindInputParameter(2, guid);
    (void) stmt.Execute();
    auto const secondId = 2;
    stmt.BindInputParameter(1, secondId);
    (void) stmt.Execute();

    CHECK(ReadValue<SqlGuid>(stmt, "ReboundGuids", 1) == guid);
    CHECK(ReadValue<SqlGuid>(stmt, "ReboundGuids", 2) == guid);
}

TEST_CASE_METHOD(SqlTestFixture, "A bound UTF-8 string can be executed again", "[SqlStatement],[Unicode]")
{
    auto stmt = SqlStatement {};
    CreateTable(stmt, "ReboundTexts", SqlColumnTypeDefinitions::NVarchar { .size = 40 });
    stmt.Prepare(R"(INSERT INTO "ReboundTexts" ("id", "value") VALUES (?, ?))");

    auto const firstId = 1;
    auto const text = std::u8string { u8"bound once, executed twice" };
    stmt.BindInputParameter(1, firstId);
    stmt.BindInputParameter(2, text);
    (void) stmt.Execute();
    auto const secondId = 2;
    stmt.BindInputParameter(1, secondId);
    (void) stmt.Execute();

    CHECK(ReadValue<std::u8string>(stmt, "ReboundTexts", 1) == text);
    CHECK(ReadValue<std::u8string>(stmt, "ReboundTexts", 2) == text);
}

TEST_CASE_METHOD(SqlTestFixture, "A failed re-bind keeps the previous binding's copy", "[SqlStatement]")
{
    auto stmt = SqlStatement {};
    CreateTable(stmt, "FailedRebind", SqlColumnTypeDefinitions::Integer {});
    stmt.Prepare(R"(INSERT INTO "FailedRebind" ("id", "value") VALUES (?, ?))");

    auto const firstId = 1;
    auto boundCopy = std::weak_ptr<int const> {};
    auto const boundValue = CopiedInteger { .value = 7, .observer = &boundCopy };
    stmt.BindInputParameter(1, firstId);
    stmt.BindInputParameter(2, boundValue);
    (void) stmt.Execute();

    // The failed bind leaves the parameter bound to the previous copy, which must therefore survive.
    auto rejectedCopy = std::weak_ptr<int const> {};
    auto const rejectedValue = UnbindableInteger { .value = 8, .observer = &rejectedCopy };
    CHECK_THROWS_AS(stmt.BindInputParameter(2, rejectedValue), SqlException);
    CHECK(rejectedCopy.expired());
    CHECK_FALSE(boundCopy.expired());

    auto const secondId = 2;
    stmt.BindInputParameter(1, secondId);
    (void) stmt.Execute();
    CHECK(ReadValue<int>(stmt, "FailedRebind", 2) == 7);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Parameters bound by hand are read by the direct query they were bound for",
                 "[SqlStatement],[SqlGuid],[Unicode]")
{
    SqlStatement {}.MigrateDirect([](auto& migration) {
        migration.CreateTable("DirectlyBound")
            .RequiredColumn("id", SqlColumnTypeDefinitions::Integer {})
            .Column("value", SqlColumnTypeDefinitions::NVarchar { .size = 80 })
            .Column("guid", SqlColumnTypeDefinitions::Guid {});
    });

    // Both binders bind a copy they made. The direct query must neither release it nor its indicator before the
    // driver has read the parameters.
    auto stmt = SqlStatement {};
    auto const id = 1;
    auto const text = std::u8string { u8"bound by hand for a direct query, \u00e4\u00f6\u00fc" };
    auto const guid = SqlGuid::UnsafeParse("1E772AED-3E73-4C72-8684-5DFFAA17330E");
    stmt.BindInputParameter(1, id);
    stmt.BindInputParameter(2, text);
    stmt.BindInputParameter(3, guid);
    (void) stmt.ExecuteDirect(R"(INSERT INTO "DirectlyBound" ("id", "value", "guid") VALUES (?, ?, ?))");

    auto reader = SqlStatement {};
    CHECK(ReadValue<std::u8string>(reader, "DirectlyBound", 1) == text);
    CHECK(reader.ExecuteDirectScalar<SqlGuid>(R"(SELECT "guid" FROM "DirectlyBound" WHERE "id" = 1)") == guid);
}

TEST_CASE_METHOD(SqlTestFixture, "A parameter bound again after a direct query releases its previous copy", "[SqlStatement]")
{
    auto stmt = SqlStatement {};
    auto firstCopy = std::weak_ptr<int const> {};
    auto const firstValue = CopiedInteger { .value = 7, .observer = &firstCopy };
    stmt.BindInputParameter(1, firstValue);
    CHECK(stmt.ExecuteDirectScalar<int>("SELECT ?") == 7);
    CHECK_FALSE(firstCopy.expired());

    // A statement used only for direct queries replaces the copy, rather than keeping every one it was handed.
    auto secondCopy = std::weak_ptr<int const> {};
    auto const secondValue = CopiedInteger { .value = 8, .observer = &secondCopy };
    stmt.BindInputParameter(1, secondValue);
    CHECK(firstCopy.expired());
    CHECK_FALSE(secondCopy.expired());
    CHECK(stmt.ExecuteDirectScalar<int>("SELECT ?") == 8);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "A bound numeric can be executed again after a row-wise fetch",
                 "[SqlStatement],[SqlDynamicNumeric]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("NumericFilter").RequiredColumn("id", SqlColumnTypeDefinitions::Bigint {});
    });
    stmt.Prepare(R"(INSERT INTO "NumericFilter" ("id") VALUES (?))");
    for (auto const id: { std::int64_t { 1 }, std::int64_t { 2 }, std::int64_t { 3 } })
        (void) stmt.Execute(id);

    // The row-wise fetch releases the statement's scratch buffers; the bound literal must not be one of them.
    stmt.Prepare(R"(SELECT "id" FROM "NumericFilter" WHERE "id" <= ? ORDER BY "id")");
    auto const limit = SqlDynamicNumeric { .unscaledValue = 2, .precision = 10, .scale = 0 };
    stmt.BindInputParameter(1, limit);
    for (auto const execution: { 1, 2 })
    {
        INFO("execution " << execution);
        auto records = std::vector<IdRecord> {};
        auto cursor = stmt.Execute();
        cursor.FetchAllRowWise(records, 4, [](IdRecord& record) -> std::int64_t& { return record.id; });
        REQUIRE(records.size() == 2);
        CHECK(records[0].id == 1);
        CHECK(records[1].id == 2);
    }
}

TEST_CASE_METHOD(SqlTestFixture, "A prepared statement runs a native batch twice", "[SqlStatement]")
{
    auto stmt = SqlStatement {};
    CreateTable(stmt, "BatchTwice", SqlColumnTypeDefinitions::Char { .size = 1 });
    stmt.Prepare(R"(INSERT INTO "BatchTwice" ("id", "value") VALUES (?, ?))");

    // The batch's staged copies are released once it has executed; the next batch binds its own.
    auto const firstIds = std::array { 1, 2 };
    auto const firstLetters = std::array { 'a', 'b' };
    (void) stmt.ExecuteBatchNative(firstIds, firstLetters);
    auto const secondIds = std::array { 3, 4 };
    auto const secondLetters = std::array { 'c', 'd' };
    (void) stmt.ExecuteBatchNative(secondIds, secondLetters);

    CHECK(ReadValue<std::string>(stmt, "BatchTwice", 1) == "a");
    CHECK(ReadValue<std::string>(stmt, "BatchTwice", 2) == "b");
    CHECK(ReadValue<std::string>(stmt, "BatchTwice", 3) == "c");
    CHECK(ReadValue<std::string>(stmt, "BatchTwice", 4) == "d");
}

namespace
{

/// Takes and overwrites memory an execute may have released, as any later allocation could.
/// @return The buffers, to be kept alive until the next execute has read its parameters.
std::vector<std::vector<char>> Scribble()
{
    auto scribbles = std::vector<std::vector<char>> {};
    for (auto const size: std::views::iota(std::size_t { 1 }, std::size_t { 600 }))
        scribbles.emplace_back(size, 'x');
    return scribbles;
}

/// Binds @p bound once as parameter 2 of an insert into the new table @p tableName, executes the insert twice
/// (re-binding only the id), and checks that both rows read back as @p expected. The id is an int8_t, which SQLite
/// stages too, and is bound after the value: an execute that handed the slots back for reuse while the value is
/// still bound would give the re-bound id the value's slot, and the second row would store the id as its value.
template <typename Read, typename Bound>
void CheckBoundOnceExecutedTwice(std::string_view tableName,
                                 SqlColumnTypeDefinition const& valueType,
                                 Bound const& bound,
                                 Read const& expected)
{
    INFO("table " << tableName);
    auto stmt = SqlStatement {};
    CreateTable(stmt, tableName, valueType);
    stmt.Prepare(std::format(R"(INSERT INTO "{}" ("id", "value") VALUES (?, ?))", tableName));

    auto const firstId = std::int8_t { 1 };
    stmt.BindInputParameter(2, bound);
    stmt.BindInputParameter(1, firstId);
    (void) stmt.Execute();

    // The second execute reads parameter 2 from whatever the binder staged for the first one.
    auto const scribbles = Scribble();
    auto const secondId = std::int8_t { 2 };
    stmt.BindInputParameter(1, secondId);
    (void) stmt.Execute();

    CHECK(ReadValue<Read>(stmt, tableName, 1) == expected);
    CHECK(ReadValue<Read>(stmt, tableName, 2) == expected);
}

/// Binds @p value once, directly and held in a SqlVariant, and checks that a second execute stores it again.
template <typename T>
void CheckValueAndVariantExecutedTwice(std::string_view tableName, SqlColumnTypeDefinition const& valueType, T const& value)
{
    CheckBoundOnceExecutedTwice(tableName, valueType, value, value);
    auto const variant = SqlVariant { SqlVariant::InnerType { std::in_place_type<T>, value } };
    CheckBoundOnceExecutedTwice(std::format("{}Variant", tableName), valueType, variant, value);
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture, "A parameter staged by the binder survives a second execute", "[SqlStatement]")
{
    using namespace std::chrono_literals;

    // On SQLite, int8_t and uint32_t bind a 64-bit copy; elsewhere they, and the other integers, bind in place.
    CheckValueAndVariantExecutedTwice("StagedInt8", SqlColumnTypeDefinitions::Bigint {}, std::int8_t { -128 });
    CheckValueAndVariantExecutedTwice("StagedUInt16", SqlColumnTypeDefinitions::Bigint {}, std::uint16_t { 65535 });
    CheckValueAndVariantExecutedTwice("StagedUInt32", SqlColumnTypeDefinitions::Bigint {}, std::uint32_t { 4294967295U });
    CheckValueAndVariantExecutedTwice("StagedUInt64", SqlColumnTypeDefinitions::Bigint {}, 9'223'372'036'854'775'807ULL);
    CheckValueAndVariantExecutedTwice("StagedBool", SqlColumnTypeDefinitions::Bool {}, true);

    // Narrow text binds a UTF-16 copy where the driver would reinterpret its bytes (psqlODBC on Windows, SQLite's
    // OEMCP option); UTF-16 text and a fixed-capacity UTF-16 string bind in place.
    CheckValueAndVariantExecutedTwice(
        "StagedNarrowText", SqlColumnTypeDefinitions::NVarchar { .size = 40 }, std::string { "bound once" });
    CheckValueAndVariantExecutedTwice(
        "StagedWideText", SqlColumnTypeDefinitions::NVarchar { .size = 40 }, std::u16string { u"gebunden äöü" });
    CheckBoundOnceExecutedTwice("StagedFixedWideText",
                                SqlColumnTypeDefinitions::NVarchar { .size = 40 },
                                SqlUtf16String<20> { u"fest äöü" },
                                std::u16string { u"fest äöü" });

    // The legacy SQL Server driver binds a truncated copy of a date-time; a GUID binds a wire-order copy, or its text
    // on SQLite; a decimal binds its literal. The in-box SQL Server driver (SQLSRV32.DLL) implements no date
    // parameter: it answers HYC00.
    auto const probe = SqlStatement {};
    if (probe.Connection().ServerType() != SqlServerType::MICROSOFT_SQL || probe.Connection().DriverName() != "SQLSRV32.DLL")
        CheckValueAndVariantExecutedTwice(
            "StagedDate", SqlColumnTypeDefinitions::Date {}, SqlDate { 2026y, std::chrono::May, 15d });
    CheckValueAndVariantExecutedTwice(
        "StagedDateTime",
        SqlColumnTypeDefinitions::DateTime {},
        SqlDateTime { 2026y / std::chrono::May / 15d,
                      std::chrono::hh_mm_ss<SqlDateTime::duration_type> { 12h + 34min + 56s } });
    CheckValueAndVariantExecutedTwice(
        "StagedGuid", SqlColumnTypeDefinitions::Guid {}, SqlGuid::UnsafeParse("1E772AED-3E73-4C72-8684-5DFFAA17330E"));
    CheckValueAndVariantExecutedTwice("StagedNumeric",
                                      SqlColumnTypeDefinitions::Decimal { .precision = 18, .scale = 4 },
                                      SqlDynamicNumeric { .unscaledValue = -1'234'567, .precision = 18, .scale = 4 });
}

namespace
{

/// Executes @p stmt's binding once more.
/// @return The SQLSTATE the execute failed with, or "none".
std::string StateOfExecute(SqlStatement& stmt)
{
    try
    {
        (void) stmt.Execute();
        return "none";
    }
    catch (SqlException const& error)
    {
        return error.info().sqlState;
    }
}

/// The number of rows of table @p tableName, read through a statement of its own.
int RowCountOf(std::string_view tableName)
{
    return SqlStatement {}.ExecuteDirectScalar<int>(std::format(R"(SELECT COUNT(*) FROM "{}")", tableName)).value_or(-1);
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture,
                 "A bind by hand after an execute with arguments does not execute that execute's values again",
                 "[SqlStatement]")
{
    auto stmt = SqlStatement {};
    CreateTable(stmt, "StaleRound", SqlColumnTypeDefinitions::NVarchar { .size = 20 });
    stmt.Prepare(R"(INSERT INTO "StaleRound" ("id", "value") VALUES (?, ?))");

    // The arguments are temporaries of the call; the copy parameter 1's binder made is kept while the binding lasts.
    auto roundCopy = std::weak_ptr<int const> {};
    (void) stmt.Execute(CopiedInteger { .value = 1, .observer = &roundCopy }, std::string { "first" });
    CHECK_FALSE(roundCopy.expired());

    // Binding parameter 2 by hand ends that round's bindings: parameter 1, not bound again, fails the execute
    // instead of reading a value that is gone.
    auto const second = std::string { "second" };
    stmt.BindInputParameter(2, second);
    CHECK(roundCopy.expired());
    auto const state = StateOfExecute(stmt);
    INFO("an execute with parameter 1 unbound failed with " << state);
    CHECK(state != "none");
    CHECK(RowCountOf("StaleRound") == 1);

    // Bound again, both parameters execute, any number of times.
    auto const secondId = 2;
    stmt.BindInputParameter(1, secondId);
    (void) stmt.Execute();
    auto const thirdId = 3;
    stmt.BindInputParameter(1, thirdId);
    (void) stmt.Execute();
    CHECK(RowCountOf("StaleRound") == 3);
    auto reader = SqlStatement {};
    CHECK(ReadValue<std::string>(reader, "StaleRound", 3) == "second");
}

TEST_CASE_METHOD(SqlTestFixture,
                 "A bind by hand after an execute with arguments that failed does not execute its values again",
                 "[SqlStatement]")
{
    auto stmt = SqlStatement {};
    CreateTable(stmt, "StaleFailedRound", SqlColumnTypeDefinitions::Integer {});
    stmt.Prepare(R"(INSERT INTO "StaleFailedRound" ("id", "value") VALUES (?, ?))");

    // Parameter 1 binds, parameter 2's bind fails: the call throws with parameter 1 bound to its temporary.
    auto roundCopy = std::weak_ptr<int const> {};
    auto rejectedCopy = std::weak_ptr<int const> {};
    CHECK_THROWS_AS(stmt.Execute(CopiedInteger { .value = 1, .observer = &roundCopy },
                                 UnbindableInteger { .value = 2, .observer = &rejectedCopy }),
                    SqlException);
    CHECK_FALSE(roundCopy.expired());

    auto const value = 7;
    stmt.BindInputParameter(2, value);
    CHECK(roundCopy.expired());
    auto const state = StateOfExecute(stmt);
    INFO("an execute with parameter 1 unbound failed with " << state);
    CHECK(state != "none");
    CHECK(RowCountOf("StaleFailedRound") == 0);
}

TEST_CASE_METHOD(SqlTestFixture, "A bind by hand after a batch does not execute the batch's values again", "[SqlStatement]")
{
    auto stmt = SqlStatement {};
    CreateTable(stmt, "StaleBatch", SqlColumnTypeDefinitions::Integer {});
    stmt.Prepare(R"(INSERT INTO "StaleBatch" ("id", "value") VALUES (?, ?))");
    {
        auto const ids = std::array { 1, 2 };
        auto const values = std::array { 10, 20 };
        (void) stmt.ExecuteBatchNative(ids, values);
    }

    auto const value = 30;
    stmt.BindInputParameter(2, value);
    auto const state = StateOfExecute(stmt);
    INFO("an execute with parameter 1 unbound failed with " << state);
    CHECK(state != "none");
    CHECK(RowCountOf("StaleBatch") == 2);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "A bind by hand after ExecuteWithVariants does not execute its values again",
                 "[SqlStatement]")
{
    auto stmt = SqlStatement {};
    CreateTable(stmt, "StaleVariants", SqlColumnTypeDefinitions::Integer {});
    stmt.Prepare(R"(INSERT INTO "StaleVariants" ("id", "value") VALUES (?, ?))");
    (void) stmt.ExecuteWithVariants({ SqlVariant { 1 }, SqlVariant { 10 } });

    auto const value = 20;
    stmt.BindInputParameter(2, value);
    auto const state = StateOfExecute(stmt);
    INFO("an execute with parameter 1 unbound failed with " << state);
    CHECK(state != "none");
    CHECK(RowCountOf("StaleVariants") == 1);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "A bind by hand after ExecuteBatchSoft does not execute the batch's values again",
                 "[SqlStatement]")
{
    auto stmt = SqlStatement {};
    CreateTable(stmt, "StaleSoftBatch", SqlColumnTypeDefinitions::Integer {});
    stmt.Prepare(R"(INSERT INTO "StaleSoftBatch" ("id", "value") VALUES (?, ?))");
    {
        auto const ids = std::vector { 1, 2 };
        auto const values = std::vector { 10, 20 };
        (void) stmt.ExecuteBatchSoft(ids, values);
    }

    auto const value = 30;
    stmt.BindInputParameter(2, value);
    auto const state = StateOfExecute(stmt);
    INFO("an execute with parameter 1 unbound failed with " << state);
    CHECK(state != "none");
    CHECK(RowCountOf("StaleSoftBatch") == 2);
}

namespace
{

/// A row of a row-major batch.
struct StaleRow
{
    int id {};
    int value {};
};

} // namespace

TEST_CASE_METHOD(SqlTestFixture,
                 "A bind by hand after a row-major batch does not execute the batch's values again",
                 "[SqlStatement]")
{
    auto stmt = SqlStatement {};
    CreateTable(stmt, "StaleRowBatch", SqlColumnTypeDefinitions::Integer {});
    stmt.Prepare(R"(INSERT INTO "StaleRowBatch" ("id", "value") VALUES (?, ?))");
    {
        auto const rows = std::vector { StaleRow { .id = 1, .value = 10 }, StaleRow { .id = 2, .value = 20 } };
        (void) stmt.ExecuteBatch(
            rows,
            [](StaleRow const& row) -> int const& { return row.id; },
            [](StaleRow const& row) -> int const& { return row.value; });
    }

    auto const value = 30;
    stmt.BindInputParameter(2, value);
    auto const state = StateOfExecute(stmt);
    INFO("an execute with parameter 1 unbound failed with " << state);
    CHECK(state != "none");
    CHECK(RowCountOf("StaleRowBatch") == 2);
}

namespace
{

/// A value whose binder takes a slot of its parameter and then throws.
struct ThrowingValue
{
};

/// A row of a row-wise batch whose optional column takes row-strided indicator storage.
struct OptionalRow
{
    std::int64_t id {};
    std::optional<std::int64_t> value;
};

} // namespace

namespace Lightweight
{

/// Takes a staging slot of its parameter, then throws, as a binder may that is not @c noexcept.
template <>
struct SqlDataBinder<ThrowingValue>
{
    static SQLRETURN InputParameter(SQLHSTMT /*stmt*/,
                                    SQLUSMALLINT /*column*/,
                                    ThrowingValue const& /*value*/,
                                    SqlDataBinderCallback& cb)
    {
        (void) cb.ProvideBatchStagingBuffer(sizeof(std::int64_t));
        throw std::runtime_error { "binder failed" };
    }
};

} // namespace Lightweight

TEST_CASE_METHOD(SqlTestFixture, "A binder that throws leaves no bind in progress behind", "[SqlStatement]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("AfterThrowingBinder")
            .RequiredColumn("id", SqlColumnTypeDefinitions::Bigint {})
            .Column("value", SqlColumnTypeDefinitions::Bigint {});
    });
    stmt.Prepare(R"(INSERT INTO "AfterThrowingBinder" ("id", "value") VALUES (?, ?))");
    auto const throwing = ThrowingValue {};
    CHECK_THROWS_AS(stmt.BindInputParameter(2, throwing), std::runtime_error);

    // A batch whose binders take their storage outside any parameter bind, after the throw.
    stmt.Prepare(R"(INSERT INTO "AfterThrowingBinder" ("id", "value") VALUES (?, ?))");
    auto const rows = std::vector { OptionalRow { .id = 1, .value = 10 },
                                    OptionalRow { .id = 2, .value = std::nullopt },
                                    OptionalRow { .id = 3, .value = 30 } };
    (void) stmt.ExecuteBatch(
        rows,
        [](OptionalRow const& row) -> std::int64_t const& { return row.id; },
        [](OptionalRow const& row) -> std::optional<std::int64_t> const& { return row.value; });

    auto reader = SqlStatement {};
    CHECK(RowCountOf("AfterThrowingBinder") == 3);
    CHECK(ReadValue<std::int64_t>(reader, "AfterThrowingBinder", 1) == 10);
    CHECK(reader.ExecuteDirectScalar<std::int64_t>(R"(SELECT "value" FROM "AfterThrowingBinder" WHERE "id" = 2)")
          == std::nullopt);
    CHECK(ReadValue<std::int64_t>(reader, "AfterThrowingBinder", 3) == 30);
}

namespace
{

/// A non-nullable INTEGER raw batch column over @p values, with @p indicators sized alike.
SqlRawColumn RawIntegerBatchColumn(std::span<std::int32_t const> values, std::span<SQLLEN const> indicators)
{
    return SqlRawColumn {
        .metadata = { .cType = SQL_C_SLONG,
                      .sqlType = SQL_INTEGER,
                      .size = 0,
                      .decimalDigits = 0,
                      .nullable = SQL_NO_NULLS,
                      .bufferLength = sizeof(std::int32_t) },
        .data = std::as_bytes(values),
        .indicators = indicators,
    };
}

/// Binds a copied UTF-8 text, a copied GUID and a CopiedInteger by hand, has @p rejectedBatch refused before it
/// binds anything, then checks that the copies are still kept and that executing the hand-bound parameters
/// stores exactly their values.
template <typename RejectedBatch>
void CheckRejectedRawBatchKeepsBindings(std::string_view tableName, RejectedBatch const& rejectedBatch)
{
    INFO("table " << tableName);
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([&](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable(tableName)
            .Column("Text", SqlColumnTypeDefinitions::NVarchar { .size = 60 })
            .Column("Guid", SqlColumnTypeDefinitions::Guid {})
            .Column("Number", SqlColumnTypeDefinitions::Integer {});
    });
    stmt.Prepare(std::format(R"(INSERT INTO "{}" ("Text", "Guid", "Number") VALUES (?, ?, ?))", tableName));
    auto const text = std::u8string { u8"bound by hand before a rejected batch, \u00e4\u00f6\u00fc" };
    auto const guid = SqlGuid::UnsafeParse("1E772AED-3E73-4C72-8684-5DFFAA17330E");
    auto numberCopy = std::weak_ptr<int const> {};
    auto const number = CopiedInteger { .value = 42, .observer = &numberCopy };
    stmt.BindInputParameter(1, text);
    stmt.BindInputParameter(2, guid);
    stmt.BindInputParameter(3, number);

    // One column for three parameters: the batch is refused before it binds anything.
    auto const ids = std::array<std::int32_t, 1> { 1 };
    auto const indicators = std::array<SQLLEN, 1> { sizeof(std::int32_t) };
    auto const columns = std::array { RawIntegerBatchColumn(ids, indicators) };
    CHECK_THROWS_AS(rejectedBatch(stmt, std::span<SqlRawColumn const> { columns }), std::invalid_argument);

    // The copies are still kept, whatever the allocator does with released memory.
    CHECK_FALSE(numberCopy.expired());

    // Memory a release of the copies would have freed is taken and overwritten, as any later allocation could.
    auto scribbles = std::vector<std::vector<char>> {};
    for (auto const size: std::views::iota(std::size_t { 1 }, std::size_t { 600 }))
        scribbles.emplace_back(size, 'x');

    (void) stmt.Execute();
    auto reader = SqlStatement {};
    auto cursor = reader.ExecuteDirect(std::format(R"(SELECT "Text", "Guid", "Number" FROM "{}")", tableName));
    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<std::u8string>(1) == text);
    CHECK(cursor.GetColumn<SqlGuid>(2) == guid);
    CHECK(cursor.GetColumn<int>(3) == 42);
    CHECK_FALSE(cursor.FetchRow());
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture,
                 "A raw column batch refused for its column count leaves the hand-bound parameters intact",
                 "[SqlStatement]")
{
    CheckRejectedRawBatchKeepsBindings("RejectedRawBatch", [](SqlStatement& stmt, std::span<SqlRawColumn const> columns) {
        (void) stmt.ExecuteBatch(columns, columns.front().indicators.size());
    });
}

TEST_CASE_METHOD(SqlTestFixture,
                 "A parameter bound again after a failed execute releases its previous copy",
                 "[SqlStatement]")
{
    auto stmt = SqlStatement {};
    CreateTable(stmt, "FailedExecutes", SqlColumnTypeDefinitions::Integer {});
    stmt.Prepare(R"(INSERT INTO "FailedExecutes" ("id", "value") VALUES (?, ?))");

    // "id" is NOT NULL, so every execute of this binding fails.
    auto const missingId = std::optional<int> {};
    stmt.BindInputParameter(1, missingId);
    auto previousCopy = std::weak_ptr<int const> {};
    for (auto const round: { 1, 2, 3 })
    {
        INFO("round " << round);
        auto copy = std::weak_ptr<int const> {};
        auto const value = CopiedInteger { .value = round, .observer = &copy };
        stmt.BindInputParameter(2, value);
        // The parameter is bound anew after an execute: its previous copy is no longer bound, whatever the
        // execute's outcome was.
        CHECK(previousCopy.expired());
        CHECK_FALSE(copy.expired());
        CHECK_THROWS_AS(stmt.Execute(), SqlException);
        previousCopy = copy;
    }
}

TEST_CASE_METHOD(
    SqlTestFixture,
    "A raw column batch with a status array refused for its column count leaves the hand-bound parameters intact",
    "[SqlStatement]")
{
    CheckRejectedRawBatchKeepsBindings(
        "RejectedRawStatusBatch", [](SqlStatement& stmt, std::span<SqlRawColumn const> columns) {
            auto status = std::array<SQLUSMALLINT, 1> {};
            auto processed = SQLULEN {};
            (void) stmt.ExecuteBatch(columns, columns.front().indicators.size(), status, processed);
        });
}
