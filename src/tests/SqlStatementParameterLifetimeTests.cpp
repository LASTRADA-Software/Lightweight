// SPDX-License-Identifier: Apache-2.0

#include "Utils.hpp"

#include <Lightweight/DataBinder/SqlDynamicNumeric.hpp>
#include <Lightweight/DataBinder/SqlGuid.hpp>
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    #include <Lightweight/DataBinder/SqlRawColumn.hpp>
#endif
#include <Lightweight/Lightweight.hpp>

// Only a build with the SQLite3 driver declares Driver::Sqlite3.
#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    #include <Lightweight/Driver/Sqlite3/Statement.hpp>
#endif

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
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

namespace
{

/// The copy a @ref CopiedInteger binder makes: the integer, and its text, which the native SQLite3 binder binds.
///
/// SQLite copies an integer at bind time, but references the bytes of a text bound to a statement without result
/// columns, as an ODBC driver references a bound integer: binding the text makes the copy's lifetime matter there.
struct IntegerCopy
{
    int value {};
    std::string text;
};

/// Makes the copy of @p value and reports it to @p observer.
/// @return The copy, sharing ownership with the integer the observer watches.
std::shared_ptr<IntegerCopy> MakeCopy(int value, std::weak_ptr<int const>& observer)
{
    auto copy = std::make_shared<IntegerCopy>(IntegerCopy { .value = value, .text = std::to_string(value) });
    observer = std::shared_ptr<int const> { copy, &copy->value };
    return copy;
}

} // namespace

namespace Lightweight
{

/// Binds a heap copy of the value, as the converting binders do, and hands it to the statement.
template <>
struct SqlDataBinder<CopiedInteger>
{
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                    SqlColumnIndex column,
                                    CopiedInteger const& value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        auto const copy = MakeCopy(value.value, *value.observer);
        return detail::KeepAliveIfBound(
            cb,
            column,
            copy,
            Driver::Odbc::ToResult(SQLBindParameter(
                stmt.handle, column, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER, 0, 0, &copy->value, 0, nullptr)));
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    CopiedInteger const& value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        auto const copy = MakeCopy(value.value, *value.observer);
        return detail::KeepAliveIfBound(cb, column, copy, Driver::Sqlite3::BindText(stmt, column, copy->text));
    }
#endif
};

/// Makes a copy of the value, then fails the bind the way a driver rejecting the parameter would.
template <>
struct SqlDataBinder<UnbindableInteger>
{
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static SqlResult InputParameter(Driver::Odbc::Statement& /*stmt*/,
                                    SqlColumnIndex column,
                                    UnbindableInteger const& value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        return detail::KeepAliveIfBound(cb, column, MakeCopy(value.value, *value.observer), SqlResult::Error);
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    static SqlResult InputParameter(Driver::Sqlite3::Statement& /*stmt*/,
                                    SqlColumnIndex column,
                                    UnbindableInteger const& value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        return detail::KeepAliveIfBound(cb, column, MakeCopy(value.value, *value.observer), SqlResult::Error);
    }
#endif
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
    // The native SQLite3 driver binds a parameter to a prepared statement: none exists before ExecuteDirect(), so the
    // bind by hand itself fails there (HY010 "no statement is prepared", see data-binder.md).
    UNSUPPORTED_DRIVER(stmt, SqlDriverId::Sqlite3);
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
    // Parameters bound by hand for a direct query: ODBC's (see "Parameters bound by hand are read by the direct query").
    UNSUPPORTED_DRIVER(stmt, SqlDriverId::Sqlite3);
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
    UNSUPPORTED_DRIVER(stmt, SqlDriverId::Sqlite3); // ExecuteBatchNative is ODBC's (parameter arrays)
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
    // ExecuteBatchNative is ODBC's (parameter arrays); the native driver's batches are the soft and row-major ones below.
    UNSUPPORTED_DRIVER(stmt, SqlDriverId::Sqlite3);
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
    // Generic over the driver's statement: it throws before reaching any driver.
    static SqlResult InputParameter(auto& /*stmt*/,
                                    SqlColumnIndex /*column*/,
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

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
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
#endif

} // namespace

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
TEST_CASE_METHOD(SqlTestFixture,
                 "A raw column batch refused for its column count leaves the hand-bound parameters intact",
                 "[SqlStatement]")
{
    CheckRejectedRawBatchKeepsBindings("RejectedRawBatch", [](SqlStatement& stmt, std::span<SqlRawColumn const> columns) {
        (void) stmt.ExecuteBatch(columns, columns.front().indicators.size());
    });
}
#endif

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

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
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
#endif

namespace
{

/// What the binder of one parameter took through @ref RecordingCallback over a loop of binds: the distinct indicator
/// and staging slots, the copies it handed over, and the most of each that one bind took.
struct BindRecord
{
    std::vector<SqlIndicator const*> indicators;
    std::vector<std::byte const*> stagingBuffers;
    std::vector<std::weak_ptr<void const>> copies;
    std::size_t mostIndicatorsInOneBind = 0;
    std::size_t mostStagingBuffersInOneBind = 0;
    std::size_t mostCopiesInOneBind = 0;

    /// @return The copies still alive.
    [[nodiscard]] std::size_t LiveCopies() const
    {
        return static_cast<std::size_t>(std::ranges::count_if(copies, [](auto const& copy) { return !copy.expired(); }));
    }
};

/// Forwards every call of one bind to the statement's callback, recording into a @ref BindRecord the indicator and
/// staging slots and the copies the library's binder takes through it.
class RecordingCallback final: public SqlDataBinderCallback
{
  public:
    RecordingCallback(SqlDataBinderCallback& statement, BindRecord& record) noexcept:
        m_statement { &statement },
        m_record { &record }
    {
    }

    /// Records the most slots and copies this bind took.
    void Finish() const noexcept
    {
        m_record->mostIndicatorsInOneBind = (std::max) (m_record->mostIndicatorsInOneBind, m_indicators);
        m_record->mostStagingBuffersInOneBind = (std::max) (m_record->mostStagingBuffersInOneBind, m_stagingBuffers);
        m_record->mostCopiesInOneBind = (std::max) (m_record->mostCopiesInOneBind, m_copies);
    }

    void PlanPostExecuteCallback(std::function<void()>&& callback) override
    {
        m_statement->PlanPostExecuteCallback(std::move(callback));
    }

    void KeepInputParameterAlive(SqlColumnIndex column, std::shared_ptr<void const> buffer) override
    {
        m_record->copies.emplace_back(buffer);
        ++m_copies;
        m_statement->KeepInputParameterAlive(column, std::move(buffer));
    }

    void PlanPostProcessOutputColumn(std::function<void()>&& callback) override
    {
        m_statement->PlanPostProcessOutputColumn(std::move(callback));
    }

    void PlanPreFetchOutputColumn(SqlOutputColumnPreFetch const& step) override
    {
        m_statement->PlanPreFetchOutputColumn(step);
    }

    [[nodiscard]] std::size_t MinimumOutputColumnSize(SqlColumnIndex column, SqlOutputColumnLength length) override
    {
        return m_statement->MinimumOutputColumnSize(column, length);
    }

    SqlIndicator* ProvideInputIndicator() override
    {
        auto* const indicator = m_statement->ProvideInputIndicator();
        if (!std::ranges::contains(m_record->indicators, indicator))
            m_record->indicators.push_back(indicator);
        ++m_indicators;
        return indicator;
    }

    SqlIndicator* ProvideInputIndicators(size_t rowCount) override
    {
        return m_statement->ProvideInputIndicators(rowCount);
    }

    std::byte* ProvideBatchStagingBuffer(std::size_t byteCount) override
    {
        auto* const buffer = m_statement->ProvideBatchStagingBuffer(byteCount);
        if (!std::ranges::contains(m_record->stagingBuffers, buffer))
            m_record->stagingBuffers.push_back(buffer);
        ++m_stagingBuffers;
        return buffer;
    }

    [[nodiscard]] SqlServerType ServerType() const noexcept override
    {
        return m_statement->ServerType();
    }

    [[nodiscard]] std::string const& DriverName() const noexcept override
    {
        return m_statement->DriverName();
    }

    [[nodiscard]] detail::NarrowTextBinding NarrowTextBindingMode() const noexcept override
    {
        return m_statement->NarrowTextBindingMode();
    }

    [[nodiscard]] std::optional<std::int16_t> DescribeInputParameterType(SqlColumnIndex column) noexcept override
    {
        return m_statement->DescribeInputParameterType(column);
    }

    [[nodiscard]] std::optional<std::int16_t> DescribeResultColumnType(SqlColumnIndex column) const noexcept override
    {
        return m_statement->DescribeResultColumnType(column);
    }

    void ReportInputParameterError(SqlErrorInfo const& error) noexcept override
    {
        m_statement->ReportInputParameterError(error);
    }

    [[nodiscard]] bool ConvertsNarrowIntegerCTypes() const noexcept override
    {
        return m_statement->ConvertsNarrowIntegerCTypes();
    }

    [[nodiscard]] SqlOutputColumnStaging* ProvideOutputColumnStaging(SqlColumnIndex column) override
    {
        return m_statement->ProvideOutputColumnStaging(column);
    }

    [[nodiscard]] bool BooleanTrueMayBeMinusOne() const noexcept override
    {
        return m_statement->BooleanTrueMayBeMinusOne();
    }

  private:
    SqlDataBinderCallback* m_statement;
    BindRecord* m_record;
    std::size_t m_indicators = 0;
    std::size_t m_stagingBuffers = 0;
    std::size_t m_copies = 0;
};

/// A value bound through the library's own binder, with what that binder takes recorded into @c record.
template <typename T>
struct Recorded
{
    T value {};
    BindRecord* record {};
};

} // namespace

template <typename T>
struct Lightweight::SqlDataBinder<Recorded<T>>
{
    // Generic over the driver's statement: the library's binder of T binds through whichever driver it is.
    static SqlResult InputParameter(auto& stmt,
                                    SqlColumnIndex column,
                                    Recorded<T> const& recorded,
                                    SqlDataBinderCallback& cb)
    {
        auto recording = RecordingCallback { cb, *recorded.record };
        auto const result = Driver::BindInputParameter(stmt, column, recorded.value, recording);
        recording.Finish();
        return result;
    }

    static std::string Inspect(Recorded<T> const& /*recorded*/) noexcept
    {
        return "recorded";
    }
};

TEST_CASE_METHOD(SqlTestFixture,
                 "The library's binders bound by hand in a loop hold at most two bindings' slots and one bind's copies",
                 "[SqlStatement][ParameterSlots]")
{
    using namespace std::chrono_literals;

    // The in-box SQL Server driver (SQLSRV32.DLL) implements no date or time parameter: it answers HYC00.
    auto stmt = SqlStatement {};
    auto const bindsDateAndTime =
        stmt.Connection().ServerType() != SqlServerType::MICROSOFT_SQL || stmt.Connection().DriverName() != "SQLSRV32.DLL";
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("RecordedBinds")
            .PrimaryKey("Id", SqlColumnTypeDefinitions::Integer {})
            .Column("O", SqlColumnTypeDefinitions::Integer {})
            .Column("S", SqlColumnTypeDefinitions::Varchar { .size = 40 })
            .Column("W", SqlColumnTypeDefinitions::NVarchar { .size = 40 })
            .Column("U8", SqlColumnTypeDefinitions::NVarchar { .size = 40 })
            .Column("G", SqlColumnTypeDefinitions::Guid {})
            .Column("N", SqlColumnTypeDefinitions::Decimal { .precision = 18, .scale = 4 })
            .Column("DT", SqlColumnTypeDefinitions::DateTime {})
            .Column("I8", SqlColumnTypeDefinitions::Bigint {})
            .Column("U32", SqlColumnTypeDefinitions::Bigint {})
            .Column("D", SqlColumnTypeDefinitions::Date {})
            .Column("T", SqlColumnTypeDefinitions::Time {})
            .Column("U32S", SqlColumnTypeDefinitions::NVarchar { .size = 40 });
    });
    auto const columns =
        std::string { bindsDateAndTime ? R"("Id", "O", "S", "W", "U8", "G", "N", "DT", "I8", "U32", "U32S", "D", "T")"
                                       : R"("Id", "O", "S", "W", "U8", "G", "N", "DT", "I8", "U32", "U32S")" };
    auto const markers =
        std::string { bindsDateAndTime ? "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?" : "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?" };
    stmt.Prepare(std::format(R"(INSERT INTO "RecordedBinds" ({}) VALUES ({}))", columns, markers));

    constexpr auto Rounds = 300;
    auto records = std::array<BindRecord, 13> {};
    for (auto const id: std::views::iota(1, Rounds + 1))
    {
        auto guid = SqlGuid {};
        std::ranges::fill(guid.data, static_cast<std::uint8_t>(id % 251));
        auto const idValue = Recorded<int> { .value = id, .record = records.data() };
        auto const optional = Recorded<std::optional<int>> { .value = id % 2 == 0 ? std::optional { id } : std::nullopt,
                                                             .record = &records[1] };
        auto const text = Recorded<std::string> { .value = std::format("text {}", id), .record = &records[2] };
        auto const wideText =
            Recorded<std::u16string> { .value = std::u16string(static_cast<std::size_t>(1 + (id % 30)), u'ä'),
                                       .record = &records[3] };
        auto const utf8Text =
            Recorded<std::u8string> { .value = std::u8string { u8"äöü " }
                                               + std::u8string(static_cast<std::size_t>(1 + (id % 9)), u8'x'),
                                      .record = &records[4] };
        auto const guidValue = Recorded<SqlGuid> { .value = guid, .record = &records[5] };
        auto const number = Recorded<SqlDynamicNumeric> {
            .value = SqlDynamicNumeric { .unscaledValue = (id * 12'345) - 6'000'000, .precision = 18, .scale = 4 },
            .record = &records[6]
        };
        auto const dateTime =
            Recorded<SqlDateTime> { .value = SqlDateTime { 2026y / std::chrono::January / 1d,
                                                           std::chrono::hh_mm_ss<SqlDateTime::duration_type> {
                                                               std::chrono::seconds { id % 86'400 } } },
                                    .record = &records[7] };
        auto const small =
            Recorded<std::int8_t> { .value = static_cast<std::int8_t>((id % 256) - 128), .record = &records[8] };
        auto const large =
            Recorded<std::uint32_t> { .value = 4'294'967'295U - static_cast<std::uint32_t>(id), .record = &records[9] };
        auto const date = Recorded<SqlDate> { .value = SqlDate { std::chrono::year_month_day {
                                                  std::chrono::sys_days { 2026y / std::chrono::May / 1d }
                                                  + std::chrono::days { id % 28 } } },
                                              .record = &records[11] };
        auto const time = Recorded<SqlTime> { .value = SqlTime { std::chrono::hours { id % 24 },
                                                                 std::chrono::minutes { id % 60 },
                                                                 std::chrono::seconds { 0 } },
                                              .record = &records[12] };
        // UTF-32 text is converted on every driver: the binder hands its converted copy to the statement.
        auto const utf32Text =
            Recorded<std::u32string> { .value = std::u32string { U"äöü " }
                                                + std::u32string(static_cast<std::size_t>(1 + (id % 9)), U'y'),
                                       .record = &records[10] };
        stmt.BindInputParameter(1, idValue);
        stmt.BindInputParameter(2, optional);
        stmt.BindInputParameter(3, text);
        stmt.BindInputParameter(4, wideText);
        stmt.BindInputParameter(5, utf8Text);
        stmt.BindInputParameter(6, guidValue);
        stmt.BindInputParameter(7, number);
        stmt.BindInputParameter(8, dateTime);
        stmt.BindInputParameter(9, small);
        stmt.BindInputParameter(10, large);
        stmt.BindInputParameter(11, utf32Text);
        if (bindsDateAndTime)
        {
            stmt.BindInputParameter(12, date);
            stmt.BindInputParameter(13, time);
        }
        (void) stmt.Execute();
    }

    // Each parameter alternates between the slots of its bound binding and those of its next one, and keeps only the
    // copies of its last bind: what it holds does not grow with the rounds.
    for (auto const index: std::views::iota(std::size_t { 0 }, records.size()))
    {
        auto const& record = records[index];
        INFO("parameter " << (index + 1));
        CHECK(record.indicators.size() <= 2 * record.mostIndicatorsInOneBind);
        CHECK(record.stagingBuffers.size() <= 2 * record.mostStagingBuffersInOneBind);
        CHECK(record.LiveCopies() <= record.mostCopiesInOneBind);
    }
    // The UTF-32 text hands a converted copy over on every driver, so the copy bound above is a real one: of the
    // copies of all rounds, only the last bind's is kept.
    auto const& utf32Record = records[10];
    CHECK(utf32Record.mostCopiesInOneBind >= 1);
    CHECK(utf32Record.copies.size() >= static_cast<std::size_t>(Rounds));
    CHECK(utf32Record.LiveCopies() == utf32Record.mostCopiesInOneBind);

    CHECK(stmt.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "RecordedBinds")") == std::optional { Rounds });
    auto reader = SqlStatement {};
    auto cursor =
        reader.ExecuteDirect(std::format(R"(SELECT "S", "N", "U32S" FROM "RecordedBinds" WHERE "Id" = {})", Rounds));
    REQUIRE(cursor.FetchRow());
    auto const storedText = cursor.GetColumn<std::string>(1);
    auto const storedNumber = cursor.GetColumn<SqlDynamicNumeric>(2);
    auto const storedUtf32Text = cursor.GetColumn<std::u32string>(3);
    CHECK(storedText == std::format("text {}", Rounds));
    CHECK(storedNumber == SqlDynamicNumeric { .unscaledValue = (Rounds * 12'345) - 6'000'000, .precision = 18, .scale = 4 });
    CHECK((storedUtf32Text == std::u32string { U"äöü yyyy" }));
}
