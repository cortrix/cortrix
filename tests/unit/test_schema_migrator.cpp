#include <gtest/gtest.h>

#include <sqlite3.h>

#include <string>
#include <utility>
#include <vector>

#include "cortrix/catalog/schema_provider.h"

namespace cortrix::catalog {
namespace {

// Records each Migrate() call and (optionally) fails, so tests can assert order,
// idempotency, and rollback.
class FakeProvider : public ISchemaProvider {
public:
    FakeProvider(std::string name, int version, std::vector<std::string>* log, bool fail = false)
        : name_(std::move(name)), version_(version), log_(log), fail_(fail) {}

    std::string FeatureName() const override { return name_; }
    int CurrentVersion() const override { return version_; }

    Status Migrate(sqlite3* db, int from, int to) override {
        log_->push_back(name_ + ":" + std::to_string(from) + "->" + std::to_string(to));
        if (fail_) return Status::Internal("provider " + name_ + " boom");
        const std::string ddl = "CREATE TABLE IF NOT EXISTS t_" + name_ + " (id INTEGER)";
        char* err = nullptr;
        sqlite3_exec(db, ddl.c_str(), nullptr, nullptr, &err);
        if (err) sqlite3_free(err);
        return Status::Ok();
    }

private:
    std::string name_;
    int version_;
    std::vector<std::string>* log_;
    bool fail_;
};

class SchemaMigratorTest : public ::testing::Test {
protected:
    void SetUp() override { ASSERT_EQ(sqlite3_open(":memory:", &db_), SQLITE_OK); }
    void TearDown() override { sqlite3_close(db_); }
    sqlite3* db_ = nullptr;
};

TEST_F(SchemaMigratorTest, MigratesProvidersInRegistrationOrder) {
    std::vector<std::string> log;
    FakeProvider a("alpha", 1, &log);
    FakeProvider b("beta", 2, &log);
    SchemaMigrator m;
    m.Register(&a);
    m.Register(&b);

    Status st = m.MigrateCatalog(db_);
    ASSERT_TRUE(st.ok()) << st.message();
    ASSERT_EQ(log.size(), 2u);
    EXPECT_EQ(log[0], "alpha:0->1");
    EXPECT_EQ(log[1], "beta:0->2");
    EXPECT_EQ(m.CurrentVersion(db_, "alpha"), 1);
    EXPECT_EQ(m.CurrentVersion(db_, "beta"), 2);
}

TEST_F(SchemaMigratorTest, IdempotentSecondRunSkips) {
    std::vector<std::string> log;
    FakeProvider a("alpha", 1, &log);
    SchemaMigrator m;
    m.Register(&a);

    EXPECT_TRUE(m.MigrateCatalog(db_).ok());
    EXPECT_TRUE(m.MigrateCatalog(db_).ok());  // already at v1 → no second Migrate
    EXPECT_EQ(log.size(), 1u);
    EXPECT_EQ(m.CurrentVersion(db_, "alpha"), 1);
}

TEST_F(SchemaMigratorTest, FailureRollsBackWholeBatch) {
    std::vector<std::string> log;
    FakeProvider a("alpha", 1, &log);
    FakeProvider bad("beta", 1, &log, /*fail=*/true);
    SchemaMigrator m;
    m.Register(&a);
    m.Register(&bad);

    Status st = m.MigrateCatalog(db_);
    EXPECT_FALSE(st.ok());
    // alpha migrated before beta failed, but the whole transaction rolled back,
    // so alpha's version write is reverted too.
    EXPECT_EQ(m.CurrentVersion(db_, "alpha"), 0);
}

TEST_F(SchemaMigratorTest, UnknownFeatureVersionIsZero) {
    SchemaMigrator m;
    // No schema_version table yet → defaults to 0 without crashing.
    EXPECT_EQ(m.CurrentVersion(db_, "never_registered"), 0);
}

// --- Downgrade guard: data written by a newer binary is refused untouched ---

// Write `version` for `feature` straight into schema_version, as a newer binary
// would have left it.
void SetStoredVersion(sqlite3* db, const std::string& feature, int version) {
    ASSERT_EQ(sqlite3_exec(db,
                           "CREATE TABLE IF NOT EXISTS schema_version ("
                           "feature TEXT PRIMARY KEY, version INTEGER NOT NULL)",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    const std::string sql =
        "INSERT INTO schema_version(feature, version) VALUES('" + feature + "', " +
        std::to_string(version) +
        ") ON CONFLICT(feature) DO UPDATE SET version = excluded.version";
    ASSERT_EQ(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr), SQLITE_OK);
}

bool TableExists(sqlite3* db, const std::string& table) {
    sqlite3_stmt* stmt = nullptr;
    bool found = false;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?",
                           -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, table.c_str(), -1, SQLITE_TRANSIENT);
        found = sqlite3_step(stmt) == SQLITE_ROW;
        sqlite3_finalize(stmt);
    }
    return found;
}

void ExpectMismatchStatus(const Status& st, const std::string& feature, int data_version,
                          int supported_version) {
    ASSERT_FALSE(st.ok());
    EXPECT_EQ(st.code(), StatusCode::kInvalidArgument);
    EXPECT_EQ(st.message().rfind("CX_ERR_SCHEMA_VERSION_MISMATCH: ", 0), 0u) << st.message();
    EXPECT_NE(st.message().find("'" + feature + "'"), std::string::npos) << st.message();
    EXPECT_NE(st.message().find("schema version " + std::to_string(data_version)),
              std::string::npos)
        << st.message();
    EXPECT_NE(st.message().find("up to version " + std::to_string(supported_version)),
              std::string::npos)
        << st.message();
    EXPECT_NE(st.message().find(kSchemaVersionMismatchAction), std::string::npos)
        << st.message();
}

TEST_F(SchemaMigratorTest, MigrateCatalogRefusesNewerStoredVersion) {
    std::vector<std::string> log;
    FakeProvider a("alpha", 2, &log);
    SchemaMigrator m;
    m.Register(&a);
    SetStoredVersion(db_, "alpha", 5);

    Status st = m.MigrateCatalog(db_);
    ExpectMismatchStatus(st, "alpha", 5, 2);
    ASSERT_TRUE(m.LastVersionMismatch().has_value());
    EXPECT_EQ(m.LastVersionMismatch()->feature_name, "alpha");
    EXPECT_EQ(m.LastVersionMismatch()->expected_version, 2);
    EXPECT_EQ(m.LastVersionMismatch()->current_version, 5);
    EXPECT_TRUE(log.empty());                       // no provider Migrate ran
    EXPECT_EQ(m.CurrentVersion(db_, "alpha"), 5);   // version row unchanged
    EXPECT_FALSE(TableExists(db_, "t_alpha"));
}

TEST_F(SchemaMigratorTest, MigrateUnitRefusesNewerStoredVersion) {
    std::vector<std::string> log;
    FakeProvider a("alpha", 1, &log);
    SchemaMigrator m;
    m.Register(&a);
    SetStoredVersion(db_, "alpha", 2);

    Status st = m.MigrateUnit(db_, "unit-1");
    ExpectMismatchStatus(st, "alpha", 2, 1);
    ASSERT_TRUE(m.LastVersionMismatch().has_value());
    EXPECT_EQ(m.LastVersionMismatch()->feature_name, "alpha");
    EXPECT_EQ(m.LastVersionMismatch()->expected_version, 1);
    EXPECT_EQ(m.LastVersionMismatch()->current_version, 2);
    EXPECT_TRUE(log.empty());
    EXPECT_EQ(m.CurrentVersion(db_, "alpha"), 2);
}

TEST_F(SchemaMigratorTest, NewerFeatureBlocksUpgradeOfEarlierFeature) {
    // alpha needs 1 -> 2, beta is newer than this binary. Nothing may run: the
    // database is left exactly as found.
    std::vector<std::string> log;
    FakeProvider a("alpha", 2, &log);
    FakeProvider b("beta", 1, &log);
    SchemaMigrator m;
    m.Register(&a);
    m.Register(&b);
    SetStoredVersion(db_, "alpha", 1);
    SetStoredVersion(db_, "beta", 3);

    Status st = m.MigrateCatalog(db_);
    ExpectMismatchStatus(st, "beta", 3, 1);
    ASSERT_TRUE(m.LastVersionMismatch().has_value());
    EXPECT_EQ(m.LastVersionMismatch()->feature_name, "beta");
    EXPECT_TRUE(log.empty());                       // alpha was NOT migrated
    EXPECT_EQ(m.CurrentVersion(db_, "alpha"), 1);
    EXPECT_EQ(m.CurrentVersion(db_, "beta"), 3);
    EXPECT_FALSE(TableExists(db_, "t_alpha"));
}

TEST_F(SchemaMigratorTest, ReportsFirstNewerFeatureInRegistrationOrder) {
    std::vector<std::string> log;
    FakeProvider a("alpha", 1, &log);
    FakeProvider b("beta", 1, &log);
    FakeProvider c("gamma", 1, &log);
    SchemaMigrator m;
    m.Register(&a);
    m.Register(&b);
    m.Register(&c);
    SetStoredVersion(db_, "beta", 4);
    SetStoredVersion(db_, "gamma", 9);

    Status st = m.MigrateCatalog(db_);
    ExpectMismatchStatus(st, "beta", 4, 1);
    ASSERT_TRUE(m.LastVersionMismatch().has_value());
    EXPECT_EQ(m.LastVersionMismatch()->feature_name, "beta");
    EXPECT_TRUE(log.empty());
}

TEST_F(SchemaMigratorTest, EqualVersionAndUpgradeLeaveMismatchEmpty) {
    std::vector<std::string> log;
    FakeProvider a("alpha", 2, &log);
    FakeProvider b("beta", 3, &log);
    SchemaMigrator m;
    m.Register(&a);
    m.Register(&b);
    SetStoredVersion(db_, "alpha", 2);  // equal: skipped
    SetStoredVersion(db_, "beta", 1);   // older: upgraded

    Status st = m.MigrateUnit(db_, "unit-1");
    ASSERT_TRUE(st.ok()) << st.message();
    EXPECT_FALSE(m.LastVersionMismatch().has_value());
    ASSERT_EQ(log.size(), 1u);
    EXPECT_EQ(log[0], "beta:1->3");
    EXPECT_EQ(m.CurrentVersion(db_, "alpha"), 2);
    EXPECT_EQ(m.CurrentVersion(db_, "beta"), 3);
}

TEST_F(SchemaMigratorTest, MismatchInfoResetsOnNextRun) {
    std::vector<std::string> log;
    FakeProvider a("alpha", 1, &log);
    SchemaMigrator m;
    m.Register(&a);
    SetStoredVersion(db_, "alpha", 2);

    EXPECT_FALSE(m.MigrateCatalog(db_).ok());
    ASSERT_TRUE(m.LastVersionMismatch().has_value());

    SetStoredVersion(db_, "alpha", 1);  // the data is back at a supported version
    Status st = m.MigrateCatalog(db_);
    ASSERT_TRUE(st.ok()) << st.message();
    EXPECT_FALSE(m.LastVersionMismatch().has_value());
    EXPECT_TRUE(log.empty());  // equal version: nothing to migrate
}

}  // namespace
}  // namespace cortrix::catalog
