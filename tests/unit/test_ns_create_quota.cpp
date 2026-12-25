#include <gtest/gtest.h>

#include <sqlite3.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "httplib.h"

#include "cortrix/auth/api_key_auth.h"
#include "cortrix/catalog/catalog_db.h"
#include "cortrix/catalog/catalog_types.h"
#include "cortrix/catalog/default_ns_router.h"
#include "cortrix/common/result.h"
#include "cortrix/common/status.h"
#include "cortrix/config/config.h"
#include "cortrix/namespace/namespace_manager.h"
#include "cortrix/resource/f05_config.h"
#include "cortrix/resource/namespace_pool.h"
#include "cortrix/resource/pool_error.h"
#include "cortrix/server/http_server.h"
#include "cortrix/store/i_vector_store.h"
#include "cortrix/store/iindex.h"
#include "cortrix/store/iindex_factory.h"
#include "cortrix/store/recover_stores.h"
#include "cortrix/store/write_coordinator.h"

// Namespace creation against a full pool: a real catalog database (foreign keys
// on, opened the way the server opens it), a real DefaultINSRouter, a real
// DefaultNamespacePool with a small max_namespaces_per_instance, and the real
// HTTP route. Covers the quota error body (429 / quota / structured_data) and
// the rollback of the catalog rows when the pool rejects the create.
namespace cortrix {
namespace {

using json = nlohmann::json;
using cortrix::resource::DefaultNamespacePool;
using cortrix::resource::F05Config;
using cortrix::store::IIndex;
using cortrix::store::IIndexFactory;
using cortrix::store::IndexConfig;
using cortrix::store::IndexStats;
using cortrix::store::WriteCoordinator;
using cortrix::store::WriteCoordinatorConfig;

// ── test doubles (same shape as the ones in test_namespace_pool.cpp) ─────────

class QuotaFakeIndex : public IIndex, public cortrix::store::IVectorStore {
public:
    Status AddPoint(const float*, uint64_t, const observability::TraceContext*) override {
        return Status::Ok();
    }
    Status MarkDelete(uint64_t, const observability::TraceContext*) override {
        return Status::Ok();
    }
    Status AddPoints(const std::vector<std::pair<const float*, uint64_t>>&,
                     const observability::TraceContext*) override {
        return Status::Ok();
    }
    std::vector<std::pair<uint64_t, float>> Search(const float*, int, int,
                                                   const observability::TraceContext*) override {
        return {};
    }
    bool Exists(uint64_t) override { return false; }
    Status Snapshot() override { return Status::Ok(); }
    Status Recover() override { return Status::Ok(); }
    Status Shutdown() override { return Status::Ok(); }
    IndexStats GetStats() override { return IndexStats{}; }
    std::size_t GetMemoryFootprintBytes() const override { return 0; }
    std::vector<std::pair<uint64_t, float>> Search(const float*, int,
                                                   const observability::TraceContext*) override {
        return {};
    }
    bool Exists(uint64_t, const observability::TraceContext*) override { return false; }
    Status Snapshot(const observability::TraceContext*) override { return Status::Ok(); }
    Status Recover(const observability::TraceContext*) override { return Status::Ok(); }
};

class QuotaFakeIndexFactory : public IIndexFactory {
public:
    // Opening a unit directory whose path contains this text fails (a namespace
    // that cannot be loaded).
    std::string fail_open_containing;

    Result<std::unique_ptr<IIndex>> Create(const std::string&, const IndexConfig&) override {
        return Result<std::unique_ptr<IIndex>>(std::make_unique<QuotaFakeIndex>());
    }
    Result<std::unique_ptr<IIndex>> Open(const std::string& path) override {
        if (!fail_open_containing.empty() &&
            path.find(fail_open_containing) != std::string::npos) {
            return Status::Unavailable("simulated load failure");
        }
        return Result<std::unique_ptr<IIndex>>(std::make_unique<QuotaFakeIndex>());
    }
};

resource::WriteCoordinatorFactory MakeCoordFactory() {
    return [](const std::string& data_dir, const WriteCoordinatorConfig& cfg,
              cortrix::store::IVectorStore* vs, cortrix::store::IMetadataStore* ms,
              cortrix::store::IBlobStore* bs) -> Result<std::unique_ptr<WriteCoordinator>> {
        auto coord = std::make_unique<WriteCoordinator>(data_dir, cfg, vs, ms, bs);
        Status init = coord->Init();
        if (!init.ok()) return init;
        return Result<std::unique_ptr<WriteCoordinator>>(std::move(coord));
    };
}

class QuotaHttpListener {
public:
    explicit QuotaHttpListener(httplib::Server& server)
        : server_(server), port_(server_.bind_to_any_port("127.0.0.1")) {
        if (port_ > 0) {
            thread_ = std::thread([this] { server_.listen_after_bind(); });
            server_.wait_until_ready();
        }
    }
    ~QuotaHttpListener() {
        if (thread_.joinable()) {
            server_.stop();
            thread_.join();
        }
    }
    int port() const { return port_; }

private:
    httplib::Server& server_;
    const int port_;
    std::thread thread_;
};

// ── fixture ──────────────────────────────────────────────────────────────────

constexpr size_t kLimit = 2;

class NsCreateQuotaTest : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = std::filesystem::temp_directory_path() /
                ("ns_create_quota_" + std::to_string(reinterpret_cast<uintptr_t>(this)));
        std::filesystem::create_directories(root_);
        ASSERT_TRUE(catalog_.Open((root_ / "catalog.db").string()).ok());

        // The rollback only fails on a database that enforces foreign keys, so make
        // sure this one does.
        sqlite3_stmt* stmt = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(catalog_.db(), "PRAGMA foreign_keys", -1, &stmt, nullptr),
                  SQLITE_OK);
        ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
        ASSERT_EQ(sqlite3_column_int(stmt, 0), 1);
        sqlite3_finalize(stmt);

        F05Config cfg;
        cfg.max_namespaces_per_instance = kLimit;
        cfg.data_root = (root_ / "units").string();
        std::filesystem::create_directories(cfg.data_root);

        pool_cfg_ = cfg;
        router_ = std::make_unique<catalog::DefaultINSRouter>(catalog_.db());
        router_->SetNamespaceLimit(kLimit);
        pool_ = std::make_unique<DefaultNamespacePool>(&index_factory_, MakeCoordFactory(),
                                                       router_.get(), nullptr, cfg);
        router_->SetPool(pool_.get());
        for (const char* ns : {"ns-a", "ns-b", "ns-c", "ns-d", "ns-e"}) {
            std::filesystem::create_directories(root_ / "units" / (std::string("unit-") + ns));
        }
    }

    // A new pool over the same catalog, as after a restart.
    void RestartPool() {
        router_->SetPool(nullptr);
        pool_.reset();
        pool_ = std::make_unique<DefaultNamespacePool>(&index_factory_, MakeCoordFactory(),
                                                       router_.get(), nullptr, pool_cfg_);
        router_->SetPool(pool_.get());
    }

    void TearDown() override {
        router_.reset();
        pool_.reset();
        catalog_.Close();
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }

    catalog::NSMetadata MakeNs(const std::string& id) {
        catalog::NSMetadata m;
        m.namespace_id = id;
        m.name = id;
        m.tenant_id = "default_tenant";
        return m;
    }

    int CountRows(const std::string& table, const std::string& where) {
        const std::string sql = "SELECT COUNT(*) FROM " + table + " WHERE " + where;
        sqlite3_stmt* stmt = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(catalog_.db(), sql.c_str(), -1, &stmt, nullptr), SQLITE_OK);
        int n = -1;
        if (stmt && sqlite3_step(stmt) == SQLITE_ROW) n = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
        return n;
    }

    size_t ListedCount() {
        auto listed = router_->ListNamespaces();
        EXPECT_TRUE(listed.ok());
        return listed.ok() ? listed.value().results.size() : 0;
    }

    bool Listed(const std::string& id) {
        auto listed = router_->ListNamespaces();
        if (!listed.ok()) return false;
        for (const auto& r : listed.value().results) {
            if (r == id) return true;
        }
        return false;
    }

    void FillPool() {
        ASSERT_TRUE(router_->CreateNamespace(MakeNs("ns-a")).ok());
        ASSERT_TRUE(router_->CreateNamespace(MakeNs("ns-b")).ok());
    }

    std::filesystem::path root_;
    F05Config pool_cfg_;
    catalog::CatalogDb catalog_;
    QuotaFakeIndexFactory index_factory_;
    std::unique_ptr<catalog::DefaultINSRouter> router_;
    std::unique_ptr<DefaultNamespacePool> pool_;
};

// ── router level ─────────────────────────────────────────────────────────────

TEST_F(NsCreateQuotaTest, RejectedCreateLeavesNoCatalogRows) {
    FillPool();
    ASSERT_EQ(ListedCount(), kLimit);

    Status s = router_->CreateNamespace(MakeNs("ns-c"));
    ASSERT_FALSE(s.ok());
    EXPECT_EQ(s.message().rfind("CX_ERR_NS_QUOTA_EXCEEDED", 0), 0u) << s.message();

    EXPECT_FALSE(Listed("ns-c"));
    EXPECT_EQ(CountRows("namespaces", "ns_id='ns-c'"), 0);
    EXPECT_EQ(CountRows("ns_units", "ns_id='ns-c'"), 0);
    EXPECT_EQ(CountRows("units", "unit_id='unit-ns-c'"), 0);
    EXPECT_FALSE(router_->GetNamespace("ns-c").ok());
}

TEST_F(NsCreateQuotaTest, RejectedCreateDoesNotChangeNamespaceCount) {
    FillPool();
    const size_t before = ListedCount();
    const int rows_before = CountRows("namespaces", "1=1");

    EXPECT_FALSE(router_->CreateNamespace(MakeNs("ns-c")).ok());
    EXPECT_FALSE(router_->CreateNamespace(MakeNs("ns-c")).ok());  // retry: still a quota error

    EXPECT_EQ(ListedCount(), before);
    EXPECT_EQ(CountRows("namespaces", "1=1"), rows_before);
}

TEST_F(NsCreateQuotaTest, RejectedNameCanBeCreatedAfterFreeingASlot) {
    FillPool();
    ASSERT_FALSE(router_->CreateNamespace(MakeNs("ns-c")).ok());

    ASSERT_TRUE(router_->DeleteNamespace("ns-a").ok());
    Status retry = router_->CreateNamespace(MakeNs("ns-c"));
    EXPECT_TRUE(retry.ok()) << retry.message();
    EXPECT_TRUE(Listed("ns-c"));
    EXPECT_EQ(CountRows("namespaces", "ns_id='ns-c' AND status='active'"), 1);
}

TEST_F(NsCreateQuotaTest, QuotaStatusNamesLimitCountAndConfigKey) {
    FillPool();
    Status s = router_->CreateNamespace(MakeNs("ns-c"));
    ASSERT_FALSE(s.ok());
    EXPECT_NE(s.message().find("at most 2 namespaces"), std::string::npos) << s.message();
    EXPECT_NE(s.message().find("currently has 2"), std::string::npos) << s.message();
    EXPECT_NE(s.message().find("Delete a namespace"), std::string::npos) << s.message();
    EXPECT_NE(s.message().find("ask an administrator to raise namespace.max_namespaces_per_instance"),
              std::string::npos)
        << s.message();
    // The machine-readable suffix the HTTP layer parses stays last and intact.
    EXPECT_NE(s.message().find("(current_count=2, limit=2)"), std::string::npos) << s.message();
    auto sd = resource::PoolStructuredDataFromStatus(s, "ns-c");
    ASSERT_TRUE(sd.has_value());
    EXPECT_EQ(sd->at("current_count"), 2);
    EXPECT_EQ(sd->at("limit"), 2);
}

// ── the count lives in the catalog insert transaction ────────────────────────

// Rejections are still counted and logged, even though the pool no longer makes
// the decision.
TEST_F(NsCreateQuotaTest, RejectedCreateIsCountedAndLogged) {
    FillPool();
    EXPECT_FALSE(router_->CreateNamespace(MakeNs("ns-c")).ok());
    EXPECT_FALSE(router_->CreateNamespace(MakeNs("ns-d")).ok());

    EXPECT_EQ(pool_->GetPoolStats().rejected_creates_total.ns_count_exceeded, 2u);
    EXPECT_EQ(pool_->GetPoolStats().rejected_creates_total.memory_exceeded, 0u);
    auto explain = pool_->GetExplainState();
    ASSERT_EQ(explain.recent_rejections.size(), 2u);
    EXPECT_EQ(explain.recent_rejections[0].namespace_id, "ns-c");
    EXPECT_EQ(explain.recent_rejections[0].reason, "ns_count_exceeded");
    EXPECT_EQ(explain.recent_rejections[1].namespace_id, "ns-d");
}

// The number compared with the limit is the catalog's, not the loaded count: with
// the limit reached in the catalog and one namespace not loaded, a create is still
// refused. (Otherwise the next restart would find one namespace too many.)
TEST_F(NsCreateQuotaTest, CatalogCountDecidesWhenOneNamespaceDidNotLoad) {
    FillPool();
    index_factory_.fail_open_containing = "unit-ns-b";
    RestartPool();
    auto report = pool_->StartupLoadAll();
    ASSERT_TRUE(report.ok());
    EXPECT_EQ(report.value().loaded_successfully, 1u);
    EXPECT_EQ(report.value().failed, 1u);
    ASSERT_EQ(pool_->GetPoolStats().pool_size_current, 1u);  // fewer loaded than the limit
    ASSERT_EQ(ListedCount(), kLimit);

    Status s = router_->CreateNamespace(MakeNs("ns-c"));
    ASSERT_FALSE(s.ok());
    EXPECT_EQ(s.message().rfind("CX_ERR_NS_QUOTA_EXCEEDED", 0), 0u) << s.message();
    auto sd = resource::PoolStructuredDataFromStatus(s, "ns-c");
    ASSERT_TRUE(sd.has_value());
    EXPECT_EQ(sd->at("current_count"), 2);  // the catalog's count, not the pool's 1
    EXPECT_FALSE(Listed("ns-c"));
}

// Soft-deleted namespaces do not count; the freed slot is usable at once.
TEST_F(NsCreateQuotaTest, DeletedNamespaceFreesItsSlot) {
    FillPool();
    ASSERT_TRUE(router_->DeleteNamespace("ns-a").ok());
    EXPECT_TRUE(router_->CreateNamespace(MakeNs("ns-c")).ok());
    EXPECT_FALSE(router_->CreateNamespace(MakeNs("ns-d")).ok());
}

// A name that exists keeps its AlreadyExists answer on a full instance.
TEST_F(NsCreateQuotaTest, ExistingNameStaysAlreadyExistsWhenFull) {
    FillPool();
    Status s = router_->CreateNamespace(MakeNs("ns-a"));
    ASSERT_FALSE(s.ok());
    EXPECT_EQ(s.message().find("CX_ERR_NS_QUOTA_EXCEEDED"), std::string::npos) << s.message();
    EXPECT_EQ(pool_->GetPoolStats().rejected_creates_total.ns_count_exceeded, 0u);
}

// Two creates race for the last slot: exactly one wins, the other gets the quota
// error and leaves no row.
TEST_F(NsCreateQuotaTest, ConcurrentCreatesForTheLastSlotYieldExactlyOne) {
    ASSERT_TRUE(router_->CreateNamespace(MakeNs("ns-a")).ok());  // one slot left

    std::vector<std::thread> threads;
    std::vector<Status> results(2);
    const char* names[2] = {"ns-b", "ns-c"};
    std::atomic<bool> go{false};
    for (int i = 0; i < 2; ++i) {
        threads.emplace_back([&, i] {
            while (!go.load()) std::this_thread::yield();
            results[i] = router_->CreateNamespace(MakeNs(names[i]));
        });
    }
    go.store(true);
    for (auto& t : threads) t.join();

    const int ok_count = static_cast<int>(results[0].ok()) + static_cast<int>(results[1].ok());
    EXPECT_EQ(ok_count, 1) << results[0].message() << " / " << results[1].message();
    const Status& loser = results[0].ok() ? results[1] : results[0];
    EXPECT_EQ(loser.message().rfind("CX_ERR_NS_QUOTA_EXCEEDED", 0), 0u) << loser.message();
    EXPECT_EQ(ListedCount(), kLimit);
    EXPECT_EQ(CountRows("namespaces", "1=1"), static_cast<int>(kLimit));
}

// ── HTTP level ───────────────────────────────────────────────────────────────

TEST_F(NsCreateQuotaTest, HttpCreateBeyondLimitReturns429Quota) {
    CortrixConfig config;
    config.auth.enabled = false;
    ApiKeyAuth auth;
    NamespaceManager ns_mgr(config.ns.data_dir);
    CortrixHttpServer server(config, auth, ns_mgr);
    server.SetNamespaceRouter(router_.get());
    server.RegisterRoutes();
    QuotaHttpListener listener(server.server());
    ASSERT_GT(listener.port(), 0);
    httplib::Client client("127.0.0.1", listener.port());

    for (const char* ns : {"ns-a", "ns-b"}) {
        auto ok = client.Post("/api/v1/namespaces", json{{"name", ns}}.dump(), "application/json");
        ASSERT_TRUE(ok);
        ASSERT_EQ(ok->status, 201) << ok->body;
    }

    auto res = client.Post("/api/v1/namespaces", R"({"name":"ns-c"})", "application/json");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 429) << res->body;
    const json error = json::parse(res->body).at("error");
    EXPECT_EQ(error.at("code"), "CX_ERR_NS_QUOTA_EXCEEDED");
    EXPECT_EQ(error.at("category"), "quota");
    EXPECT_EQ(error.at("retryable"), false);
    EXPECT_TRUE(error.at("retry_after_ms").is_null());
    const json& sd = error.at("structured_data");
    EXPECT_EQ(sd.size(), 3u);
    EXPECT_EQ(sd.at("limit"), static_cast<int>(kLimit));
    EXPECT_EQ(sd.at("current_count"), static_cast<int>(kLimit));
    EXPECT_EQ(sd.at("namespace_id"), "ns-c");

    // No shell left behind: not listed, not readable, same name can be retried.
    EXPECT_FALSE(Listed("ns-c"));
    auto got = client.Get("/api/v1/namespaces/ns-c");
    ASSERT_TRUE(got);
    EXPECT_EQ(got->status, 404) << got->body;

    ASSERT_TRUE(router_->DeleteNamespace("ns-a").ok());
    auto retry = client.Post("/api/v1/namespaces", R"({"name":"ns-c"})", "application/json");
    ASSERT_TRUE(retry);
    EXPECT_EQ(retry->status, 201) << retry->body;
}

// ── memory budget error mapping (function level) ─────────────────────────────

TEST(NsCreateBudgetErrorTest, BudgetStatusMapsTo429QuotaWithItsOwnKeys) {
    Status s = resource::PoolBudgetStatus(/*budget_used=*/900, /*budget_limit=*/1000,
                                          /*estimated_size=*/200);
    EXPECT_EQ(s.message().rfind("CX_ERR_NS_RESOURCE_BUDGET_EXCEEDED", 0), 0u) << s.message();
    EXPECT_NE(s.message().find("1000 bytes"), std::string::npos) << s.message();
    EXPECT_NE(s.message().find("900 bytes"), std::string::npos) << s.message();
    EXPECT_NE(s.message().find("200 bytes"), std::string::npos) << s.message();
    EXPECT_EQ(s.message().find("max_namespaces"), std::string::npos) << s.message();

    httplib::Response res;
    WriteJsonErrorWithData(res, s, NamespaceErrorData(s, "ns-x", "default_tenant"), "req-1");
    EXPECT_EQ(res.status, 429);
    const json error = json::parse(res.body).at("error");
    EXPECT_EQ(error.at("code"), "CX_ERR_NS_RESOURCE_BUDGET_EXCEEDED");
    EXPECT_EQ(error.at("category"), "quota");
    EXPECT_EQ(error.at("retryable"), false);
    EXPECT_TRUE(error.at("retry_after_ms").is_null());
    const json& sd = error.at("structured_data");
    EXPECT_EQ(sd.size(), 4u);
    EXPECT_EQ(sd.at("budget_used"), 900);
    EXPECT_EQ(sd.at("budget_limit"), 1000);
    EXPECT_EQ(sd.at("estimated_size"), 200);
    EXPECT_EQ(sd.at("namespace_id"), "ns-x");
}

TEST(NsCreateBudgetErrorTest, QuotaStatusMapsTo429QuotaWithItsOwnKeys) {
    Status s = resource::PoolNsQuotaStatus(/*current_count=*/64, /*limit=*/64);
    httplib::Response res;
    WriteJsonErrorWithData(res, s, NamespaceErrorData(s, "ns-x", "default_tenant"), "req-2");
    EXPECT_EQ(res.status, 429);
    const json error = json::parse(res.body).at("error");
    EXPECT_EQ(error.at("category"), "quota");
    EXPECT_EQ(error.at("structured_data"),
              (json{{"current_count", 64}, {"limit", 64}, {"namespace_id", "ns-x"}}));
}

TEST(NsCreateBudgetErrorTest, StructuredDataIsAbsentForOtherStatuses) {
    EXPECT_FALSE(resource::PoolStructuredDataFromStatus(Status::NotFound("x"), "ns").has_value());
    EXPECT_FALSE(resource::PoolStructuredDataFromStatus(
                     resource::PoolStatus(resource::PoolErrorCode::kNsQuotaExceeded, "no figures"),
                     "ns")
                     .has_value());
}

// Other 403s keep their auth category and status.
TEST(NsCreateBudgetErrorTest, PlainPermissionDeniedStaysForbidden) {
    httplib::Response res;
    WriteJsonError(res, Status::PermissionDenied("CX_ERR_NS_UNAUTHORIZED"), "req-3");
    EXPECT_EQ(res.status, 403);
    EXPECT_EQ(json::parse(res.body).at("error").at("category"), "auth");
}

}  // namespace
}  // namespace cortrix
