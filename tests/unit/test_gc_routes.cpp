#include <gtest/gtest.h>

#include <sqlite3.h>

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

#include "httplib.h"
#include <nlohmann/json.hpp>

#include "cortrix/auth/api_key_auth.h"
#include "cortrix/auth/auth_context.h"
#include "cortrix/catalog/batch_result.h"
#include "cortrix/catalog/catalog_db.h"
#include "cortrix/catalog/gc/blob_gc_sink.h"
#include "cortrix/catalog/gc/document_gc_sweeper.h"
#include "cortrix/catalog/gc/gc_manager.h"
#include "cortrix/common/data_types.h"
#include "cortrix/config/config.h"
#include "cortrix/resource/namespace_facade.h"
#include "cortrix/server/routes/gc_routes.h"
#include "cortrix/store/cortrix_store.h"

#include "ns_pool_test_helper.h"
#include "support/free_port.h"

// OPEN-2 GC routes: GcStatus contract shape, X-Ops-Confirm gating, restore
// PartialSuccessById, admin (kPermAdmin) gating, maintenance vacuum/reindex.
namespace cortrix {
namespace {

using json = nlohmann::json;
using ::testing::_;
using ::testing::Invoke;

class GcRoutesTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(catalog_.Open(":memory:").ok());
        ASSERT_EQ(sqlite3_exec(catalog_.db(),
            "INSERT INTO tenants(tenant_id, created_at) VALUES('t1', 0);"
            "INSERT INTO units(unit_id, tenant_id, created_at) VALUES('u1','t1',0);",
            nullptr, nullptr, nullptr), SQLITE_OK);
        SeedSoftDeleted("fh1", 256);

        gc_ = std::make_unique<catalog::gc::GcManager>(catalog_.db(), &sink_, cfg_);

        // Document layer: a real F05 pool + a router whose ListNamespaces yields kNs.
        harness_ = std::make_unique<cortrix::test::NsPoolHarness>(
            std::filesystem::temp_directory_path() /
            ("gcroutes_" + std::to_string(reinterpret_cast<uintptr_t>(this))));
        harness_->Admit(kNs);
        ON_CALL(router_, ListNamespaces(_))
            .WillByDefault(Invoke([](const catalog::ListNamespacesOptions&) {
                catalog::BatchResult<std::string> r;
                r.results = {kNs};
                return cortrix::Result<catalog::BatchResult<std::string>>(r);
            }));
        sweeper_ = std::make_unique<catalog::gc::DocumentGcSweeper>(
            &router_, &harness_->ipool(), cfg_);

        auth_ = std::make_unique<ApiKeyAuth>();
        admin_key_ = "gc-admin-key";
        ApiKeyConfig admin_kc;
        admin_kc.key_hash = ApiKeyAuth::HashKey(admin_key_);
        admin_kc.tenant_id = "admin-user";
        admin_kc.permissions = kPermRead | kPermWrite | kPermAdmin;

        user_key_ = "gc-user-key";
        ApiKeyConfig user_kc;
        user_kc.key_hash = ApiKeyAuth::HashKey(user_key_);
        user_kc.tenant_id = "alice";
        user_kc.permissions = kPermRead | kPermWrite;  // no admin
        auth_->LoadKeys({admin_kc, user_kc});

        server_ = std::make_unique<httplib::Server>();
        RegisterGcRoutes(*server_, *gc_, *sweeper_, *auth_);
        port_ = cortrix::test::PickFreePort();
        server_thread_ = std::thread([this] { server_->listen("127.0.0.1", port_); });
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    void TearDown() override {
        if (server_) server_->stop();
        if (server_thread_.joinable()) server_thread_.join();
    }

    void SeedSoftDeleted(const std::string& fh, int64_t size) {
        sqlite3_stmt* stmt = nullptr;
        const char* sql =
            "INSERT INTO file_locations (file_hash, unit_id, ns_id, tenant_id, size_bytes, "
            "blob_uri, ref_count, first_seen_at, status, deleted_at, created_at) "
            "VALUES (?, 'u1','ns1','t1', ?, 'x/y', 0, 0, 'deleted', 1000, 0)";
        ASSERT_EQ(sqlite3_prepare_v2(catalog_.db(), sql, -1, &stmt, nullptr), SQLITE_OK);
        sqlite3_bind_text(stmt, 1, fh.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 2, size);
        ASSERT_EQ(sqlite3_step(stmt), SQLITE_DONE);
        sqlite3_finalize(stmt);
    }

    httplib::Headers Admin() { return {{"Authorization", "Bearer " + admin_key_}}; }
    httplib::Headers AdminConfirm() {
        return {{"Authorization", "Bearer " + admin_key_}, {"X-Ops-Confirm", "true"}};
    }
    httplib::Headers User() { return {{"Authorization", "Bearer " + user_key_}}; }

    // Now in ms: restores are refused for rows deleted longer ago than the window.
    static int64_t NowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }

    // Seed a soft-deleted doc in the pool (for the restore test).
    void SeedSoftDeletedDoc(const std::string& doc_id, int64_t deleted_at_ms = NowMs()) {
        cortrix::resource::NamespaceFacade facade(harness_->ipool(), kNs);
        ASSERT_TRUE(facade.Acquire().ok());
        CortrixDoc doc;
        doc.doc_id = doc_id;
        doc.source_type = "upload";
        doc.source_path = doc_id + ".txt";
        doc.status = DocStatus::kReady;
        ASSERT_EQ(facade.store().doc_create(doc), 0);
        ASSERT_EQ(facade.store().doc_soft_delete(doc_id, deleted_at_ms), 0);
    }

    static constexpr const char* kNs = "sales";
    catalog::gc::NullBlobGcSink sink_;
    catalog::CatalogDb catalog_;
    GcConfig cfg_;
    std::unique_ptr<catalog::gc::GcManager> gc_;
    std::unique_ptr<cortrix::test::NsPoolHarness> harness_;
    ::testing::NiceMock<cortrix::test::MockNSRouter> router_;
    std::unique_ptr<catalog::gc::DocumentGcSweeper> sweeper_;
    std::unique_ptr<ApiKeyAuth> auth_;
    std::unique_ptr<httplib::Server> server_;
    std::thread server_thread_;
    int port_ = 0;
    std::string admin_key_;
    std::string user_key_;
};

TEST_F(GcRoutesTest, StatusReturnsGcStatusShape) {
    // soft_deleted_count comes from the document layer (the sweeper); seed one
    // soft-deleted doc. reclaimable_bytes comes from the catalog layer (256, seeded).
    SeedSoftDeletedDoc("docS");
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Get("/api/v1/gc/status", Admin());
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    auto body = json::parse(res->body);
    EXPECT_EQ(body["status"], "idle");
    EXPECT_EQ(body["soft_deleted_count"], 1);
    EXPECT_EQ(body["reclaimable_bytes"], 256);
    ASSERT_TRUE(body.contains("last_gc_at"));
    EXPECT_TRUE(body["last_gc_at"].is_null());
}

TEST_F(GcRoutesTest, StatusForbiddenForNonAdmin) {
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Get("/api/v1/gc/status", User());
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 403) << res->body;
}

TEST_F(GcRoutesTest, RunRequiresOpsConfirm) {
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Post("/api/v1/gc/run", Admin(), "", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400) << res->body;
    auto body = json::parse(res->body);
    EXPECT_EQ(body["error"]["code"], "CX_ERR_OPS_CONFIRM_REQUIRED");
}

TEST_F(GcRoutesTest, RunWithConfirmReturns202GcStatus) {
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Post("/api/v1/gc/run", AdminConfirm(), "", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 202) << res->body;
    auto body = json::parse(res->body);
    ASSERT_TRUE(body.contains("status"));
    // After a sweep last_gc_at is populated.
    EXPECT_FALSE(body["last_gc_at"].is_null());
}

TEST_F(GcRoutesTest, PurgeRequiresOpsConfirm) {
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Post("/api/v1/gc/purge", Admin(), "", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400);
}

TEST_F(GcRoutesTest, RestoreReturnsPartialSuccessShape) {
    // Seed a soft-deleted doc in the pool so restore has a target (the route now
    // delegates to the document sweeper, not the catalog GcManager).
    SeedSoftDeletedDoc("docA");

    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Post("/api/v1/gc/restore", Admin(),
                        R"({"document_ids":["docA","ghost"]})", "application/json");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    auto body = json::parse(res->body);
    ASSERT_TRUE(body.contains("succeeded"));
    ASSERT_TRUE(body.contains("failed"));
    ASSERT_TRUE(body.contains("coverage_ratio"));
    EXPECT_EQ(body["succeeded"].size(), 1u);
    EXPECT_EQ(body["succeeded"][0]["id"], "docA");
    EXPECT_EQ(body["failed"].size(), 1u);
    EXPECT_EQ(body["failed"][0]["id"], "ghost");
    EXPECT_EQ(body["failed"][0]["error_code"], "CX_ERR_GC_DOC_NOT_FOUND");
}

TEST_F(GcRoutesTest, VacuumAndReindexAccepted) {
    httplib::Client cli("127.0.0.1", port_);
    auto v = cli.Post("/api/v1/maintenance/vacuum", Admin(), "", "application/json");
    ASSERT_TRUE(v);
    EXPECT_EQ(v->status, 202) << v->body;

    auto r = cli.Post("/api/v1/maintenance/reindex", Admin(), "{}", "application/json");
    ASSERT_TRUE(r);
    EXPECT_EQ(r->status, 202) << r->body;
}

TEST_F(GcRoutesTest, MaintenanceForbiddenForNonAdmin) {
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Post("/api/v1/maintenance/vacuum", User(), "", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 403);
}

// A read-write key that tries to restore is told who can, not only what it lacks.
TEST_F(GcRoutesTest, RestoreForbiddenForNonAdminSaysWhoCanRestore) {
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Post("/api/v1/gc/restore", User(), R"({"document_ids":["docA"]})",
                        "application/json");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 403) << res->body;
    auto body = json::parse(res->body);
    const std::string msg = body["error"]["message"].get<std::string>();
    EXPECT_EQ(msg.rfind("ADMIN permission required; ", 0), 0u) << msg;
    EXPECT_NE(msg.find("administrator"), std::string::npos) << msg;
    EXPECT_NE(msg.find("POST /api/v1/gc/restore"), std::string::npos) << msg;
    EXPECT_EQ(body["error"]["category"], "auth");
    EXPECT_FALSE(body["error"]["retryable"].get<bool>());

    // The other admin routes keep the bare message.
    auto status = cli.Get("/api/v1/gc/status", User());
    ASSERT_TRUE(status);
    ASSERT_EQ(status->status, 403);
    EXPECT_EQ(json::parse(status->body)["error"]["message"], "ADMIN permission required");
}


// A document deleted longer ago than the window is refused, permanent, with the
// namespace to add it again in.
TEST_F(GcRoutesTest, RestorePastTheRetentionWindowIsRefused) {
    SeedSoftDeletedDoc("docOld", /*deleted_at_ms=*/1000);
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Post("/api/v1/gc/restore", Admin(), R"({"document_ids":["docOld"]})",
                        "application/json");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    auto body = json::parse(res->body);
    EXPECT_EQ(body["succeeded"].size(), 0u);
    ASSERT_EQ(body["failed"].size(), 1u) << res->body;
    const auto& f = body["failed"][0];
    EXPECT_EQ(f["id"], "docOld");
    EXPECT_EQ(f["error_code"], "CX_ERR_GC_RESTORE_EXPIRED");
    EXPECT_EQ(f["retryable"], false);
    EXPECT_EQ(f["category"], "permanent");
    EXPECT_EQ(f["structured_data"]["namespace"], kNs);
}

// #157: a refused restore says why and carries what an agent needs to act next.
TEST_F(GcRoutesTest, RestoreRefusalsCarryTheirMessageAndDetail) {
    {
        cortrix::resource::NamespaceFacade facade(harness_->ipool(), kNs);
        ASSERT_TRUE(facade.Acquire().ok());
        CortrixDoc v1;
        v1.doc_id = "upload-v1";
        v1.source_type = "http_upload";
        v1.source_path = "r.txt";
        v1.status = DocStatus::kReady;
        ASSERT_EQ(facade.store().doc_create(v1), 0);
        ASSERT_EQ(facade.store().doc_soft_delete("upload-v1", NowMs()), 0);
        CortrixDoc v2 = v1;
        v2.doc_id = "upload-v2";
        ASSERT_EQ(facade.store().doc_create(v2), 0);  // live
        CortrixDoc pending;
        pending.doc_id = "pending-file";
        pending.source_type = "file";
        pending.source_path = "p.txt";
        pending.status = DocStatus::kPending;
        ASSERT_EQ(facade.store().doc_create(pending), 0);
        ASSERT_EQ(facade.store().doc_soft_delete("pending-file", NowMs()), 0);
    }

    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Post("/api/v1/gc/restore", Admin(),
                        R"({"document_ids":["upload-v1","pending-file","ghost"]})",
                        "application/json");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    const auto body = json::parse(res->body);
    ASSERT_EQ(body["failed"].size(), 3u) << res->body;
    const auto entry = [&](const std::string& id) {
        for (const auto& e : body["failed"]) {
            if (e["id"] == id) return e;
        }
        return json();
    };

    const json superseded = entry("upload-v1");
    EXPECT_EQ(superseded["error_code"], "CX_ERR_GC_RESTORE_SUPERSEDED");
    EXPECT_EQ(superseded["message"],
              "another version is live: delete upload-v2 in namespace sales, then restore "
              "upload-v1");
    EXPECT_EQ(superseded["structured_data"]["live_doc_id"], "upload-v2");
    EXPECT_EQ(superseded["structured_data"]["namespace"], "sales");
    EXPECT_EQ(superseded["retryable"], false);
    EXPECT_EQ(superseded["category"], "permanent");

    const json incomplete = entry("pending-file");
    EXPECT_EQ(incomplete["error_code"], "CX_ERR_GC_RESTORE_INCOMPLETE");
    EXPECT_FALSE(incomplete["message"].get<std::string>().empty());
    EXPECT_EQ(incomplete["structured_data"]["namespace"], "sales");
    EXPECT_FALSE(incomplete["structured_data"].contains("live_doc_id"));

    const json missing = entry("ghost");
    EXPECT_EQ(missing["error_code"], "CX_ERR_GC_DOC_NOT_FOUND");
    EXPECT_EQ(missing["message"], "no deleted document with this id");
    EXPECT_FALSE(missing.contains("structured_data"));
}

// A store created before documents recorded the deleted status: deleting through the
// facade (what the delete routes do) succeeds, and the restore route still restores.
TEST_F(GcRoutesTest, StoreWithoutTheRecordedStatusDeletesAndRestores) {
    {
        cortrix::resource::NamespaceFacade facade(harness_->ipool(), kNs);
        ASSERT_TRUE(facade.Acquire().ok());
        char* err = nullptr;
        ASSERT_EQ(sqlite3_exec(facade.store().db_handle(),
                               "ALTER TABLE documents DROP COLUMN deleted_from_status",
                               nullptr, nullptr, &err),
                  SQLITE_OK)
            << (err ? err : "");
        sqlite3_free(err);
    }
    {
        cortrix::resource::NamespaceFacade facade(harness_->ipool(), kNs);
        ASSERT_TRUE(facade.Acquire().ok());
        CortrixDoc doc;
        doc.doc_id = "old-shape";
        doc.source_type = "http_upload";
        doc.source_path = "o.txt";
        doc.status = DocStatus::kPending;
        ASSERT_EQ(facade.store().doc_create(doc), 0);
        EXPECT_EQ(facade.store().doc_soft_delete("old-shape", NowMs()), 0);  // the route's 204
    }
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Post("/api/v1/gc/restore", Admin(), R"({"document_ids":["old-shape"]})",
                        "application/json");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    const auto body = json::parse(res->body);
    ASSERT_EQ(body["succeeded"].size(), 1u) << res->body;  // no recorded status to refuse on
    EXPECT_EQ(body["succeeded"][0]["id"], "old-shape");
}

}  // namespace
}  // namespace cortrix
