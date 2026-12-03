// SPDX-License-Identifier: Apache-2.0

#include "../Utils.hpp"
#include "Entities.hpp"

#include <Lightweight/Lightweight.hpp>

#include <reflection-cpp/reflection.hpp>

#include <catch2/catch_session.hpp>
#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <array>
#include <concepts>
#include <optional>
#include <ranges>
#include <string_view>

using namespace std::string_view_literals;
using namespace std::string_literals;
using namespace Lightweight;

// NOLINTBEGIN(bugprone-unchecked-optional-access)

struct WithConstionStringTestRecord
{
    Field<SqlGuid, PrimaryKey::AutoAssign> id;
    Field<SqlAnsiString<25>> name;

    std::weak_ordering operator<=>(WithConstionStringTestRecord const& other) const = default;
};

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
TEST_CASE_METHOD(SqlTestFixture, "Constructor with connection string", "[DataMapper]")
{
    UNSUPPORTED_DRIVER(SqlConnection {}, SqlDriverId::Sqlite3) // an ODBC connection string
    auto dm = DataMapper(SqlConnection::DefaultConnectionString());
    dm.CreateTable<WithConstionStringTestRecord>();
}
#endif

// Every shape a caller passes keeps compiling, and the constructor stays explicit.
static_assert(std::constructible_from<DataMapper, SqliteConnectInfo>);
static_assert(std::constructible_from<DataMapper, std::nullopt_t>);
static_assert(std::constructible_from<DataMapper, SqlConnection&&>);
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
static_assert(std::constructible_from<DataMapper, SqlConnectionString>);
static_assert(std::constructible_from<DataMapper, SqlConnectionString const&>);
static_assert(std::constructible_from<DataMapper, std::optional<SqlConnectionString>>);
static_assert(std::constructible_from<DataMapper, SqlConnectionDataSource>);
static_assert(!std::convertible_to<SqlConnectionString, DataMapper>);
#endif

TEST_CASE_METHOD(SqlTestFixture, "Constructor with connect info", "[DataMapper]")
{
    auto dm = DataMapper { SqlConnection::DefaultConnectInfo() };
    CHECK(dm.Connection().DriverId() == SqlConnection {}.DriverId());
    dm.CreateTable<WithConstionStringTestRecord>();
    auto record = WithConstionStringTestRecord { .id = SqlGuid::Create(), .name = "x" };
    dm.CreateExplicit(record);
    CHECK(dm.QuerySingle<WithConstionStringTestRecord>(record.id.Value()).value().name.Value() == "x");
}

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
// The routing predicate, without connecting: the DSN case is the ODBC behaviour fix of Decision 3.
TEST_CASE("Relation routing: a mapper follows the default connect info only when it equals it",
          "[DataMapper][SqlConnectInfo]")
{
    auto const dsn = [](std::string name) {
        return SqlConnectionDataSource { .datasource = std::move(name), .username = {}, .password = {} };
    };
    auto const restoreDefault = ScopedDefaultConnectInfo {};
    SqlConnection::SetDefaultConnectInfo(dsn("DsnA"));
    CHECK(detail::FollowsDefaultConnectInfo(dsn("DsnA")));
    CHECK_FALSE(detail::FollowsDefaultConnectInfo(dsn("DsnB")));                        // was followed before
    CHECK_FALSE(detail::FollowsDefaultConnectInfo(SqlConnectionString { "DSN=DsnA" })); // another alternative
    SqlConnection::SetDefaultConnectInfo(SqlConnectionString { "DRIVER=X;Database=a.db" });
    CHECK(detail::FollowsDefaultConnectInfo(SqlConnectionString { "DRIVER=X;Database=a.db" }));
    CHECK_FALSE(detail::FollowsDefaultConnectInfo(SqlConnectionString { "DRIVER=X;Database=b.db" }));
    // An ODBC connection string never counts as a private in-memory database, whatever it names (as before the
    // native driver).
    CHECK_FALSE(IsPrivateInMemoryDatabase(SqlConnectionString { "DRIVER=SQLite3;Database=:memory:" }));
}
#endif

// The routing predicate on native connect infos (the native half of the case above, so a build without ODBC has it).
TEST_CASE("Relation routing: a mapper follows a native default connect info only when it equals it",
          "[DataMapper][SqlConnectInfo]")
{
    auto const restoreDefault = ScopedDefaultConnectInfo {};
    SqlConnection::SetDefaultConnectInfo(SqliteConnectInfo { .database = ":memory:" });
    CHECK_FALSE(detail::FollowsDefaultConnectInfo(SqliteConnectInfo { .database = ":memory:" })); // private in-memory
    SqlConnection::SetDefaultConnectInfo(SqliteConnectInfo { .database = "app.db" });
    CHECK(detail::FollowsDefaultConnectInfo(SqliteConnectInfo { .database = "app.db" }));
    CHECK_FALSE(detail::FollowsDefaultConnectInfo(SqliteConnectInfo { .database = "other.db" }));
}

TEST_CASE("IsPrivateInMemoryDatabase", "[SqlConnectInfo]")
{
    constexpr auto UriFlags = SqliteOpenFlags::ReadWrite | SqliteOpenFlags::Create | SqliteOpenFlags::Uri;
    CHECK(IsPrivateInMemoryDatabase(SqliteConnectInfo { .database = ":memory:" }));
    CHECK(IsPrivateInMemoryDatabase(SqliteConnectInfo { .database = "" }));
    CHECK(IsPrivateInMemoryDatabase(SqliteConnectInfo { .database = "file:x?mode=memory", .flags = UriFlags }));
    CHECK(IsPrivateInMemoryDatabase(SqliteConnectInfo { .database = "file::memory:", .flags = UriFlags }));
    CHECK_FALSE(IsPrivateInMemoryDatabase(SqliteConnectInfo { .database = "file::memory:" })); // a file of that name
    CHECK_FALSE(
        IsPrivateInMemoryDatabase(SqliteConnectInfo { .database = "file::memory:?cache=shared", .flags = UriFlags }));
    CHECK_FALSE(IsPrivateInMemoryDatabase(SqliteConnectInfo { .database = "app.db" }));
    // SQLite's rules for the parameters: the last occurrence wins, a #fragment ends the query.
    auto const uri = [&](std::string database) {
        return SqliteConnectInfo { .database = std::move(database), .flags = UriFlags };
    };
    CHECK_FALSE(IsPrivateInMemoryDatabase(uri("file:x?mode=memory&cache=shared")));
    CHECK_FALSE(IsPrivateInMemoryDatabase(uri("file:x?vfs=win32&cache=shared&mode=memory")));
    CHECK_FALSE(IsPrivateInMemoryDatabase(uri("file:x?mode=memory&mode=rw")));
    CHECK(IsPrivateInMemoryDatabase(uri("file:x?mode=rw&mode=memory")));
    CHECK(IsPrivateInMemoryDatabase(uri("file:x?mode=memory&cache=shared&cache=private")));
    CHECK(IsPrivateInMemoryDatabase(uri("file:x?mode=memory#cache=shared")));
    CHECK_FALSE(IsPrivateInMemoryDatabase(uri("file:x#?mode=memory")));
    // An empty path is a private temporary database whatever its cache says: SQLite ignores shared cache for it.
    CHECK(IsPrivateInMemoryDatabase(uri("file:?cache=shared")));
    // An ODBC connection string: see "Relation routing: a mapper follows the default connect info only when it
    // equals it".
}

TEST_CASE("Field: int", "[DataMapper],[Field]")
{
    Field<int> field { 0 };

    field = 42;
    CHECK(field == 42);
    CHECK(field.Value() == 42);
    CHECK(field.IsModified());
}

template <typename T>
struct TableWithLargeStrings
{
    using value_type = T;

    Field<SqlGuid, PrimaryKey::AutoAssign> id;
    Field<SqlDynamicString<5000, T>> longString;

    static constexpr std::string_view TableName = "TableWithLargeStrings"sv;

    std::weak_ordering operator<=>(TableWithLargeStrings<T> const& other) const = default;
};

template <typename T>
std::ostream& operator<<(std::ostream& os, TableWithLargeStrings<T> const& record)
{
    return os << DataMapper::Inspect(record);
}

// clang-format off
using TypesToTest = std::tuple<
    TableWithLargeStrings<char>,
    TableWithLargeStrings<char8_t>,
    TableWithLargeStrings<char16_t>,
    TableWithLargeStrings<char32_t>,
    TableWithLargeStrings<wchar_t>
>;
// clang-format on

TEMPLATE_LIST_TEST_CASE("SqlDataBinder specializations", "[DataMapper],[Field],[SqlDynamicString]", TypesToTest)
{
    using TestRecord = TestType;

    INFO(Reflection::TypeNameOf<TestRecord>);

    SqlLogger::SetLogger(TestSuiteSqlLogger::GetLogger());

    {
        auto stmt = SqlStatement {};
        SqlTestFixture::DropAllTablesInDatabase(stmt);
    }

    auto dm = DataMapper();
    dm.CreateTable<TestRecord>();

    auto const expectedRecord = TestRecord {
        .id = SqlGuid::Create(),
        .longString = MakeLargeText<typename TestRecord::value_type>(5000),
    };
    dm.CreateExplicit(expectedRecord);

    // Check single record retrieval
    auto const actualResult = dm.Query<TestRecord>().First();
    REQUIRE(actualResult.has_value());
    CHECK(actualResult.value() == expectedRecord);

    // Check multi-record retrieval (if one works, they all do)
    auto const records = dm.Query<TestRecord>().All();
    REQUIRE(records.size() == 1);
    CHECK(records[0] == expectedRecord);
}

TEST_CASE("Field: SqlAnsiString", "[DataMapper],[Field]")
{
    Field<SqlAnsiString<25>> field { "" };

    field = "Hello";
    CHECK(field == "Hello");
    CHECK(field.Value() == "Hello");
    CHECK(field.IsModified());

    field.SetModified(false);
    field = "World"sv;
    CHECK(field == "World"sv);
    CHECK(field.Value() == "World"sv);
    CHECK(field.IsModified());

    field.SetModified(false);
    field = "Hello, World"s;
    CHECK(field == "Hello, World"s);
    CHECK(field.Value() == "Hello, World"s);
    CHECK(field.IsModified());
}

struct PKTest0
{
    Field<int, PrimaryKey::AutoAssign> pk {};
    Field<char> field;
};

static_assert(IsPrimaryKey<Reflection::MemberTypeOf<0, PKTest0>>);
static_assert(!IsPrimaryKey<Reflection::MemberTypeOf<1, PKTest0>>);
static_assert(RecordPrimaryKeyIndex<PKTest0> == 0);
static_assert(std::same_as<RecordPrimaryKeyType<PKTest0>, int>);

struct PKTest1
{
    Field<int> field;
    Field<SqlTrimmedFixedString<10>, PrimaryKey::AutoAssign> pk {};
};

static_assert(!IsPrimaryKey<Reflection::MemberTypeOf<0, PKTest1>>);
static_assert(IsPrimaryKey<Reflection::MemberTypeOf<1, PKTest1>>);
static_assert(RecordPrimaryKeyIndex<PKTest1> == 1);
static_assert(std::same_as<RecordPrimaryKeyType<PKTest1>, SqlTrimmedFixedString<10>>);

struct PKTestMulti
{
    Field<int> fieldA;
    Field<char> fieldB;
    Field<SqlTrimmedFixedString<10>, PrimaryKey::AutoAssign> pk1 {};
    Field<double, PrimaryKey::AutoAssign> pk2 {};
};

static_assert(RecordPrimaryKeyIndex<PKTestMulti> == 2,
              "Primary key index should be the first primary key field in the record");
static_assert(std::same_as<RecordPrimaryKeyType<PKTestMulti>, SqlTrimmedFixedString<10>>);

struct NoPKRecord
{
    Field<int> fieldA;
    Field<char> fieldB;
};

static_assert(HasPrimaryKey<PKTest0>);
static_assert(HasPrimaryKey<PKTest1>);
static_assert(HasPrimaryKey<PKTestMulti>);
static_assert(HasPrimaryKey<Person>);
static_assert(!HasPrimaryKey<NoPKRecord>);

TEST_CASE_METHOD(SqlTestFixture, "Primary key access", "[DataMapper]")
{
    auto pk0 = PKTest0 { .field = '\0' };
    RecordPrimaryKeyOf(pk0) = 42;
    CHECK(pk0.pk.Value() == 42);

    auto pk1 = PKTest1 { .field = 0 };
    RecordPrimaryKeyOf(pk1) = "Hello";
    CHECK(pk1.pk.Value() == "Hello");

    auto pkMulti = PKTestMulti { .fieldA = 0, .fieldB = '\0' };
    RecordPrimaryKeyOf(pkMulti) = "World";
    CHECK(pkMulti.pk1.Value() == "World");
}

TEST_CASE("GetPrimaryKeyField", "[DataMapper][Record]")
{
    SECTION("int PK at field index 0")
    {
        auto const record = PKTest0 { .pk = 42, .field = '\0' };
        CHECK(GetPrimaryKeyField(record) == 42);
    }

    SECTION("string PK at field index 1")
    {
        auto const record = PKTest1 { .field = 0, .pk = "Hello" };
        CHECK(GetPrimaryKeyField(record) == SqlTrimmedFixedString<10> { "Hello" });
    }

    SECTION("first PK returned when multiple PKs present")
    {
        auto const record = PKTestMulti { .fieldA = 0, .fieldB = '\0', .pk1 = "World", .pk2 = 3.14 };
        CHECK(GetPrimaryKeyField(record) == SqlTrimmedFixedString<10> { "World" });
    }

    SECTION("SqlGuid PK")
    {
        auto const guid = SqlGuid::Create();
        auto const record = Person { .id = guid, .name = "" };
        CHECK(GetPrimaryKeyField(record) == guid);
    }
}

TEST_CASE_METHOD(SqlTestFixture, "MapFromRecordFields", "[DataMapper]")
{
    auto const person = Person {
        .id = SqlGuid::Create(),
        .name = "John Doe",
        .is_active = true,
        .age = 42,
    };

    auto variantFields = SqlVariantRow {};
    variantFields.resize(RecordStorageFieldCount<Person>);

    MapFromRecordFields(person, variantFields);

    Reflection::EnumerateMembers(person,
                                 [&]<size_t I>(auto const& field) { CHECK(variantFields[I] == SqlVariant(field.Value())); });
}

struct PersonDifferenceView
{
    Field<SqlGuid, PrimaryKey::AutoAssign> id {};
    Field<SqlAnsiString<25>> name;
    Field<bool> is_active { true };
    Field<int> age;
};

TEST_CASE_METHOD(SqlTestFixture, "Test DifferenceView", "[DataMapper]")
{
    auto dm = DataMapper();

    dm.CreateTable<PersonDifferenceView>();
    auto first = PersonDifferenceView { .name = "Jahn Doe", .age = 10 };
    dm.Create(first);
    auto second = PersonDifferenceView { .name = "John Doe", .age = 19 };
    dm.Create(second);

    auto persons = dm.Query<PersonDifferenceView>().All();
    auto difference = CollectDifferences(persons[0], persons[1]);

    auto differenceCount = 0;
    difference.Iterate([&](auto& lhs, auto& rhs) {
        CHECK(lhs.Value() != rhs.Value());
        ++differenceCount;
    });
    // 3 because of the auto-assigned GUID on top of name and age
    CHECK(differenceCount == 3);
}

struct TestDynamicData
{
    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    Field<SqlDynamicAnsiString<16000>> stringAnsi;
    Field<SqlDynamicUtf16String<16000>> stringUtf16;
    Field<SqlDynamicUtf32String<16000>> stringUtf32;
    Field<SqlDynamicWideString<16000>> stringWide;
};

TEST_CASE_METHOD(SqlTestFixture, "TestDynamicData", "[DataMapper]")
{
    auto dm = DataMapper();
    dm.CreateTable<TestDynamicData>();
    auto data = TestDynamicData { .stringAnsi = "", .stringUtf16 = u"", .stringUtf32 = U"", .stringWide = L"" };
    dm.Create(data);

    auto const checkSize = [&](size_t size) {
        INFO(size);

        data.stringAnsi = std::string(size, 'a');
        data.stringUtf16 = std::basic_string<char16_t>(size, u'a');
        data.stringUtf32 = std::basic_string<char32_t>(size, U'a');
        data.stringWide = std::basic_string<wchar_t>(size, L'a');
        dm.Update(data);

        auto const result =
            dm.Query<TestDynamicData>().Where(FieldNameOf<Member(TestDynamicData::id)>, data.id.Value()).First();
        REQUIRE(result.has_value());
        REQUIRE(result.value().stringAnsi.Value() == std::string(size, 'a'));
        REQUIRE(result.value().stringUtf16.Value() == std::basic_string<char16_t>(size, u'a'));
        REQUIRE(result.value().stringUtf32.Value() == std::basic_string<char32_t>(size, U'a'));
        REQUIRE(result.value().stringWide.Value() == std::basic_string<wchar_t>(size, L'a'));
    };

    checkSize(5);
    checkSize(1000);
    checkSize(2000);
    checkSize(4000);
    checkSize(16000);
}

TEST_CASE_METHOD(SqlTestFixture, "TestQuerySingleDynamicData", "[DataMapper]")
{
    auto dm = DataMapper();
    dm.CreateTable<TestDynamicData>();
    auto data = TestDynamicData {
        .stringAnsi = std::string(10, 'a'),
        .stringUtf16 = u"",
        .stringUtf32 = std::basic_string<char32_t>(10, U'a'),
        .stringWide = std::basic_string<wchar_t>(10, L'a'),
    };
    dm.Create(data);

    auto const checkSize = [&](size_t size) {
        INFO(size);
        data.stringWide = std::basic_string<wchar_t>(size, L'a');
        dm.Update(data);
        auto const result = dm.Query<TestDynamicData>()
                                .Where(FieldNameOf<Member(TestDynamicData::id)>, "=", data.id.Value())
                                .First<Member(TestDynamicData::stringWide)>();
        REQUIRE(result.has_value());
        REQUIRE(result.value() == std::basic_string<wchar_t>(size, L'a'));
    };

    checkSize(5);
    checkSize(1000);
    checkSize(2000);
    checkSize(4000);
    checkSize(16000);
}

TEST_CASE_METHOD(SqlTestFixture, "TestQuerySparseDynamicData", "[DataMapper]")
{
    auto dm = DataMapper();
    dm.CreateTable<TestDynamicData>();
    auto data = TestDynamicData {
        .stringAnsi = std::string(10, 'a'),
        .stringUtf16 = u"",
        .stringUtf32 = std::basic_string<char32_t>(10, U'a'),
        .stringWide = std::basic_string<wchar_t>(10, L'a'),
    };
    dm.Create(data);

    auto const checkSize = [&](size_t size) {
        INFO(size);
        data.stringUtf16 = std::basic_string<char16_t>(size, u'a');
        data.stringUtf32 = std::basic_string<char32_t>(size, U'a');
        dm.Update(data);
        auto const result = dm.Query<TestDynamicData>()
                                .Where(FieldNameOf<Member(TestDynamicData::id)>, "=", data.id.Value())
                                .First<Member(TestDynamicData::stringUtf16), Member(TestDynamicData::stringUtf32)>();
        REQUIRE(result.has_value());
        REQUIRE(result.value().stringUtf16 == std::basic_string<char16_t>(size, u'a'));
        REQUIRE(result.value().stringUtf32 == std::basic_string<char32_t>(size, U'a'));
    };

    checkSize(5);
    checkSize(1000);
    checkSize(2000);
    checkSize(4000);
    checkSize(16000);
}

// CanSafelyBindOutputColumn takes the column's *value* type, which is all AllImpl() has to hand. These
// checks pin that contract: taking a `Field<...>` wrapper instead made the trait's answer vacuously
// "safe to bind" for every type, which is only observable at runtime on MS SQL Server. Asserting it
// directly catches the regression on any backend, and at compile time.
// The answer follows the connection's ReadsBoundColumnsAgain() (false: MS SQL Server's driver).
static_assert(!detail::CanSafelyBindOutputColumn<std::string>(false));
static_assert(!detail::CanSafelyBindOutputColumn<SqlDynamicAnsiString<16000>>(false));
static_assert(!detail::CanSafelyBindOutputColumn<SqlDynamicUtf16String<16000>>(false));
static_assert(!detail::CanSafelyBindOutputColumn<SqlBinary>(false));
// Every growable string type, and an optional of one, counts.
static_assert(!detail::CanSafelyBindOutputColumn<SqlText>(false));
static_assert(!detail::CanSafelyBindOutputColumn<std::u8string>(false));
static_assert(!detail::CanSafelyBindOutputColumn<std::wstring>(false));
static_assert(!detail::CanSafelyBindOutputColumn<std::optional<std::string>>(false));
static_assert(!detail::CanSafelyBindOutputColumn<std::optional<std::u8string>>(false));
static_assert(!detail::CanSafelyBindOutputColumn<std::optional<SqlText>>(false));

// Fixed-width types stay bindable, and a driver that reads bound columns again binds regardless.
static_assert(detail::CanSafelyBindOutputColumn<int>(false));
static_assert(detail::CanSafelyBindOutputColumn<std::optional<int>>(false));
static_assert(detail::CanSafelyBindOutputColumn<SqlAnsiString<32>>(false));
static_assert(detail::CanSafelyBindOutputColumn<std::string>(true));
static_assert(detail::CanSafelyBindOutputColumn<std::optional<SqlText>>(true));

// The record-wide sibling agrees: one growable member is enough to unbind the whole record.
static_assert(!detail::CanSafelyBindOutputColumns<TestDynamicData>(false));
static_assert(detail::CanSafelyBindOutputColumns<TestDynamicData>(true));

TEST_CASE_METHOD(SqlTestFixture, "TestQueryAllSingleDynamicField", "[DataMapper]")
{
    // Regression test: the single-field All<Field>() projection over a *growable* column.
    //
    // AllImpl() asks CanSafelyBindOutputColumn whether it may bind the output column up front, passing
    // `value_type` - the field's ValueType. That trait used to take a `Field<...>` wrapper and gate its
    // whole body on `if constexpr (IsField<FieldType>)`, which a ValueType never satisfies, so it
    // answered "safe to bind" for every type including the growable ones it exists to exclude. On MS SQL
    // Server the bound buffer then has to grow mid-fetch, which that driver does not support, and the
    // SQL_SUCCEEDED assertion in BasicStringBinder.hpp's PostProcessOutputColumn fires.
    //
    // The existing All<> coverage projects fixed-width integer fields, which are safe to bind on every
    // backend - so nothing exercised the decision until this test.
    auto dm = DataMapper();
    dm.CreateTable<TestDynamicData>();

    auto const sizes = std::array<size_t, 3> { 5, 4000, 16000 };
    for (auto const size: sizes)
    {
        auto row = TestDynamicData {
            .stringAnsi = std::string(size, 'a'),
            .stringUtf16 = u"",
            .stringUtf32 = U"",
            .stringWide = L"",
        };
        dm.Create(row);
    }

    auto const values = dm.Query<TestDynamicData>()
                            .OrderBy(FieldNameOf<Member(TestDynamicData::id)>, SqlResultOrdering::ASCENDING)
                            .All<Member(TestDynamicData::stringAnsi)>();

    REQUIRE(values.size() == sizes.size());
    // `std::views::enumerate` is unavailable on the libc++ versions the macOS and C++26-reflection CI
    // jobs build against, so index into both sequences via `iota` instead.
    for (auto const index: std::views::iota(size_t { 0 }, sizes.size()))
        CHECK(values.at(index) == std::string(sizes.at(index), 'a'));
}

struct TestOptionalDynamicData
{
    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    Field<std::optional<SqlDynamicAnsiString<16000>>> stringAnsi {};
    Field<std::optional<SqlDynamicUtf16String<16000>>> stringUtf16 {};
    Field<std::optional<SqlDynamicUtf32String<16000>>> stringUtf32 {};
    Field<std::optional<SqlDynamicWideString<16000>>> stringWide {};
};

TEST_CASE_METHOD(SqlTestFixture, "TestOptionalDynamicData", "[DataMapper]")
{
    auto dm = DataMapper();
    dm.CreateTable<TestOptionalDynamicData>();
    TestOptionalDynamicData data {};
    dm.Create(data);

    auto const checkSize = [&](size_t size) {
        INFO(size);

        if (size / 5 == 0)
            data.stringAnsi = std::string(size, 'a');
        else
            data.stringAnsi = std::nullopt;

        data.stringUtf16 = std::basic_string<char16_t>(size, u'a');
        data.stringUtf32 = std::basic_string<char32_t>(size, U'a');

        if (size / 2 == 0)
            data.stringWide = std::basic_string<wchar_t>(size, L'a');
        else
            data.stringWide = std::nullopt;

        dm.Update(data);

        auto const result = dm.QuerySingle<TestOptionalDynamicData>(data.id);
        REQUIRE(result.has_value());
        if (size / 5 == 0)
            REQUIRE(result.value().stringAnsi.Value().value_or("") == std::string(size, 'a'));
        else
            REQUIRE(!result.value().stringAnsi.Value().has_value());
        REQUIRE(result.value().stringUtf16.Value().value_or(u"") == std::basic_string<char16_t>(size, u'a'));
        REQUIRE(result.value().stringUtf32.Value().value_or(U"") == std::basic_string<char32_t>(size, U'a'));
        if (size / 2 == 0)
            REQUIRE(result.value().stringWide.Value().value_or(L"") == std::basic_string<wchar_t>(size, L'a'));
        else
            REQUIRE(!result.value().stringWide.Value().has_value());
    };

    checkSize(5);
    checkSize(5 * 2);
    checkSize((5 * 2) + 1);
    checkSize(97);
    checkSize(1000);
    checkSize(2000);
    checkSize(2001);
    checkSize(4000);
    checkSize(16000);
}

struct MessagesStruct
{
    Field<SqlGuid, PrimaryKey::AutoAssign, SqlRealName { "primary_key" }> id;
    Field<SqlDateTime, SqlRealName { "time_stamp" }> timeStamp;
    Field<SqlDynamicWideString<4000>, SqlRealName { "Message" }> message;
};

TEST_CASE_METHOD(SqlTestFixture, "TestMessageStruct", "[DataMapper]")
{
    auto dm = DataMapper();
    dm.CreateTable<MessagesStruct>();

    MessagesStruct message {
        .id = SqlGuid::Create(),
        .timeStamp = SqlDateTime::Now(),
        .message = L"Hello, World!",
    };

    dm.Create(message);
    REQUIRE(message.id.Value());
}

struct MessageStructTo
{
    Field<SqlGuid, PrimaryKey::AutoAssign, SqlRealName { "primary_key" }> id;
    BelongsTo<Member(MessagesStruct::id), SqlRealName { "log_key" }, SqlNullable::Null> log_message {};
};

TEST_CASE_METHOD(SqlTestFixture, "TestMessageStructTo", "[DataMapper]")
{
    auto dm = DataMapper();

    dm.CreateTable<MessagesStruct>();

    SqlStatement(dm.Connection()).MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        using namespace SqlColumnTypeDefinitions;
        migration.CreateTable("MessageStructTo")
            .PrimaryKey("primary_key", Guid {})
            .ForeignKey("log_key",
                        Guid {},
                        SqlForeignKeyReferenceDefinition { .tableName = "MessagesStruct", .columnName = "primary_key" });
    });

    // Create a message to test the BelongsTo relation
    auto const message = MessagesStruct {
        .id = SqlGuid::TryParse("B16BEF38-5839-11F0-D290-74563C35FB03").value(),
        .timeStamp = SqlDateTime::Now(),
        .message = L"Hello, World!",
    };
    dm.CreateExplicit(message);

    SECTION("Test BelongsTo with non-NULL relation")
    {
        auto const to = MessageStructTo { .id = SqlGuid::Create(), .log_message = message.id.Value() };
        dm.CreateExplicit(to);
        auto const queriedTo = dm.QuerySingle<MessageStructTo>(to.id).value();
        REQUIRE(queriedTo.id.Value() == to.id.Value());
        REQUIRE(queriedTo.log_message.Value().value() == message.id.Value());
    }

    SECTION("Test BelongsTo with NULL relation")
    {
        MessageStructTo to { .id = SqlGuid::Create(), .log_message = std::nullopt };
        dm.Create(to);
        auto const queriedTo = dm.QuerySingle<MessageStructTo>(to.id).value();
        REQUIRE(queriedTo.id.Value() == to.id.Value());
        REQUIRE(!queriedTo.log_message.Value().has_value());
    }
}

TEST_CASE_METHOD(SqlTestFixture, "CRUD", "[DataMapper]")
{
    auto dm = DataMapper();
    dm.CreateTable<Person>();

    // Create
    auto person = Person { .name = "John Doe", .is_active = true };

    REQUIRE(!person.id.Value());
    dm.Create(person);
    REQUIRE(person.id.Value());

    // Read (by primary key)
    auto po = dm.QuerySingle<Person>(person.id);
    REQUIRE(po.has_value());
    auto p = po.value();
    CHECK(p.id == person.id);
    CHECK(p.name == person.name);
    CHECK(p.is_active == person.is_active);
    CHECK(p.age.Value().has_value() == false);

    // Update
    person.age = 42;
    person.is_active = false;
    dm.Update(person);

    po = dm.QuerySingle<Person>(person.id);
    REQUIRE(po.has_value());
    p = po.value();
    CHECK(p.id == person.id);
    CHECK(p.name == person.name);
    CHECK(p.is_active == person.is_active);
    CHECK(p.age.Value().value_or(0) == 42);

    // Delete
    auto const numRowsAffected = dm.Delete(person);
    CHECK(numRowsAffected == 1);

    CHECK(!dm.Query<Person>().Where(FieldNameOf<Member(Person::id)>, person.id.Value()).First().has_value());
}

TEST_CASE_METHOD(SqlTestFixture, "SqlGuid", "[DataMapper]")
{
    auto dm = DataMapper();
    auto guid = SqlGuid::Create();

    auto expectedPersons = std::array {
        Person { .id = guid, .name = "John Doe", .is_active = true, .age = 42 },
        Person { .id = SqlGuid::Create(), .name = "Jimmy John", .is_active = false, .age = 24 },
        Person { .id = SqlGuid::Create(), .name = "Jane Doe", .is_active = true, .age = 36 },
        Person { .name = "" },
    };

    dm.CreateTable<Person>();
    for (auto& person: expectedPersons)
        dm.Create(person);

    CHECK(expectedPersons[0].id.Value() == guid);
    for (auto& person: expectedPersons)
    {
        REQUIRE(person.id.Value());
    }
}

TEST_CASE_METHOD(SqlTestFixture, "Delete", "[DataMapper]")
{
    auto dm = DataMapper();

    dm.CreateTable<Person>();
    for (auto const i: std::views::iota(0, 10))
    {
        dm.CreateExplicit(Person {
            .id = SqlGuid::Create(),
            .name = std::format("Person {}", i),
            .is_active = (i % 2) == 0,
            .age = i,
        });
    }
    CHECK(dm.Query<Person>().Count() == 10);
    dm.Query<Person>().Where(FieldNameOf<Member(Person::age)>, "<", 6).Delete();
    CHECK(dm.Query<Person>().Count() == 4);
    dm.Query<Person>().Delete();
    REQUIRE(dm.Query<Person>().Count() == 0);
    dm.Query<Person>().Delete();
}

TEST_CASE_METHOD(SqlTestFixture, "ExecuteDirect", "[DataMapper]")
{
    auto dm = DataMapper();
    auto stmt = SqlStatement(dm.Connection());

    auto const date =
        stmt.ExecuteDirectScalar<SqlDate>(std::format("SELECT {};", stmt.Connection().QueryFormatter().DateFunction()));
    auto const dateFromDataMapper =
        dm.Execute<SqlDate>(std::format("SELECT {};", stmt.Connection().QueryFormatter().DateFunction()));

    REQUIRE(date.has_value());
    REQUIRE(dateFromDataMapper.has_value());
    CHECK(date.value().value() == dateFromDataMapper.value().value());
}

/// The row of the "Query builder" test's query: the two columns it selects.
struct QueryBuilderResult
{
    Field<int> a;
    Field<int> b;
};

TEST_CASE_METHOD(SqlTestFixture, "Query builder", "[DataMapper]")
{
    auto dm = DataMapper();

    auto const query = dm.Query().FromTable("That").Select().Distinct().Fields("a", "b").All();

    auto stmt = SqlStatement(dm.Connection());

    if (stmt.Connection().ServerType() == SqlServerType::SQLITE)
    {
        (void) stmt.ExecuteDirect(R"SQL(
        CREATE TABLE "That" (
            "a" INT,
            "b" INT,
            "c" INT
        ))SQL");

        (void) stmt.ExecuteDirect(R"SQL(INSERT INTO "That" ("a", "b", "c") VALUES (1, 2, 3))SQL");

        auto const result = dm.Query<QueryBuilderResult>(query);
        REQUIRE(result.size() == 1);
        CHECK(result[0].a.Value() == 1);
        CHECK(result[0].b.Value() == 2);
    }
}

TEST_CASE_METHOD(SqlTestFixture, "Move constructor", "[DataMapper]")
{
    std::optional<DataMapper> dm2;

    {
        auto dm = DataMapper();

        std::string connectionInDataMapper = std::format("{}", (void*) &dm.Connection());
        std::string connectionInStatement = std::format("{}", (void*) &dm.Statement().Connection());
        REQUIRE(connectionInDataMapper == connectionInStatement);

        dm2.emplace(std::move(dm));
        // dm (moved-from) is destroyed here at end of scope
    }

    // Verify dm2 is still valid after the moved-from object has been destroyed
    std::string connectionInDataMapper2 = std::format("{}", (void*) &dm2->Connection());
    std::string connectionInStatement2 = std::format("{}", (void*) &dm2->Statement().Connection());
    REQUIRE(connectionInDataMapper2 == connectionInStatement2);
}

TEST_CASE_METHOD(SqlTestFixture, "Move assignment", "[DataMapper]")
{
    auto dm1 = DataMapper();
    auto dm2 = DataMapper();

    // Capture the original connections of dm1 and dm2
    void* dm1ConnectionPtrBefore = (void*) &dm1.Connection();
    void* dm2ConnectionPtrBefore = (void*) &dm2.Connection();

    // Perform move assignment: dm2 takes over dm1's resources
    dm2 = std::move(dm1);

    // After move assignment, dm2 should now use dm1's former connection
    void* dm2ConnectionPtrAfter = (void*) &dm2.Connection();
    void* dm2StatementConnectionPtrAfter = (void*) &dm2.Statement().Connection();

    // dm1 and dm2 are distinct objects
    REQUIRE(dm1ConnectionPtrBefore != dm2ConnectionPtrBefore);

    // After move assignment, dm2's connection member address stays the same (only contents moved)
    REQUIRE(dm2ConnectionPtrAfter == dm2ConnectionPtrBefore);

    // The DataMapper's connection and its Statement's connection must match
    REQUIRE(dm2ConnectionPtrAfter == dm2StatementConnectionPtrAfter);
}

TEST_CASE_METHOD(SqlTestFixture, "Moving a DataMapper releases the moved-from statement's handle", "[DataMapper]")
{
    // The handle the moved-from mapper's statement holds lives on the connection that moves away with it.
    // With the prepared-statement cache on, releasing that handle is observable: it is pooled, and so
    // turns up in the cache of the connection it moved into, rather than leaking.
    auto const preparedSource = [] {
        auto source = DataMapper {};
        source.Connection().SetPreparedStatementCacheCapacity(8);
        source.Statement().Prepare("SELECT 42");
        return source;
    };

    SECTION("Move construction")
    {
        auto source = preparedSource();
        auto target = DataMapper { std::move(source) };
        CHECK(target.Connection().PreparedStatementCache().Size() == 1);
    }

    SECTION("Move assignment")
    {
        auto source = preparedSource();
        auto target = DataMapper {};
        target = std::move(source);
        CHECK(target.Connection().PreparedStatementCache().Size() == 1);
    }
}

// NOLINTEND(bugprone-unchecked-optional-access)

/// A record of growable text members only: the DataMapper decides by these alone whether it binds.
/// At namespace scope, not in an anonymous namespace: MSVC cannot reflect a type with internal linkage.
struct LongTextRecord
{
    static constexpr std::string_view TableName = "LongTextRecord";

    Field<int, PrimaryKey::AutoAssign> Id;
    Field<SqlText> Text;
    Field<std::optional<std::string>> MaybeText;
    Field<std::u8string> Utf8;
    Field<std::optional<std::u8string>> MaybeUtf8;
};

namespace
{

/// Row @p id's values: 1000 and 70000 characters, a short one, and NULLs.
struct LongTextRow
{
    int id;
    std::size_t length;
    bool maybeIsNull;
};

constexpr auto LongTextRows = std::array {
    LongTextRow { .id = 1, .length = 1000, .maybeIsNull = false },
    LongTextRow { .id = 2, .length = 70000, .maybeIsNull = true },
    LongTextRow { .id = 3, .length = 12, .maybeIsNull = false },
    LongTextRow { .id = 4, .length = 70000, .maybeIsNull = false },
};

std::string LongNarrow(LongTextRow const& row, char fill)
{
    auto text = std::string(row.length, fill);
    return text;
}

std::u8string LongUtf8(LongTextRow const& row)
{
    auto text = std::u8string(u8"Grüße-");
    text.resize(row.length, u8'u');
    return text;
}

void CheckLongTextRecord(LongTextRecord const& record)
{
    auto const& row = LongTextRows.at(static_cast<std::size_t>(record.Id.Value() - 1));
    INFO("record " << row.id << ", length " << row.length);
    CHECK(record.Text.Value().value == LongNarrow(row, 't'));
    CHECK(record.MaybeText.Value() == (row.maybeIsNull ? std::nullopt : std::optional { LongNarrow(row, 'm') }));
    CHECK((record.Utf8.Value() == LongUtf8(row))); // no printer for u8string
    CHECK((record.MaybeUtf8.Value() == (row.maybeIsNull ? std::nullopt : std::optional { LongUtf8(row) })));
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture, "DataMapper reads long text into growable and optional members", "[DataMapper]")
{
    auto dm = DataMapper {};
    {
        // MAX / TEXT columns, so every length fits.
        auto stmt = SqlStatement { dm.Connection() };
        stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
            migration.CreateTable("LongTextRecord")
                .PrimaryKey("Id", SqlColumnTypeDefinitions::Integer {})
                .RequiredColumn("Text", SqlColumnTypeDefinitions::Text {})
                .Column("MaybeText", SqlColumnTypeDefinitions::Text {})
                .RequiredColumn("Utf8", SqlColumnTypeDefinitions::NVarchar { .size = 0 })
                .Column("MaybeUtf8", SqlColumnTypeDefinitions::NVarchar { .size = 0 });
        });
        stmt.Prepare(
            R"(INSERT INTO "LongTextRecord" ("Id", "Text", "MaybeText", "Utf8", "MaybeUtf8") VALUES (?, ?, ?, ?, ?))");
        for (auto const& row: LongTextRows)
            (void) stmt.Execute(row.id,
                                SqlText { LongNarrow(row, 't') },
                                row.maybeIsNull ? std::optional<std::string> {} : std::optional { LongNarrow(row, 'm') },
                                LongUtf8(row),
                                row.maybeIsNull ? std::optional<std::u8string> {} : std::optional { LongUtf8(row) });
    }

    auto const all = dm.Query<LongTextRecord>().All();
    REQUIRE(all.size() == LongTextRows.size());
    for (auto const& record: all)
        CheckLongTextRecord(record);

    for (auto const& row: LongTextRows)
    {
        auto const single = dm.QuerySingle<LongTextRecord>(row.id);
        REQUIRE(single.has_value());
        if (single.has_value())
            CheckLongTextRecord(*single);
    }

    auto iterated = std::size_t { 0 };
    for (auto const& record: SqlRowIterator<LongTextRecord> { dm.Connection() })
    {
        CheckLongTextRecord(record);
        ++iterated;
    }
    CHECK(iterated == LongTextRows.size());
}

// Outside the anonymous namespace: reflection needs the record to have external linkage (MSVC C7631).
/// A record whose integer members' binders stage their values on SQLite (see SqlStagedIntegerDataBinder).
struct IntegerRangeRecord
{
    static constexpr std::string_view TableName = "IntegerRangeRecord";

    Field<std::int64_t, PrimaryKey::ServerSideAutoIncrement> Id;
    Field<std::int8_t> Small;
    Field<std::uint32_t> Large;
    Field<std::optional<std::uint32_t>> MaybeLarge;
};

TEST_CASE_METHOD(SqlTestFixture, "DataMapper writes and reads the full range of int8_t and uint32_t", "[DataMapper]")
{
    auto dm = DataMapper {};
    {
        // BIGINT columns, so every value fits on every database (the record's own column types do not).
        auto stmt = SqlStatement { dm.Connection() };
        stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
            migration.CreateTable("IntegerRangeRecord")
                .PrimaryKeyWithAutoIncrement("Id", SqlColumnTypeDefinitions::Bigint {})
                .RequiredColumn("Small", SqlColumnTypeDefinitions::Bigint {})
                .RequiredColumn("Large", SqlColumnTypeDefinitions::Bigint {})
                .Column("MaybeLarge", SqlColumnTypeDefinitions::Bigint {});
        });
    }

    struct Expected
    {
        std::int8_t small {};
        std::uint32_t large {};
        std::optional<std::uint32_t> maybeLarge {};
    };
    auto const expected = std::array {
        Expected { .small = -128, .large = 4294967295U, .maybeLarge = 2147483648U },
        Expected { .small = -1, .large = 2147483648U, .maybeLarge = std::nullopt },
        Expected { .small = 127, .large = 0, .maybeLarge = 4294967295U },
    };
    auto records = std::vector<IntegerRangeRecord> {};
    for (auto const& row: expected)
        records.push_back(
            IntegerRangeRecord { .Id = {}, .Small = row.small, .Large = row.large, .MaybeLarge = row.maybeLarge });
    // The first record through a single insert, the others through the batch insert.
    dm.CreateExplicit(records.front());
    auto rest = std::vector<IntegerRangeRecord>(std::next(records.begin()), records.end());
    dm.CreateAll(rest);

    // What the database holds, read as text, then every record read back.
    auto stmt = SqlStatement { dm.Connection() };
    auto cursor = stmt.ExecuteDirect(
        R"(SELECT CAST("Small" AS VARCHAR(40)), CAST("Large" AS VARCHAR(40)) FROM "IntegerRangeRecord" ORDER BY "Id")");
    for (auto const& row: expected)
    {
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<std::string>(1) == std::to_string(row.small));
        CHECK(cursor.GetColumn<std::string>(2) == std::to_string(row.large));
    }

    auto const all = dm.Query<IntegerRangeRecord>().OrderBy("Id").All();
    REQUIRE(all.size() == expected.size());
    for (auto const index: std::views::iota(std::size_t { 0 }, expected.size()))
    {
        INFO("record " << index);
        CHECK(all[index].Small.Value() == expected[index].small);
        CHECK(all[index].Large.Value() == expected[index].large);
        CHECK(all[index].MaybeLarge.Value() == expected[index].maybeLarge);
    }
}
