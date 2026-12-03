// SPDX-License-Identifier: Apache-2.0

#include "Utils.hpp"

#include <Lightweight/DataBinder/SqlBinary.hpp>
#include <Lightweight/DataBinder/SqlDynamicBinary.hpp>
#include <Lightweight/DataBinder/SqlText.hpp>
#include <Lightweight/Lightweight.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

using namespace Lightweight;

// ================================================================================================
// SqlBinary round-trips through a VARBINARY column
// ================================================================================================

TEST_CASE_METHOD(SqlTestFixture, "SqlBinary: small payload round-trip", "[SqlBinary]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("Bin").RequiredColumn("payload", SqlColumnTypeDefinitions::VarBinary { .size = 64 });
    });

    auto const inputValue = SqlBinary { 0x00, 0x01, 0xFF, 0xAA, 0x55 };
    stmt.Prepare(R"(INSERT INTO "Bin" ("payload") VALUES (?))");
    (void) stmt.Execute(inputValue);

    auto const fetched = stmt.ExecuteDirectScalar<SqlBinary>(R"(SELECT "payload" FROM "Bin")");
    REQUIRE(fetched.has_value());
    if (fetched.has_value())
        CHECK(*fetched == inputValue);
}

TEST_CASE_METHOD(SqlTestFixture, "SqlBinary: empty payload round-trip", "[SqlBinary]")
{
    // Pins the contract: an empty SqlBinary{} binds and round-trips as a zero-byte
    // VARBINARY on every supported DB (either NULL or empty SqlBinary on read).
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("BinEmpty").Column("payload", SqlColumnTypeDefinitions::VarBinary { .size = 64 });
    });

    auto const empty = SqlBinary {};
    stmt.Prepare(R"(INSERT INTO "BinEmpty" ("payload") VALUES (?))");
    (void) stmt.Execute(empty);

    auto const fetched = stmt.ExecuteDirectScalar<SqlBinary>(R"(SELECT "payload" FROM "BinEmpty")");
    // The driver may surface an empty VARBINARY as either empty SqlBinary or NULL.
    if (fetched.has_value())
        CHECK(fetched->empty());
}

TEST_CASE_METHOD(SqlTestFixture, "SqlBinary: comparison and size accessors", "[SqlBinary]")
{
    auto const a = SqlBinary { 0x10, 0x20, 0x30 };
    auto const b = SqlBinary { 0x10, 0x20, 0x30 };
    auto const c = SqlBinary { 0x10, 0x20 };
    CHECK(a == b);
    CHECK(a > c);
    CHECK(c < a);
    CHECK(a.size() == 3);
}

// ================================================================================================
// SqlDynamicBinary<N> with variable-length payload
// ================================================================================================

TEST_CASE_METHOD(SqlTestFixture, "SqlDynamicBinary: medium payload round-trip", "[SqlBinary]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("DynBin").RequiredColumn("payload", SqlColumnTypeDefinitions::VarBinary { .size = 256 });
    });

    std::array<uint8_t, 200> raw {};
    for (auto const i: std::views::iota(size_t { 0 }, raw.size()))
        raw[i] = static_cast<uint8_t>(i % 256);

    SqlDynamicBinary<256> input { raw.data(), raw.data() + raw.size() };

    stmt.Prepare(R"(INSERT INTO "DynBin" ("payload") VALUES (?))");
    (void) stmt.Execute(input);

    auto const fetched = stmt.ExecuteDirectScalar<SqlDynamicBinary<256>>(R"(SELECT "payload" FROM "DynBin")");
    REQUIRE(fetched.has_value());
    if (fetched.has_value())
    {
        REQUIRE(fetched->size() == input.size());
        REQUIRE(*fetched == input);
    }
}

// ================================================================================================
// SqlText round-trips through a TEXT column
// ================================================================================================

TEST_CASE_METHOD(SqlTestFixture, "SqlText: small text round-trip", "[SqlText]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect(
        [](auto& migration) { migration.CreateTable("Txt").RequiredColumn("body", SqlColumnTypeDefinitions::Text {}); });

    auto const inputValue = SqlText { .value = "Hello, SQLite!" };
    stmt.Prepare(R"(INSERT INTO "Txt" ("body") VALUES (?))");
    (void) stmt.Execute(inputValue);

    auto const fetched = stmt.ExecuteDirectScalar<SqlText>(R"(SELECT "body" FROM "Txt")");
    REQUIRE(fetched.has_value());
    if (fetched.has_value())
        CHECK(fetched->value == inputValue.value);
}

TEST_CASE_METHOD(SqlTestFixture, "SqlText: large text (>4 KiB) round-trip", "[SqlText]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect(
        [](auto& migration) { migration.CreateTable("Txt").RequiredColumn("body", SqlColumnTypeDefinitions::Text {}); });

    auto const longContent = MakeLargeText<char>(8 * 1024);
    auto const inputValue = SqlText { .value = std::string { longContent.begin(), longContent.end() } };

    stmt.Prepare(R"(INSERT INTO "Txt" ("body") VALUES (?))");
    (void) stmt.Execute(inputValue);

    auto const fetched = stmt.ExecuteDirectScalar<SqlText>(R"(SELECT "body" FROM "Txt")");
    REQUIRE(fetched.has_value());
    if (fetched.has_value())
    {
        CHECK(fetched->value.size() == inputValue.value.size());
        CHECK(fetched->value == inputValue.value);
    }
}

TEST_CASE("SqlText: comparison operators", "[SqlText]")
{
    SqlText const a { .value = "alpha" };
    SqlText const b { .value = "alpha" };
    SqlText const c { .value = "beta" };
    CHECK(a == b);
    CHECK(a != c);
    CHECK(a < c);
}

// ================================================================================================
// An unsigned TINYINT above 127 read through the variant cursor
// ================================================================================================

TEST_CASE_METHOD(SqlTestFixture, "SqlVariant: an unsigned TINYINT above 127", "[SqlVariant]")
{
    // SQL Server's TINYINT is unsigned 0..255. Read into a signed int8_t it would either wrap
    // 128..255 to negatives (the prefetch path) or make the driver reject the row with 22003 (the
    // per-row path) -- and a rejected column mid-row unwinds through the noexcept cursor into a
    // hard crash. So a value above 127 is the case that separates a faithful read from either.
    auto stmt = SqlStatement {};
    stmt.MigrateDirect(
        [](auto& migration) { migration.CreateTable("Tiny").Column("kind", SqlColumnTypeDefinitions::Tinyint {}); });

    stmt.Prepare(stmt.Query("Tiny").Insert().Set("kind", SqlWildcard));
    (void) stmt.Execute(255);

    stmt.Prepare(stmt.Query("Tiny").Select().Field("kind").All());
    auto cursor = stmt.ExecuteWithVariants({});

    std::size_t rowsRead = 0;
    for (auto& row: SqlVariantRowCursor(std::move(cursor)))
    {
        REQUIRE(row.size() == 1);
        // Whatever integral alternative the variant chose, the value has to survive as 255 rather
        // than come back negative.
        long long const value = std::visit(
            [](auto const& held) -> long long {
                if constexpr (std::is_integral_v<std::remove_cvref_t<decltype(held)>>)
                    return static_cast<long long>(held);
                else
                    return -1;
            },
            row[0].value);
        CHECK(value == 255);
        ++rowsRead;
    }
    CHECK(rowsRead == 1);
}

// ================================================================================================
// A LOB column followed by an out-of-range unsigned TINYINT
// ================================================================================================

TEST_CASE_METHOD(SqlTestFixture, "SqlVariant: a LOB column followed by an unsigned TINYINT", "[SqlVariant][SqlText]")
{
    // The shape of a real row that used to crash: a LOB disables the block-prefetch (the LOB is not
    // a prefetchable type), so the whole row falls to the per-row path -- and there the following
    // TINYINT of 255 hit the 22003 rejection. This pins that a LOB and an out-of-range column read
    // together in one row.
    //
    // A LOB column is needed to disable prefetch. TEXT is a large-object type on every supported
    // dialect, so the table is created with raw DDL. The trailing column is TINYINT on SQL Server --
    // the exact unsigned-0..255 regression -- but PostgreSQL has no TINYINT keyword, so there (and
    // wherever else) it is SMALLINT, which still exercises reading a column after a chunked LOB.
    auto stmt = SqlStatement {};

    auto const* const kindType = stmt.Connection().ServerType() == SqlServerType::MICROSOFT_SQL ? "TINYINT" : "SMALLINT";
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "LobThenTiny" ("note" TEXT, "kind" )" + std::string { kindType } + ")");

    // Longer than the reader's first buffer, so the chunked LOB path is the one taken.
    auto const longNote = std::string(2000, 'x');
    stmt.Prepare(R"(INSERT INTO "LobThenTiny" ("note", "kind") VALUES (?, ?))");
    (void) stmt.Execute(longNote, 255);

    stmt.Prepare(R"(SELECT "note", "kind" FROM "LobThenTiny")");
    auto cursor = stmt.ExecuteWithVariants({});

    std::size_t rowsRead = 0;
    for (auto& row: SqlVariantRowCursor(std::move(cursor)))
    {
        REQUIRE(row.size() == 2);
        CHECK(std::get<std::string>(row[0].value).size() == longNote.size());
        ++rowsRead;
    }
    CHECK(rowsRead == 1);
}

// ================================================================================================
// A NULL bound into a binary column after other parameters (#614)
//
// MS SQL Server rejects a NULL typed as char for a varbinary column, so the NULL binder asks the
// driver for the parameter's type. The driver refuses SQLDescribeParam once any parameter is bound
// (07009), which used to leave every NULL after the first parameter typed as char.
// ================================================================================================

namespace
{

void CreateNullableBinaryTable(SqlStatement& stmt)
{
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("NullBin")
            .RequiredColumn("id", SqlColumnTypeDefinitions::Integer {})
            .Column("payload", SqlColumnTypeDefinitions::VarBinary { .size = 64 });
    });
}

/// @return The number of rows whose payload is NULL.
std::size_t CountNullPayloads(SqlStatement& stmt)
{
    return stmt.ExecuteDirectScalar<std::size_t>(R"(SELECT COUNT(*) FROM "NullBin" WHERE "payload" IS NULL)").value_or(0);
}

/// Whether @c SqlStatement::BindInputParameter() accepts a temporary of type @p T.
template <typename T>
concept BindsTemporary = requires(SqlStatement& stmt) { stmt.BindInputParameter(std::int16_t { 1 }, T {}); };

/// Whether @c SqlStatement::BindInputParameter() accepts an lvalue of type @p T.
template <typename T>
concept BindsLvalue = requires(SqlStatement& stmt, T const& value) { stmt.BindInputParameter(std::int16_t { 1 }, value); };

// The driver reads a bound parameter at Execute() time, after a temporary would already be gone.
static_assert(!BindsTemporary<int>);
static_assert(!BindsTemporary<std::optional<SqlBinary>>);
static_assert(BindsLvalue<int>);
static_assert(BindsLvalue<std::optional<SqlBinary>>);

} // namespace

TEST_CASE_METHOD(SqlTestFixture,
                 "NULL into a binary column after another parameter: ExecuteWithVariants",
                 "[SqlBinary],[NullParameter]")
{
    auto stmt = SqlStatement {};
    CreateNullableBinaryTable(stmt);

    stmt.Prepare(R"(INSERT INTO "NullBin" ("id", "payload") VALUES (?, ?))");
    REQUIRE_NOTHROW((void) stmt.ExecuteWithVariants({ SqlVariant { 1 }, SqlVariant { SqlNullValue } }));

    CHECK(CountNullPayloads(stmt) == 1);
}

TEST_CASE_METHOD(SqlTestFixture, "NULL into a binary column after another parameter: Execute", "[SqlBinary],[NullParameter]")
{
    auto stmt = SqlStatement {};
    CreateNullableBinaryTable(stmt);

    stmt.Prepare(R"(INSERT INTO "NullBin" ("id", "payload") VALUES (?, ?))");
    REQUIRE_NOTHROW((void) stmt.Execute(1, SqlNullValue));
    // The same prepared statement again, which keeps the parameter types it resolved.
    REQUIRE_NOTHROW((void) stmt.Execute(2, std::optional<SqlBinary> {}));
    // A NULL in the first slot is described before anything is bound.
    stmt.Prepare(R"(INSERT INTO "NullBin" ("payload", "id") VALUES (?, ?))");
    REQUIRE_NOTHROW((void) stmt.Execute(SqlNullValue, 3));

    CHECK(CountNullPayloads(stmt) == 3);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "NULL into a binary column after another parameter: BindInputParameter",
                 "[SqlBinary],[NullParameter]")
{
    auto stmt = SqlStatement {};
    CreateNullableBinaryTable(stmt);

    // Bound by address and read at Execute() time, so both values must outlive that call.
    auto const id = 1;
    auto const payload = std::optional<SqlBinary> {};
    stmt.Prepare(R"(INSERT INTO "NullBin" ("id", "payload") VALUES (?, ?))");
    stmt.BindInputParameter(1, id);
    stmt.BindInputParameter(2, payload);
    REQUIRE_NOTHROW((void) stmt.Execute());

    CHECK(CountNullPayloads(stmt) == 1);
}

struct NullableBinaryRecord
{
    Field<SqlGuid, PrimaryKey::AutoAssign> id;
    Field<int> number;
    Field<std::optional<SqlDynamicBinary<64>>> payload;
};

TEST_CASE_METHOD(SqlTestFixture,
                 "NULL into a binary column after another parameter: DataMapper::Create",
                 "[SqlBinary],[NullParameter]")
{
    auto dm = DataMapper();
    dm.CreateTable<NullableBinaryRecord>();

    auto record = NullableBinaryRecord { .id = {}, .number = 42, .payload = {} };
    REQUIRE_NOTHROW(dm.Create(record));

    auto const read = dm.QuerySingle<NullableBinaryRecord>(record.id);
    REQUIRE(read.has_value());
    if (read.has_value())
    {
        CHECK(read->number.Value() == 42);
        CHECK(!read->payload.Value().has_value());
    }
}

// ================================================================================================
// Binary values in a WHERE clause (#618)
//
// A DataMapper query binds its WHERE values as SqlVariant, which had no way to hold a
// SqlDynamicBinary<N>, so comparing a binary column did not compile.
// ================================================================================================

struct BinaryKeyedRecord
{
    Field<SqlGuid, PrimaryKey::AutoAssign> id;
    Field<SqlDynamicBinary<32>> key;
    Field<int> value;
};

TEST_CASE_METHOD(SqlTestFixture, "Where: compare a binary column with a bound binary value", "[SqlBinary],[WhereBinary]")
{
    auto dm = DataMapper();
    dm.CreateTable<BinaryKeyedRecord>();

    // A NUL byte inside the key: exactly what a text column could not carry verbatim.
    auto first = BinaryKeyedRecord { .id = {}, .key = SqlDynamicBinary<32> { { 0x01, 0x00, 0x02 } }, .value = 1 };
    auto second = BinaryKeyedRecord { .id = {}, .key = SqlDynamicBinary<32> { { 0x03, 0x04 } }, .value = 2 };
    dm.Create(first);
    dm.Create(second);

    SECTION("SqlDynamicBinary<N>")
    {
        auto const key = SqlDynamicBinary<32> { { 0x01, 0x00, 0x02 } };
        auto const rows = dm.Query<BinaryKeyedRecord>().Where(FieldNameOf<Member(BinaryKeyedRecord::key)>, "=", key).All();
        REQUIRE(rows.size() == 1);
        CHECK(rows[0].value.Value() == 1);
    }

    SECTION("SqlBinary")
    {
        auto const key = SqlBinary { 0x03, 0x04 };
        auto const rows = dm.Query<BinaryKeyedRecord>().Where(FieldNameOf<Member(BinaryKeyedRecord::key)>, "=", key).All();
        REQUIRE(rows.size() == 1);
        CHECK(rows[0].value.Value() == 2);
    }

    SECTION("a builder without bound parameters refuses to inline a binary value")
    {
        // A plain SqlQueryBuilder writes its WHERE values into the SQL text; a binary value has no
        // literal form there, and formatting it would have produced "SqlBinary(size=2)" instead.
        auto builder = dm.Connection().Query("BinaryKeyedRecord").Select();
        CHECK_THROWS_AS(builder.Where("key", "=", SqlBinary { 0x03, 0x04 }), std::invalid_argument);
        CHECK_THROWS_AS(builder.Where("key", "=", SqlDynamicBinary<32> { { 0x03, 0x04 } }), std::invalid_argument);
    }

    SECTION("SqlVariant built from SqlDynamicBinary<N> binds as binary")
    {
        auto stmt = SqlStatement { dm.Connection() };
        stmt.Prepare(R"(SELECT COUNT(*) FROM "BinaryKeyedRecord" WHERE "key" = ?)");
        auto cursor = stmt.ExecuteWithVariants({ SqlVariant { SqlDynamicBinary<32> { { 0x03, 0x04 } } } });
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<int>(1) == 1);
    }
}

// ================================================================================================
// A bound binary column fills the whole bound buffer, not just its first 255 bytes
// ================================================================================================

namespace
{

constexpr std::size_t PresizedBinaryCapacity = 1000;
constexpr std::size_t PresizedBinaryValueSize = 600;

/// Creates a table holding one PresizedBinaryValueSize-byte value and returns that value.
std::vector<std::uint8_t> CreatePresizedBinaryTable(SqlStatement& stmt)
{
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("PresizedBin")
            .RequiredColumn("payload", SqlColumnTypeDefinitions::VarBinary { .size = PresizedBinaryCapacity });
    });
    auto value = std::vector<std::uint8_t>(PresizedBinaryValueSize);
    for (auto const i: std::views::iota(std::size_t { 0 }, value.size()))
        value[i] = static_cast<std::uint8_t>((i * 7) % 251);
    stmt.Prepare(R"(INSERT INTO "PresizedBin" ("payload") VALUES (?))");
    (void) stmt.Execute(SqlBinary { value.begin(), value.end() });
    return value;
}

/// Fetches the value into a bound @p Binary that the caller sized to PresizedBinaryCapacity bytes.
template <typename Binary>
void CheckPresizedBinaryFetch()
{
    auto stmt = SqlStatement {};
    auto const expected = CreatePresizedBinaryTable(stmt);
    stmt.Connection().SetDefaultPrefetchDepth(1);

    // Filled with a marker, so bytes the driver did not write show up in the fetched value.
    auto bound = Binary {};
    bound.resize(PresizedBinaryCapacity);
    std::ranges::fill(std::span { bound.data(), bound.size() }, std::uint8_t { 0xEE });

    auto cursor = stmt.ExecuteDirect(R"(SELECT "payload" FROM "PresizedBin")");
    cursor.BindOutputColumns(&bound);
    REQUIRE(cursor.FetchRow());
    CHECK(std::ranges::equal(std::span { bound.data(), bound.size() }, expected));
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture, "SqlBinary: a bound buffer larger than 255 bytes takes the whole value", "[SqlBinary]")
{
    CheckPresizedBinaryFetch<SqlBinary>();
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlDynamicBinary: a bound buffer larger than 255 bytes takes the whole value",
                 "[SqlBinary]")
{
    CheckPresizedBinaryFetch<SqlDynamicBinary<PresizedBinaryCapacity>>();
}
