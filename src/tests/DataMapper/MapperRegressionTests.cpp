// SPDX-License-Identifier: Apache-2.0

// Regression tests for the DataMapper, relation, pool, lock and error detection findings of the bug review (#732).
// The number in a test's comment is the finding's.

#include "../Utils.hpp"
#include "Entities.hpp"

#include <Lightweight/DataMapper/Pool.hpp>
#include <Lightweight/Lightweight.hpp>
#include <Lightweight/SqlErrorDetection.hpp>
#include <Lightweight/SqlScopedLock.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <concepts>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// NOLINTBEGIN(bugprone-unchecked-optional-access)

using namespace Lightweight;
using namespace std::chrono_literals;
using namespace std::string_literals;

struct RegressionStamped
{
    static constexpr std::string_view TableName = "RegressionStamped";

    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    Field<SqlAnsiString<20>> name;
    Field<int> amount;
};

struct RegressionKeyless
{
    static constexpr std::string_view TableName = "RegressionKeyless";

    Field<int> a;
};

struct RegressionManual
{
    static constexpr std::string_view TableName = "RegressionManual";

    Field<int, PrimaryKey::Manual> id {};
    Field<int> amount;
};

struct RegressionAssigned
{
    static constexpr std::string_view TableName = "RegressionAssigned";

    Field<int, PrimaryKey::AutoAssign> id {};
    Field<int, SqlRealName { "amount" }> amount;
};

struct RegressionPair
{
    static constexpr std::string_view TableName = "RegressionPair";

    Field<int, PrimaryKey::Manual> tenant {};
    Field<int, PrimaryKey::Manual> id {};
};

struct RegressionOrder;

struct RegressionAccount
{
    static constexpr std::string_view TableName = "RegressionAccounts";

    Field<int, PrimaryKey::Manual> id {};
    Field<SqlAnsiString<20>> name;
    HasMany<RegressionOrder> orders {};
};

/// A record with a plain member, which is a column like the others.
struct RegressionOrder
{
    static constexpr std::string_view TableName = "RegressionOrders";

    Field<int, PrimaryKey::Manual> id {};
    int rank {};
    BelongsTo<Member(RegressionAccount::id), SqlRealName { "account_id" }> account;
};

namespace
{

template <typename Record>
concept CanDelete = requires(DataMapper& dm, Record const& record) { dm.Delete(record); };

// Finding 80: a record without a primary key has no condition to delete by.
static_assert(CanDelete<RegressionManual>);
static_assert(!CanDelete<RegressionKeyless>);

// Finding 155: records with relations compare.
static_assert(std::equality_comparable<HasMany<Email>>);
static_assert(std::equality_comparable<HasManyThrough<Patient, Through<Appointment>>>);

} // namespace

// Finding 1
TEST_CASE_METHOD(SqlTestFixture, "Records read by a query are unmodified", "[DataMapper][regression]")
{
    auto dm = DataMapper {};
    dm.CreateTable<RegressionStamped>();
    auto created = RegressionStamped { .name = "A", .amount = 1 };
    dm.Create(created);

    auto stale = dm.Query<RegressionStamped>().First().value();
    CHECK_FALSE(dm.IsModified(stale));
    CHECK_FALSE(dm.IsModified(dm.Query<RegressionStamped>().All().front()));
    CHECK_FALSE(dm.IsModified(dm.Query<RegressionStamped>().Range(0, 1).front()));

    auto other = dm.QuerySingle<RegressionStamped>(created.id).value();
    other.amount = 99;
    dm.Update(other);
    stale.name = "B";
    dm.Update(stale);

    auto const stored = dm.QuerySingle<RegressionStamped>(created.id).value();
    CHECK(stored.name.Value() == "B");
    CHECK(stored.amount.Value() == 99);
}

// Finding 10
TEST_CASE_METHOD(SqlTestFixture,
                 "A BelongsTo pointed at another key loads that record",
                 "[DataMapper][relations][regression]")
{
    auto dm = DataMapper {};
    dm.CreateTables<User, Email>();
    auto a = User { .name = "A" };
    auto b = User { .name = "B" };
    dm.Create(a);
    dm.Create(b);
    auto created = Email { .address = "x@example.com", .user = a };
    dm.Create(created);

    auto mail = dm.QuerySingle<Email>(created.id).value();
    mail.user = b.id.Value();
    CHECK(mail.user->name.Value() == "B");
}

// Finding 126
TEST_CASE("Assigning a record of the same key to a BelongsTo loads it", "[DataMapper][relations][regression]")
{
    auto user = User { .id = SqlGuid::Create(), .name = "A" };
    auto mail = Email { .address = "x@example.com", .user = user.id.Value() };
    mail.user = user;
    CHECK(mail.user->name.Value() == "A");
}

// Finding 16
TEST_CASE_METHOD(SqlTestFixture, "Each copy of a record gets a key of its own", "[DataMapper][regression]")
{
    auto dm = DataMapper {};
    dm.CreateTable<Person>();
    auto person = Person { .name = "A" };
    dm.Create(person);
    auto const first = dm.CreateCopyOf(person);
    auto const second = dm.CreateCopyOf(person);
    CHECK(first != person.id.Value());
    CHECK(first != SqlGuid {});
    CHECK(first != second);
    CHECK(dm.Query<Person>().Count() == 3);
}

// Findings 17, 103
TEST_CASE_METHOD(SqlTestFixture,
                 "A HasMany reads the plain members of its records too",
                 "[DataMapper][relations][regression]")
{
    auto dm = DataMapper {};
    dm.CreateTable<RegressionAccount>();
    (void) SqlStatement { dm.Connection() }.ExecuteDirect(
        R"(CREATE TABLE "RegressionOrders" ("id" INT NOT NULL PRIMARY KEY, "rank" INT NOT NULL, "account_id" INT))");
    auto account = RegressionAccount { .id = 5, .name = "A" };
    dm.Create(account);
    auto order = RegressionOrder { .id = 9, .rank = 77, .account = account };
    dm.Create(order);

    auto loaded = dm.QuerySingle<RegressionAccount>(5).value();
    REQUIRE(loaded.orders.Count().value() == 1);
    CHECK(loaded.orders.At(0).rank == 77);
    CHECK(loaded.orders.At(0).account.Value() == 5);

    dm.LoadRelations(loaded);
    REQUIRE(loaded.orders.Count().value() == 1);
    dm.Delete(order);
    dm.LoadRelations(loaded);
    CHECK(loaded.orders.Count().value() == 0);
}

// Finding 27
TEST_CASE_METHOD(SqlTestFixture, "Range after a join orders by the record's own key", "[DataMapper][regression]")
{
    auto dm = DataMapper {};
    dm.CreateTables<User, Email>();
    auto user = User { .name = "A" };
    dm.Create(user);
    auto mail = Email { .address = "x@example.com", .user = user };
    dm.Create(mail);
    CHECK(dm.Query<Email>().InnerJoin<Member(User::id), Member(Email::user)>().Range(0, 10).size() == 1);
}

// Findings 112, 116, 154
TEST_CASE_METHOD(SqlTestFixture, "Range covers every row once", "[DataMapper][regression]")
{
    auto dm = DataMapper {};
    dm.CreateTable<RegressionPair>();
    for (auto const id: { 4, 2, 1, 3 })
        dm.CreateExplicit(RegressionPair { .tenant = 1, .id = id });

    auto ids = std::vector<int> {};
    for (auto const offset: { 0, 2 })
        for (auto const& row: dm.Query<RegressionPair>().Range(static_cast<std::size_t>(offset), 2))
            ids.push_back(row.id.Value());
    CHECK(ids == std::vector { 1, 2, 3, 4 });

    CHECK(dm.Query<RegressionPair>().Range(1, std::numeric_limits<std::int32_t>::max()).size() == 3);
    CHECK(dm.Query<RegressionPair>().Distinct().Range<Member(RegressionPair::tenant)>(0, 10).size() == 1);
}

// Finding 114
TEST_CASE_METHOD(SqlTestFixture,
                 "All of selected fields prepares the loading of relations",
                 "[DataMapper][relations][regression]")
{
    auto dm = DataMapper {};
    dm.CreateTables<User, Email>();
    auto user = User { .name = "A" };
    dm.Create(user);
    auto mail = Email { .address = "x@example.com", .user = user };
    dm.Create(mail);
    auto mails = dm.Query<Email>().All<Member(Email::id), Member(Email::user)>();
    REQUIRE(mails.size() == 1);
    CHECK(mails.front().user->name.Value() == "A");
}

// Finding 102
TEST_CASE_METHOD(SqlTestFixture, "A failed Create leaves the record without a generated key", "[DataMapper][regression]")
{
    auto dm = DataMapper {};
    // The table takes positive amounts only, so that the insert fails after the key was generated.
    (void) dm.Connection();
    auto stmt = SqlStatement { dm.Connection() };
    (void) stmt.ExecuteDirect(
        R"(CREATE TABLE "RegressionAssigned" ("id" INT NOT NULL PRIMARY KEY, "amount" INT NOT NULL CHECK ("amount" > 0)))");
    auto record = RegressionAssigned { .amount = -1 };
    {
        auto const quiet = ScopedSqlNullLogger {};
        CHECK_THROWS(dm.Create(record));
    }
    CHECK(record.id.Value() == 0);
}

// Finding 93
TEST_CASE_METHOD(SqlTestFixture,
                 "Create returns the key of its own table when a trigger inserts elsewhere",
                 "[DataMapper][regression]")
{
    auto dm = DataMapper {};
    dm.CreateTable<RegressionStamped>();
    auto stmt = SqlStatement { dm.Connection() };
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("RegressionAudit")
            .PrimaryKeyWithAutoIncrement("id")
            .Column("what", SqlColumnTypeDefinitions::Integer {});
    });
    for (auto const what: { 1, 2, 3 })
        (void) stmt.ExecuteDirect(std::format(R"(INSERT INTO "RegressionAudit" ("what") VALUES ({}))", what));

    switch (dm.Connection().ServerType())
    {
        case SqlServerType::SQLITE:
            (void) stmt.ExecuteDirect(R"(CREATE TRIGGER "Audit" AFTER INSERT ON "RegressionStamped" BEGIN)"
                                      R"( INSERT INTO "RegressionAudit" ("what") VALUES (9); END)");
            break;
        case SqlServerType::MICROSOFT_SQL:
            (void) stmt.ExecuteDirect(R"(CREATE TRIGGER "Audit" ON "RegressionStamped" AFTER INSERT AS)"
                                      R"( INSERT INTO "RegressionAudit" ("what") VALUES (9))");
            break;
        case SqlServerType::POSTGRESQL:
            (void) stmt.ExecuteDirect(R"(CREATE OR REPLACE FUNCTION regression_audit() RETURNS trigger LANGUAGE plpgsql AS)"
                                      R"( $$ BEGIN INSERT INTO "RegressionAudit" ("what") VALUES (9); RETURN NEW; END $$)");
            (void) stmt.ExecuteDirect(R"(CREATE TRIGGER "Audit" AFTER INSERT ON "RegressionStamped")"
                                      R"( FOR EACH ROW EXECUTE FUNCTION regression_audit())");
            break;
        default:
            SKIP("no trigger written for this database");
    }

    auto record = RegressionStamped { .name = "A", .amount = 1 };
    dm.Create(record);
    CHECK(record.id.Value() == 1);
    CHECK(dm.QuerySingle<RegressionStamped>(record.id).has_value());
}

// Finding 35
TEST_CASE_METHOD(SqlTestFixture, "CreateAll reports a row that the database rejected", "[DataMapper][regression]")
{
    auto dm = DataMapper {};
    dm.CreateTable<RegressionManual>();
    dm.CreateExplicit(RegressionManual { .id = 2, .amount = 0 });
    auto const quiet = ScopedSqlNullLogger {};
    auto records = std::vector<RegressionManual> {
        { .id = 1, .amount = 1 },
        { .id = 2, .amount = 1 },
        { .id = 3, .amount = 1 },
    };
    CHECK_THROWS(dm.CreateAll(records));
}

// Findings 20, 94
TEST_CASE_METHOD(SqlTestFixture, "SqlScopedLock waits as long as asked and no longer", "[SqlScopedLock][regression]")
{
    auto first = SqlConnection {};
    auto second = SqlConnection {};
    auto held = std::optional<SqlScopedLock> { std::in_place, first, "regression_lock", 5000ms };

    auto const timed = [&](std::chrono::milliseconds timeout) {
        auto const quiet = ScopedSqlNullLogger {};
        auto const start = std::chrono::steady_clock::now();
        CHECK_FALSE(SqlScopedLock::TryConstruct(second, "regression_lock", timeout).has_value());
        return std::chrono::steady_clock::now() - start;
    };
    CHECK(timed(0ms) < 2s);
    auto const waited = timed(500ms);
    CHECK(waited >= 400ms);
    CHECK(waited < 5s);

    held.reset();
    CHECK(SqlScopedLock::TryConstruct(second, "regression_lock", 5000ms).has_value());
}

// Finding 20
TEST_CASE_METHOD(SqlTestFixture, "SqlScopedLock leaves the timeouts of its session alone", "[SqlScopedLock][regression]")
{
    auto connection = SqlConnection {};
    auto stmt = SqlStatement { connection };
    auto const query = [&]() -> std::string_view {
        switch (connection.ServerType())
        {
            case SqlServerType::SQLITE:
                return "PRAGMA busy_timeout";
            case SqlServerType::POSTGRESQL:
                return "SELECT current_setting('lock_timeout')";
            default:
                return "SELECT @@LOCK_TIMEOUT";
        }
    }();
    auto const before = stmt.ExecuteDirectScalar<std::string>(query);
    {
        auto const lock = SqlScopedLock { connection, "regression_timeout", 5ms };
    }
    CHECK(stmt.ExecuteDirectScalar<std::string>(query) == before);
}

// Finding 72
TEST_CASE("Rejected credentials are no transient error", "[SqlErrorDetection][regression]")
{
    auto const rejected = SqlErrorInfo { .nativeErrorCode = 101,
                                         .sqlState = "08001",
                                         .message = R"(FATAL:  password authentication failed for user "app")" };
    CHECK_FALSE(IsTransientError(rejected));
    auto const refused = SqlErrorInfo { .nativeErrorCode = 101,
                                        .sqlState = "08001",
                                        .message = "could not connect to server: Connection refused" };
    CHECK(IsTransientError(refused));
}

// Finding 91
TEST_CASE_METHOD(SqlTestFixture, "A pool whose connection fails gives the slot back", "[DataMapper][Pool][regression]")
{
    constexpr auto Config = PoolConfig {
        .initialSize = 0,
        .maxSize = 1,
        .growthStrategy = GrowthStrategy::BoundedWait,
    };
    auto pool = Pool<Config> {};
    {
        auto const quiet = ScopedSqlNullLogger {};
        auto const restore = ScopedDefaultConnectInfo {};
        SqlConnection::SetDefaultConnectInfo(UnconnectableConnectInfo());
        CHECK_THROWS((void) pool.Acquire(100ms));
    }
    CHECK(pool.Acquire(1000ms).has_value());
}

struct RegressionTenantOrder;

struct RegressionTenantOwner
{
    static constexpr std::string_view TableName = "RegressionTenantOwner";

    Field<int, PrimaryKey::Manual> id {};
    Field<int, PrimaryKey::Manual> tenant {};
    HasMany<RegressionTenantOrder> orders {};
};

struct RegressionTenantOrder
{
    static constexpr std::string_view TableName = "RegressionTenantOrder";

    Field<int, PrimaryKey::Manual> id {};
    BelongsTo<Member(RegressionTenantOwner::id), SqlRealName { "owner_id" }> owner;
};

// Finding 153
TEST_CASE_METHOD(SqlTestFixture, "LoadRelations uses the first key member", "[DataMapper][relations][regression]")
{
    auto dm = DataMapper {};
    auto stmt = SqlStatement { dm.Connection() };
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "RegressionTenantOrder" ("id" INT NOT NULL PRIMARY KEY, "owner_id" INT))");
    (void) stmt.ExecuteDirect(R"(INSERT INTO "RegressionTenantOrder" VALUES (1, 1), (2, 1), (3, 2))");
    auto owner = RegressionTenantOwner {};
    owner.id = 1;
    owner.tenant = 2;
    dm.LoadRelations(owner);
    CHECK(owner.orders.Count().value() == 2);
}

struct RegressionTextOrder;

struct RegressionTextOwner
{
    static constexpr std::string_view TableName = "RegressionTextOwner";

    Field<SqlAnsiString<20>, PrimaryKey::Manual> k {};
    HasMany<RegressionTextOrder> orders {};
};

struct RegressionTextOrder
{
    static constexpr std::string_view TableName = "RegressionTextOrder";

    Field<int, PrimaryKey::Manual> id {};
    BelongsTo<Member(RegressionTextOwner::k), SqlRealName { "o" }> owner;
};

// Finding 130
TEST_CASE_METHOD(SqlTestFixture,
                 "Eager loading finds children whose key differs in case",
                 "[DataMapper][relations][regression]")
{
    auto dm = DataMapper {};
    auto stmt = SqlStatement { dm.Connection() };
    auto const collation = [&]() -> std::string {
        switch (dm.Connection().ServerType())
        {
            case SqlServerType::SQLITE:
                return "COLLATE NOCASE";
            case SqlServerType::MICROSOFT_SQL:
                return "COLLATE Latin1_General_CI_AS";
            default:
                return {};
        }
    }();
    if (collation.empty())
        SKIP("this database compares keys exactly");
    (void) stmt.ExecuteDirect(
        std::format(R"(CREATE TABLE "RegressionTextOwner" ("k" VARCHAR(20) {} NOT NULL PRIMARY KEY))", collation));
    (void) stmt.ExecuteDirect(
        std::format(R"(CREATE TABLE "RegressionTextOrder" ("id" INT NOT NULL PRIMARY KEY, "o" VARCHAR(20) {}))", collation));
    (void) stmt.ExecuteDirect(R"(INSERT INTO "RegressionTextOwner" VALUES ('ABC'))");
    (void) stmt.ExecuteDirect(R"(INSERT INTO "RegressionTextOrder" VALUES (1, 'abc'))");
    auto owners = dm.Query<RegressionTextOwner>().With<Member(RegressionTextOwner::orders)>().All();
    REQUIRE(owners.size() == 1);
    CHECK(owners.front().orders.Count().value() == 1);
}

// The findings of the second bug review (#734) start here.

// Finding 26 of #734
TEST_CASE_METHOD(SqlTestFixture, "Update writes a changed key of a record", "[DataMapper][regression]")
{
    auto dm = DataMapper {};
    dm.CreateTable<RegressionManual>();
    auto created = RegressionManual { .id = 1, .amount = 5 };
    dm.Create(created);

    auto record = dm.QuerySingle<RegressionManual>(1).value();
    CHECK(record.id.StoredKey() == 1);
    record.id = 2;
    record.id = 3;
    CHECK(record.id.StoredKey() == 1);
    dm.Update(record);
    CHECK(record.id.StoredKey() == 3);
    CHECK_FALSE(dm.QuerySingle<RegressionManual>(1).has_value());
    CHECK(dm.QuerySingle<RegressionManual>(3).value().amount.Value() == 5);

    // The next change starts from the key the row has now.
    record.id = 4;
    dm.Update(record);
    CHECK(dm.Query<RegressionManual>().Count() == 1);
    CHECK(dm.QuerySingle<RegressionManual>(4).has_value());
}

// Finding 26 of #734
TEST_CASE_METHOD(SqlTestFixture, "Delete and UpdateAll find a record whose key was changed", "[DataMapper][regression]")
{
    auto dm = DataMapper {};
    dm.CreateTable<RegressionManual>();
    for (auto const id: { 1, 2, 3 })
    {
        auto created = RegressionManual { .id = id, .amount = id };
        dm.Create(created);
    }

    // Each record takes the key of another row, which must stay as it is.
    auto records = dm.Query<RegressionManual>().Where(FieldNameOf<Member(RegressionManual::id)>, "<", 3).All();
    REQUIRE(records.size() == 2);
    for (auto& record: records)
    {
        record.amount = record.id.Value() * 10;
        record.id = 3;
    }
    dm.UpdateAll(records);
    CHECK(dm.QuerySingle<RegressionManual>(1).value().amount.Value() == 10);
    CHECK(dm.QuerySingle<RegressionManual>(2).value().amount.Value() == 20);
    CHECK(dm.QuerySingle<RegressionManual>(3).value().amount.Value() == 3);

    CHECK(dm.Delete(records.front()) == 1);
    CHECK(dm.QuerySingle<RegressionManual>(3).has_value());
    CHECK(dm.Query<RegressionManual>().Count() == 2);
}

struct RegressionSupplier;
struct RegressionSupplierAccount;
struct RegressionSupplierHistory;

struct RegressionSupplier
{
    static constexpr std::string_view TableName = "RegressionSupplier";

    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    Field<int> number;
    HasOneThrough<RegressionSupplierHistory, Through<RegressionSupplierAccount>> history {};
};

struct RegressionSupplierAccount
{
    static constexpr std::string_view TableName = "RegressionSupplierAccount";

    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    Field<int> iban;
    BelongsTo<Member(RegressionSupplier::id)> supplier;
};

struct RegressionSupplierHistory
{
    static constexpr std::string_view TableName = "RegressionSupplierHistory";

    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    BelongsTo<Member(RegressionSupplierAccount::id)> account;
};

// Finding 27 of #734
TEST_CASE_METHOD(SqlTestFixture,
                 "A record reached through HasOneThrough loads its relations",
                 "[DataMapper][relations][regression]")
{
    auto dm = DataMapper {};
    dm.CreateTables<RegressionSupplier, RegressionSupplierAccount, RegressionSupplierHistory>();
    auto supplier = RegressionSupplier { .number = 1 };
    dm.Create(supplier);
    auto account = RegressionSupplierAccount { .iban = 77, .supplier = supplier };
    dm.Create(account);
    auto history = RegressionSupplierHistory { .account = account };
    dm.Create(history);

    auto loaded = dm.QuerySingle<RegressionSupplier>(supplier.id.Value()).value();
    CHECK(loaded.history->account->iban.Value() == 77);
}

struct RegressionLine;

struct RegressionBasket
{
    static constexpr std::string_view TableName = "RegressionBasket";

    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    Field<int> number;
    HasMany<RegressionLine> lines {};
};

struct RegressionLine
{
    static constexpr std::string_view TableName = "RegressionLine";

    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    BelongsTo<Member(RegressionBasket::id)> basket;
    Field<int> amount;
};

// Finding 52 of #734
TEST_CASE_METHOD(SqlTestFixture, "The callback of HasMany::Each can write", "[DataMapper][relations][regression]")
{
    auto dm = DataMapper {};
    dm.CreateTables<RegressionBasket, RegressionLine>();
    auto basket = RegressionBasket { .number = 1 };
    dm.Create(basket);
    for (auto const amount: { 1, 2, 3 })
    {
        auto line = RegressionLine { .basket = basket, .amount = amount };
        dm.Create(line);
    }
    auto loaded = dm.QuerySingle<RegressionBasket>(basket.id.Value()).value();
    CHECK(loaded.lines
              .Each([&](RegressionLine const& line) {
                  auto changed = line;
                  changed.amount = line.amount.Value() * 10;
                  dm.Update(changed);
              })
              .has_value());
    CHECK(dm.Query<RegressionLine>().Where(FieldNameOf<Member(RegressionLine::amount)>, ">=", 10).Count() == 3);
}

// Finding 51 of #734
TEST_CASE_METHOD(SqlTestFixture, "A borrower's truncation mode ends with the borrowing", "[DataMapper][Pool][regression]")
{
    constexpr auto Config = PoolConfig {
        .initialSize = 1,
        .maxSize = 1,
        .growthStrategy = GrowthStrategy::BoundedWait,
    };
    auto pool = Pool<Config> {};
    auto usual = SqlStringTruncationMode::Truncate;
    {
        auto mapper = pool.Acquire(1000ms);
        REQUIRE(mapper.has_value());
        usual = (*mapper)->Connection().StringTruncationMode();
        (*mapper)->Connection().SetStringTruncationMode(
            usual == SqlStringTruncationMode::Error ? SqlStringTruncationMode::Truncate : SqlStringTruncationMode::Error);
    }
    auto mapper = pool.Acquire(1000ms);
    REQUIRE(mapper.has_value());
    CHECK((*mapper)->Connection().StringTruncationMode() == usual);
}

// Finding 62 of #734
TEST_CASE_METHOD(SqlTestFixture, "Locks whose long names differ at the end are two", "[SqlScopedLock][regression]")
{
    auto first = SqlConnection {};
    auto second = SqlConnection {};
    auto const common = std::string(300, 'n');
    auto const held = SqlScopedLock::TryConstruct(first, common + "1", 0ms);
    REQUIRE(held.has_value());
    CHECK(SqlScopedLock::TryConstruct(second, common + "2", 0ms).has_value());
    CHECK_FALSE(SqlScopedLock::TryConstruct(second, common + "1", 0ms).has_value());
}

// Finding 63 of #734
TEST_CASE_METHOD(SqlTestFixture, "SQLite takes no lock that a rollback would undo", "[SqlScopedLock][regression]")
{
    auto connection = SqlConnection {};
    if (connection.ServerType() != SqlServerType::SQLITE)
        SKIP("only on SQLite a lock is a row");
    {
        auto const transaction = SqlTransaction { connection, SqlTransactionMode::ROLLBACK };
        auto const lock = SqlScopedLock::TryConstruct(connection, "inside", 0ms);
        REQUIRE_FALSE(lock.has_value());
        CHECK(lock.error().reason == SqlLockFailureReason::ParameterError);
    }
    CHECK(SqlScopedLock::TryConstruct(connection, "inside", 0ms).has_value());
}

// What ddl2cpp generates for a decimal wider than SqlNumeric holds.
struct RegressionWideDecimal
{
    static constexpr std::string_view TableName = "RegressionWideDecimal";

    Field<int, PrimaryKey::Manual, SqlRealName { "id" }> id;
    Field<SqlDynamicNumeric, SqlRealName { "amount" }> amount;
    Field<std::optional<SqlDynamicNumeric>, SqlRealName { "discount" }> discount;
};

// Finding 37 of #734
TEST_CASE_METHOD(SqlTestFixture, "A record reads and writes decimals of any precision", "[DataMapper][regression]")
{
    using namespace SqlColumnTypeDefinitions;

    auto dm = DataMapper {};
    auto stmt = SqlStatement { dm.Connection() };
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("RegressionWideDecimal")
            .PrimaryKey("id", Integer {})
            .RequiredColumn("amount", Decimal { .precision = 38, .scale = 4 })
            .Column("discount", Decimal { .precision = 38, .scale = 4 });
    });
    auto const decimal = [](std::string_view text) {
        return SqlDynamicNumeric::FromString(text, 19, 4).value();
    };

    auto record = RegressionWideDecimal { .id = 1, .amount = decimal("12345.6789"), .discount = decimal("-0.25") };
    dm.CreateExplicit(record);
    record.id = 2;
    record.amount = decimal("7");
    record.discount = std::nullopt;
    dm.CreateExplicit(record);
    record.id = 3;
    record.discount = decimal("3.5");
    dm.CreateExplicit(record);

    auto const records = dm.Query<RegressionWideDecimal>().OrderBy("id").All();
    REQUIRE(records.size() == 3);
    CHECK(records[0].amount.Value() == decimal("12345.6789"));
    CHECK(records[0].discount.Value() == decimal("-0.25"));
    CHECK(records[1].amount.Value() == decimal("7"));
    CHECK_FALSE(records[1].discount.Value().has_value());
    CHECK(records[2].discount.Value() == decimal("3.5"));

    auto const single = dm.QuerySingle<RegressionWideDecimal>(1);
    REQUIRE(single.has_value());
    CHECK(single->amount.Value() == decimal("12345.6789"));

    // More digits than the type holds: refused, not rounded.
    (void) stmt.ExecuteDirect(R"(UPDATE "RegressionWideDecimal" SET "amount" = 1234567890123456789012345 WHERE "id" = 1)");
    CHECK_THROWS_AS(dm.QuerySingle<RegressionWideDecimal>(1), SqlException);
}

// ------------------------------------------------------------------------------------------------ issue #741

struct RegressionCode
{
    static constexpr std::string_view TableName = "RegressionCode";

    Field<std::string, PrimaryKey::Manual> code {};
    Field<int> amount;
};

// Finding 1 of #741
TEST_CASE_METHOD(SqlTestFixture, "A primary key can be assigned from its own value", "[DataMapper][regression]")
{
    auto dm = DataMapper {};
    SqlStatement { dm.Connection() }.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("RegressionCode")
            .PrimaryKey("code", SqlColumnTypeDefinitions::Varchar { .size = 60 })
            .RequiredColumn("amount", SqlColumnTypeDefinitions::Integer {});
    });
    auto record = RegressionCode { .code = "a code that is longer than a small string", .amount = 1 };
    dm.CreateExplicit(record);

    record.code = record.code.Value();
    CHECK(record.code.Value() == "a code that is longer than a small string");
    record.amount = 2;
    dm.Update(record);
    CHECK(dm.QuerySingle<RegressionCode>("a code that is longer than a small string").value().amount.Value() == 2);

    record.code = std::string_view { record.code.Value() }.substr(0, 6);
    CHECK(record.code.Value() == "a code");
    dm.Update(record);
    CHECK(dm.QuerySingle<RegressionCode>("a code").has_value());
    CHECK(dm.Query<RegressionCode>().Count() == 1);
}

// Finding 3 of #741
TEST_CASE_METHOD(SqlTestFixture, "A record inserted under another key stands for the new row", "[DataMapper][regression]")
{
    auto dm = DataMapper {};
    dm.CreateTable<RegressionManual>();
    auto const original = RegressionManual { .id = 10, .amount = 1 };
    dm.CreateExplicit(original);

    auto copy = dm.QuerySingle<RegressionManual>(10).value();
    copy.id = 11;
    dm.CreateExplicit(copy);
    copy.amount = 5;
    dm.Update(copy);
    CHECK(dm.QuerySingle<RegressionManual>(10).value().amount.Value() == 1);
    CHECK(dm.QuerySingle<RegressionManual>(11).value().amount.Value() == 5);
    dm.Delete(copy);
    CHECK(dm.QuerySingle<RegressionManual>(10).has_value());
    CHECK_FALSE(dm.QuerySingle<RegressionManual>(11).has_value());
}

struct RegressionOwnTimestamps
{
    static constexpr std::string_view TableName = "RegressionOwnTimestamps";

    Field<int, PrimaryKey::Manual> id {};
    Field<SqlDateTime, FieldTimestamp::CreatedAt> created {};
};

// Finding 22 of #741
TEST_CASE_METHOD(SqlTestFixture, "The timestamp clock of a borrower goes when the mapper is returned", "[Pool][regression]")
{
    auto pool = Pool<PoolConfig { .initialSize = 1, .maxSize = 1, .growthStrategy = GrowthStrategy::BoundedWait }> {};
    auto const fixed =
        SqlDateTime { std::chrono::year { 2001 }, std::chrono::month { 2 }, std::chrono::day { 3 }, 4h, 5min, 6s };
    {
        auto mapper = pool.Acquire();
        mapper->CreateTable<RegressionOwnTimestamps>();
        mapper->SetTimestampClock([fixed] { return fixed; });
        auto record = RegressionOwnTimestamps {};
        record.id = 1;
        mapper->Create(record);
        CHECK(record.created.Value() == fixed);
    }
    auto mapper = pool.Acquire();
    auto record = RegressionOwnTimestamps {};
    record.id = 2;
    mapper->Create(record);
    CHECK(record.created.Value() != fixed);
}

// Finding 34 of #741
TEST_CASE_METHOD(SqlTestFixture, "Acquire() with the longest timeout waits", "[Pool][regression]")
{
    auto pool = Pool<PoolConfig { .initialSize = 1, .maxSize = 1, .growthStrategy = GrowthStrategy::BoundedWait }> {};
    auto holder = std::optional { pool.Acquire() };
    auto const returning = std::jthread { [&] {
        std::this_thread::sleep_for(50ms);
        holder.reset();
    } };
    CHECK(pool.Acquire((std::chrono::milliseconds::max) ()).has_value());
}

// NOLINTEND(bugprone-unchecked-optional-access)

// Finding 1 of #743
TEST_CASE_METHOD(SqlTestFixture,
                 "A query of records is ordered and grouped by a qualified column",
                 "[DataMapper][regression]")
{
    auto dm = DataMapper {};
    dm.CreateTable<RegressionManual>();
    for (auto const id: { 2, 3, 1 })
        dm.CreateExplicit(RegressionManual { .id = id, .amount = 10 * id });

    auto const ids = [](std::vector<RegressionManual> const& records) {
        auto result = std::vector<int> {};
        for (auto const& record: records)
            result.push_back(record.id.Value());
        return result;
    };
    constexpr auto Qualified = QualifiedColumnName<"RegressionManual.amount">;
    auto const ofTable = SqlQualifiedTableColumnName { .tableName = "RegressionManual", .columnName = "amount" };
    CHECK(ids(dm.Query<RegressionManual>().OrderBy(Qualified).All()) == std::vector { 1, 2, 3 });
    CHECK(ids(dm.Query<RegressionManual>().OrderBy(ofTable, SqlResultOrdering::DESCENDING).All())
          == std::vector { 3, 2, 1 });
    CHECK(ids(dm.Query<RegressionManual>().OrderBy(Qualified).First(1)) == std::vector { 1 });
    CHECK(dm.Query<RegressionManual>().OrderBy(Qualified).First().has_value());
    CHECK(ids(dm.Query<RegressionManual>().OrderBy(Qualified).Range(1, 2)) == std::vector { 2, 3 });
    CHECK(dm.Query<RegressionManual>().GroupBy(Qualified).All<Member(RegressionManual::amount)>().size() == 3);
    CHECK(dm.Query<RegressionManual>().GroupBy(ofTable).All<Member(RegressionManual::amount)>().size() == 3);
}

// Finding 2 of #743
TEST_CASE_METHOD(SqlTestFixture, "A misspelled column is an error", "[DataMapper][regression]")
{
    auto dm = DataMapper {};
    if (dm.Connection().ServerType() == SqlServerType::SQLITE && dm.Connection().DriverId() == SqlDriverId::Odbc)
        SKIP("the SQLite ODBC driver reads an unknown name in double quotes as a text (docs/drivers.md)");
    dm.CreateTable<RegressionManual>();
    CHECK_THROWS_AS(dm.Query<RegressionManual>().Where("amuont", "<>", 1).All(), SqlException);
    CHECK_THROWS_AS(dm.Query<RegressionManual>().OrderBy("amuont").All(), SqlException);
}
