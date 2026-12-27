// Full-surface coverage top-up for the flat (design-surface) /documents family +
// /watch aliases + the /namespaces/{id}/reload admin route
// (src/server/routes/flat_document_routes.cpp). The pre-existing
// test_flat_document_routes.cpp drives the happy paths and a handful of validation
// arms; this file targets the branches gcov still reports uncovered (SERVER_WAVE_GAPS):
//
//   * DocStatusToSpec switch arms (processing->parsing, ready, error->failed,
//     stale->pending, default->failed) via list/get over seeded docs in each status,
//   * RequireNamespaceParam empty-?namespace= arm (distinct from missing-param),
//   * POST /documents body-validation arms (invalid JSON / non-object / missing
//     content) and the two service-error arms (per-doc submit failure -> 400 from
//     meta.failed[0]; batch-level envelope rejection -> propagated status),
//   * GET/DELETE /documents/{id} namespace-not-found + doc-not-found arms,
//   * list limit/offset query parsing,
//   * /watch invalid-JSON / missing-path / empty-string-targets / recursive arms,
//   * POST /namespaces/{id}/reload happy path (admin recovery).
//
// Harness: an in-process loopback httplib::Server + RegisterFlatDocumentRoutes /
// RegisterWatchAliasRoutes over a real F05 NsPoolHarness, a real UploadHandler, a
// real BatchSubmitService (over a selectable stub submitter), and a real
// DocumentTaskHandler. Suite/fixture names are module-prefixed (FlatDocRoutesFull)
// for global gtest uniqueness. Deterministic: 127.0.0.1 only, no LLM/network/model.
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <thread>

#include "httplib.h"
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "cortrix/async/document_task_handler.h"
#include "cortrix/store/f09_schema_provider.h"
#include "cortrix/async/task_manager.h"
#include "cortrix/async/task_scheduler.h"
#include "cortrix/auth/api_key_auth.h"
#include "cortrix/auth/auth_middleware.h"
#include "cortrix/common/data_types.h"
#include "cortrix/common/in_memory_global_config.h"
#include "cortrix/config/config.h"
#include "cortrix/connector/dir_watcher_registry.h"
#include "cortrix/resource/namespace_facade.h"
#include "cortrix/server/batch_submit_service.h"
#include "cortrix/server/i_task_submitter.h"
#include "cortrix/server/routes/connector_routes.h"
#include "cortrix/server/routes/flat_document_routes.h"
#include "cortrix/spc/spc_manager.h"
#include "cortrix/store/cortrix_store.h"
#include "cortrix/upload/upload_handler.h"

#include "ns_pool_test_helper.h"
#include "support/free_port.h"

namespace cortrix {
namespace {

namespace fs = std::filesystem;
using json = nlohmann::json;
using server::BatchSubmitService;
using server::ITaskSubmitter;

// A submitter whose behavior is switchable: by default every doc submits OK with a
// deterministic task id (the happy/202 path); flip fail_=true and every doc submit
// returns a CX_ERR Status so the POST /documents per-doc failure arm (meta.failed[0]
// -> 400) is reached.
class FlexSubmitter : public ITaskSubmitter {
public:
    Result<async::TaskInfo> Submit(const async::SubmitRequest& req) override {
        if (fail_) {
            return Result<async::TaskInfo>(
                Status(StatusCode::kInvalidArgument,
                       "CX_ERR_INVALID_CONTENT: submission rejected"));
        }
        async::TaskInfo t;
        t.task_id = "task_" + req.doc_id;
        t.doc_id = req.doc_id;
        return t;
    }
    bool fail_ = false;
};

class FlatStubSPC : public SPCManager {
public:
    FlatStubSPC() : SPCManager() {}
    Status Submit(std::shared_ptr<SPCTask>) override { return Status::Ok(); }
    int CancelQueuedVersions(const std::string&, const std::string&,
                             const std::string&) override {
        return 0;
    }
    void Start() override {}
    void Stop() override {}
    size_t QueueSize() const override { return 0; }
    SPCStage GetTaskStage(int64_t) const override { return SPCStage::kQueued; }
};

class FlatDocRoutesFull : public ::testing::Test {
protected:
    void SetUp() override {
        temp_dir_ = fs::temp_directory_path() /
                    ("cortrix_flatfull_" + std::to_string(::getpid()));
        fs::create_directories(temp_dir_);

        config_.upload.max_file_size = 100 * 1024 * 1024;
        config_.upload.large_file_threshold = 100 * 1024 * 1024;

        harness_ = std::make_unique<cortrix::test::NsPoolHarness>(temp_dir_ / "pool");
        ASSERT_TRUE(harness_->Admit("default").ok());

        auth_ = std::make_unique<ApiKeyAuth>();
        write_key_ = "flatfull-write-key";
        read_key_ = "flatfull-read-key";
        ApiKeyConfig wk;
        wk.key_hash = ApiKeyAuth::HashKey(write_key_);
        wk.tenant_id = "t-write";
        wk.permissions = kPermRead | kPermWrite | kPermAdmin;
        ApiKeyConfig rk;
        rk.key_hash = ApiKeyAuth::HashKey(read_key_);
        rk.tenant_id = "t-read";
        rk.permissions = kPermRead;
        auth_->LoadKeys({wk, rk});

        spc_ = std::make_unique<FlatStubSPC>();
        handler_ = std::make_unique<UploadHandler>(config_.upload, *spc_);

        submitter_ = std::make_unique<FlexSubmitter>();
        batch_service_ = std::make_unique<BatchSubmitService>(submitter_.get());

        ASSERT_TRUE(task_mgr_.Init(":memory:").ok());
        scheduler_ = std::make_unique<async::TaskScheduler>(&task_mgr_, &cfg_);
        task_handler_ = std::make_unique<async::DocumentTaskHandler>(
            scheduler_.get(), &task_mgr_, /*pool=*/nullptr, &cfg_);

        connector_state_.data_dir = (temp_dir_ / "connector").string();
        fs::create_directories(connector_state_.data_dir);
        watch_dir_ = temp_dir_ / "watched";
        fs::create_directories(watch_dir_);

        using ::testing::_;
        using ::testing::Return;
        ON_CALL(ns_router_, CreateNamespace(_)).WillByDefault(Return(Status::Ok()));

        port_ = cortrix::test::PickFreePort();
        server_ = std::make_unique<httplib::Server>();
        RegisterFlatDocumentRoutes(*server_, harness_->ipool(), *handler_,
                                   *batch_service_, *task_handler_, *auth_);
        RegisterWatchAliasRoutes(*server_, connector_state_, harness_->ipool(),
                                 ns_router_, *spc_, *auth_);
        server_thread_ = std::thread([this]() { server_->listen("127.0.0.1", port_); });

        httplib::Client probe("127.0.0.1", port_);
        for (int i = 0; i < 50; ++i) {
            auto r = probe.Get("/api/v1/watch", ReadHeaders());
            if (r) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    void TearDown() override {
        if (server_) server_->stop();
        if (server_thread_.joinable()) server_thread_.join();
        std::error_code ec;
        fs::remove_all(temp_dir_, ec);
    }

    httplib::Headers WriteHeaders() { return {{"Authorization", "Bearer " + write_key_}}; }
    httplib::Headers ReadHeaders() { return {{"Authorization", "Bearer " + read_key_}}; }

    // Seed a document row directly into the per-NS store with a chosen lifecycle
    // status (doc_create mints the ULID + binds status), so the list/get reshaping
    // hits each DocStatusToSpec switch arm. Returns the minted doc_id.
    std::string SeedDoc(const std::string& ns, DocStatus status,
                        const std::string& source_path,
                        const std::string& metadata_json = "") {
        resource::NamespaceFacade facade(harness_->ipool(), ns);
        EXPECT_TRUE(facade.Acquire().ok());
        CortrixDoc doc;
        doc.source_type = "http_upload";
        doc.source_path = source_path;
        doc.content_hash = "h_" + source_path;
        doc.status = status;
        doc.metadata_json = metadata_json;
        EXPECT_EQ(facade.store().doc_create(doc), 0);
        return doc.doc_id;
    }

    // A ready document with a caller title already stored on its row.
    std::string SeedTitled(const std::string& source_path, const std::string& title) {
        resource::NamespaceFacade facade(harness_->ipool(), "default");
        EXPECT_TRUE(facade.Acquire().ok());
        CortrixDoc doc;
        doc.source_type = "http_upload";
        doc.source_path = source_path;
        doc.content_hash = "h_" + source_path;
        doc.status = DocStatus::kReady;
        doc.title = title;
        EXPECT_EQ(facade.store().doc_create(doc), 0);
        return doc.doc_id;
    }

    // A document-summary block (block_type 17) for a seeded document.
    void AddSummaryBlock(const std::string& doc_id, uint64_t block_id,
                         const std::string& text, const std::string& metadata_json) {
        resource::NamespaceFacade facade(harness_->ipool(), "default");
        EXPECT_TRUE(facade.Acquire().ok());
        CortrixBlock b;
        b.block_id = block_id;
        b.doc_id = doc_id;
        b.chunk_index = 0;
        b.block_type = 17;
        b.data = {0};
        b.content_text = text;
        b.metadata_json = metadata_json;
        EXPECT_EQ(facade.store().block_insert(b), 0);
    }

    json ListJson(const std::string& query = "") {
        httplib::Client cli("127.0.0.1", port_);
        auto res = cli.Get("/api/v1/documents?namespace=default" + query, ReadHeaders());
        EXPECT_TRUE(res);
        if (!res || res->status != 200) return json::object();
        return json::parse(res->body);
    }

    json ListedByName(const json& list, const std::string& filename) {
        for (const auto& d : list["documents"]) {
            if (d["filename"] == filename) return d;
        }
        return json();
    }

    CortrixConfig config_;
    fs::path temp_dir_;
    std::unique_ptr<cortrix::test::NsPoolHarness> harness_;
    std::unique_ptr<ApiKeyAuth> auth_;
    std::unique_ptr<FlatStubSPC> spc_;
    std::unique_ptr<UploadHandler> handler_;
    std::unique_ptr<FlexSubmitter> submitter_;
    std::unique_ptr<BatchSubmitService> batch_service_;
    async::TaskManager task_mgr_;
    InMemoryGlobalConfig cfg_;
    std::unique_ptr<async::TaskScheduler> scheduler_;
    std::unique_ptr<async::DocumentTaskHandler> task_handler_;
    ::testing::NiceMock<cortrix::test::MockNSRouter> ns_router_;
    ConnectorState connector_state_;
    fs::path watch_dir_;
    std::unique_ptr<httplib::Server> server_;
    std::thread server_thread_;
    int port_ = 0;
    std::string write_key_, read_key_;
};

// ---------------------------------------------------------------------------
// DocStatusToSpec switch arms via GET /documents (list) over seeded docs.
// ---------------------------------------------------------------------------

TEST_F(FlatDocRoutesFull, ListReshapesEachLifecycleStatus) {
    SeedDoc("default", DocStatus::kProcessing, "p.txt");  // -> "parsing"
    SeedDoc("default", DocStatus::kReady, "r.txt");       // -> "ready"
    SeedDoc("default", DocStatus::kError, "e.txt");       // -> "failed"
    SeedDoc("default", DocStatus::kStale, "s.txt");       // -> "pending"

    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Get("/api/v1/documents?namespace=default", ReadHeaders());
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    auto j = json::parse(res->body);
    ASSERT_EQ(j["total"], 4);

    // Collect the spec status tokens emitted (order is doc_id-desc, so map by file).
    std::map<std::string, std::string> by_file;
    for (const auto& d : j["documents"]) {
        by_file[d["filename"].get<std::string>()] = d["status"].get<std::string>();
    }
    EXPECT_EQ(by_file["p.txt"], "parsing");
    EXPECT_EQ(by_file["r.txt"], "ready");
    EXPECT_EQ(by_file["e.txt"], "failed");
    EXPECT_EQ(by_file["s.txt"], "pending");
}

// GET /documents/{id} for a kReady doc exercises DocToSpecJson + the ready arm.
TEST_F(FlatDocRoutesFull, GetByIdReadyStatus) {
    std::string id = SeedDoc("default", DocStatus::kReady, "ready_one.txt");
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Get("/api/v1/documents/" + id + "?namespace=default", ReadHeaders());
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    auto j = json::parse(res->body);
    EXPECT_EQ(j["document_id"], id);
    EXPECT_EQ(j["status"], "ready");
}

// ---------------------------------------------------------------------------
// Document.metadata: the stored caller metadata round-trips on get and list;
// a row without metadata (or with a non-object value) reports {}.
// ---------------------------------------------------------------------------

TEST_F(FlatDocRoutesFull, GetByIdReturnsStoredMetadata) {
    std::string id = SeedDoc("default", DocStatus::kReady, "meta_one.txt",
                             R"({"source_sha256":"9f86d081","tags":["spec","v2"],"pages":3})");
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Get("/api/v1/documents/" + id + "?namespace=default", ReadHeaders());
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    auto j = json::parse(res->body);
    ASSERT_TRUE(j.contains("metadata")) << res->body;
    EXPECT_EQ(j["metadata"],
              json::parse(R"({"source_sha256":"9f86d081","tags":["spec","v2"],"pages":3})"));
}

TEST_F(FlatDocRoutesFull, GetByIdMetadataIsEmptyObjectWhenNoneStored) {
    std::string none_id = SeedDoc("default", DocStatus::kReady, "meta_none.txt");
    std::string null_id = SeedDoc("default", DocStatus::kReady, "meta_null.txt", "null");
    httplib::Client cli("127.0.0.1", port_);
    for (const auto& id : {none_id, null_id}) {
        auto res = cli.Get("/api/v1/documents/" + id + "?namespace=default", ReadHeaders());
        ASSERT_TRUE(res);
        ASSERT_EQ(res->status, 200) << res->body;
        auto j = json::parse(res->body);
        ASSERT_TRUE(j.contains("metadata")) << res->body;
        EXPECT_TRUE(j["metadata"].is_object()) << res->body;
        EXPECT_TRUE(j["metadata"].empty()) << res->body;
    }
}

TEST_F(FlatDocRoutesFull, ListReturnsEachDocumentsMetadata) {
    SeedDoc("default", DocStatus::kReady, "list_meta_a.txt", R"({"source_sha256":"aaa"})");
    SeedDoc("default", DocStatus::kReady, "list_meta_b.txt");
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Get("/api/v1/documents?namespace=default", ReadHeaders());
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    auto j = json::parse(res->body);
    ASSERT_EQ(j["documents"].size(), 2u) << res->body;
    std::map<std::string, json> by_name;
    for (const auto& d : j["documents"]) by_name[d["filename"].get<std::string>()] = d["metadata"];
    EXPECT_EQ(by_name["list_meta_a.txt"], json::parse(R"({"source_sha256":"aaa"})"));
    EXPECT_TRUE(by_name["list_meta_b.txt"].is_object());
    EXPECT_TRUE(by_name["list_meta_b.txt"].empty());
}


// ---------------------------------------------------------------------------
// Document.title: the caller's title, or null when there is none (empty, blank, or
// only the file name).
// ---------------------------------------------------------------------------

TEST_F(FlatDocRoutesFull, ListTitleIsCallerTitleTrimmed) {
    SeedTitled("t1.txt", "  Quarterly Plan ");
    auto d = ListedByName(ListJson(), "t1.txt");
    EXPECT_EQ(d["title"], "Quarterly Plan");
}

TEST_F(FlatDocRoutesFull, ListTitleEqualToFilenameIsNull) {
    SeedTitled("same.txt", "same.txt");
    SeedTitled("/data/in/full.txt", "/data/in/full.txt");
    auto list = ListJson();
    EXPECT_TRUE(ListedByName(list, "same.txt")["title"].is_null());
    EXPECT_TRUE(ListedByName(list, "/data/in/full.txt")["title"].is_null());
}

TEST_F(FlatDocRoutesFull, ListTitleEqualToLastSegmentIsNull) {
    SeedTitled("/data/in/leaf.txt", "leaf.txt");
    SeedTitled("C:\\data\\win.txt", "win.txt");
    auto list = ListJson();
    EXPECT_TRUE(ListedByName(list, "/data/in/leaf.txt")["title"].is_null());
    EXPECT_TRUE(ListedByName(list, "C:\\data\\win.txt")["title"].is_null());
}

TEST_F(FlatDocRoutesFull, ListTitleComparisonIsCaseSensitive) {
    SeedTitled("Case.txt", "case.txt");
    EXPECT_EQ(ListedByName(ListJson(), "Case.txt")["title"], "case.txt");
}

TEST_F(FlatDocRoutesFull, ListTitleEmptyOrBlankIsNull) {
    SeedTitled("empty.txt", "");
    SeedTitled("blank.txt", "   \t ");
    auto list = ListJson();
    ASSERT_TRUE(ListedByName(list, "empty.txt").contains("title"));
    EXPECT_TRUE(ListedByName(list, "empty.txt")["title"].is_null());
    EXPECT_TRUE(ListedByName(list, "blank.txt")["title"].is_null());
}

TEST_F(FlatDocRoutesFull, ListTitleWithInvalidUtf8IsReplacedNotFatal) {
    SeedTitled("bad.txt", "a\xb1\xea" "b");
    SeedTitled("good.txt", "caf\xc3\xa9");
    auto list = ListJson();
    EXPECT_EQ(ListedByName(list, "bad.txt")["title"], "a\xEF\xBF\xBD\xEF\xBF\xBD" "b");
    EXPECT_EQ(ListedByName(list, "good.txt")["title"], "caf\xc3\xa9");
}

TEST_F(FlatDocRoutesFull, GetByIdCarriesTitle) {
    std::string id = SeedTitled("g.txt", "Got Title");
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Get("/api/v1/documents/" + id + "?namespace=default", ReadHeaders());
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    EXPECT_EQ(json::parse(res->body)["title"], "Got Title");
}

// ---------------------------------------------------------------------------
// include_summary: off by default, summaries of the page's documents when on.
// ---------------------------------------------------------------------------

TEST_F(FlatDocRoutesFull, ListWithoutIncludeSummaryHasNoSummaryKeys) {
    std::string id = SeedTitled("s1.txt", "T");
    AddSummaryBlock(id, 101, "A summary.", R"({"status":"generated","one_liner":"One","keywords":["a"]})");
    for (const std::string q : {"", "&include_summary=false", "&include_summary=0"}) {
        auto d = ListedByName(ListJson(q), "s1.txt");
        EXPECT_FALSE(d.contains("one_liner")) << q;
        EXPECT_FALSE(d.contains("summary_text")) << q;
        EXPECT_FALSE(d.contains("keywords")) << q;
        EXPECT_EQ(d["title"], "T") << q;
    }
}

TEST_F(FlatDocRoutesFull, ListWithIncludeSummaryCarriesTheSummary) {
    std::string id = SeedTitled("s2.txt", "T");
    AddSummaryBlock(id, 102, "A summary.",
                    R"({"status":"generated","one_liner":"One line","keywords":["alpha","beta"]})");
    for (const std::string q : {"&include_summary=true", "&include_summary=1"}) {
        auto d = ListedByName(ListJson(q), "s2.txt");
        EXPECT_EQ(d["one_liner"], "One line") << q;
        EXPECT_EQ(d["summary_text"], "A summary.") << q;
        EXPECT_EQ(d["keywords"], json::parse(R"(["alpha","beta"])")) << q;
    }
}

TEST_F(FlatDocRoutesFull, ListIncludeSummaryRejectsOtherValues) {
    httplib::Client cli("127.0.0.1", port_);
    for (const std::string v : {"yes", "TRUE", "2", ""}) {
        auto res = cli.Get("/api/v1/documents?namespace=default&include_summary=" + v,
                           ReadHeaders());
        ASSERT_TRUE(res) << v;
        EXPECT_EQ(res->status, 400) << v << " " << res->body;
        EXPECT_NE(res->body.find("include_summary"), std::string::npos) << res->body;
    }
}

TEST_F(FlatDocRoutesFull, ListIncludeSummaryWithoutSummaryBlockGivesNulls) {
    SeedTitled("nosum.txt", "T");
    auto d = ListedByName(ListJson("&include_summary=true"), "nosum.txt");
    ASSERT_TRUE(d.contains("one_liner"));
    EXPECT_TRUE(d["one_liner"].is_null());
    EXPECT_TRUE(d["summary_text"].is_null());
    EXPECT_EQ(d["keywords"], json::array());
}

TEST_F(FlatDocRoutesFull, ListIncludeSummaryPicksTheHighestBlockIdOfTwoBlocks) {
    std::string id = SeedTitled("two.txt", "T");
    AddSummaryBlock(id, 201, "Old summary.", R"({"status":"generated","one_liner":"old","keywords":["o"]})");
    AddSummaryBlock(id, 202, "New summary.", R"({"status":"generated","one_liner":"new","keywords":["n"]})");
    auto d = ListedByName(ListJson("&include_summary=true"), "two.txt");
    EXPECT_EQ(d["summary_text"], "New summary.");
    EXPECT_EQ(d["one_liner"], "new");
    EXPECT_EQ(d["keywords"], json::parse(R"(["n"])"));
}

TEST_F(FlatDocRoutesFull, ListIncludeSummarySkipsBlocksThatAreNotGenerated) {
    std::string id = SeedTitled("pend.txt", "T");
    AddSummaryBlock(id, 301, "Good.", R"({"status":"generated","one_liner":"good"})");
    AddSummaryBlock(id, 302, "", R"({"status":"pending"})");
    auto d = ListedByName(ListJson("&include_summary=true"), "pend.txt");
    EXPECT_EQ(d["summary_text"], "Good.");
    EXPECT_EQ(d["one_liner"], "good");
}

TEST_F(FlatDocRoutesFull, ListIncludeSummaryWithUnparseableMetadataKeepsTheText) {
    std::string id = SeedTitled("bad.txt", "T");
    AddSummaryBlock(id, 401, "Text survives.", "{not json");
    auto d = ListedByName(ListJson("&include_summary=true"), "bad.txt");
    EXPECT_EQ(d["summary_text"], "Text survives.");
    EXPECT_TRUE(d["one_liner"].is_null());
    EXPECT_EQ(d["keywords"], json::array());
}

// A failed summary read is an error, not a silently empty summary.
TEST_F(FlatDocRoutesFull, ListIncludeSummaryStoreFailureIs500) {
    SeedTitled("fail.txt", "T");
    {
        resource::NamespaceFacade facade(harness_->ipool(), "default");
        ASSERT_TRUE(facade.Acquire().ok());
        char* err = nullptr;
        ASSERT_EQ(sqlite3_exec(facade.store().db_handle(),
                               "ALTER TABLE blocks RENAME TO blocks_moved", nullptr, nullptr, &err),
                  SQLITE_OK) << (err ? err : "");
        sqlite3_free(err);
    }
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Get("/api/v1/documents?namespace=default&include_summary=true", ReadHeaders());
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 500) << res->body;
    auto plain = cli.Get("/api/v1/documents?namespace=default", ReadHeaders());
    ASSERT_TRUE(plain);
    EXPECT_EQ(plain->status, 200) << "the plain list does not read summaries";
}

TEST_F(FlatDocRoutesFull, ListIncludeSummaryReadsOnlyThePage) {
    std::string a = SeedTitled("pg_a.txt", "A");
    std::string b = SeedTitled("pg_b.txt", "B");
    AddSummaryBlock(a, 501, "Sum A.", R"({"status":"generated"})");
    AddSummaryBlock(b, 502, "Sum B.", R"({"status":"generated"})");
    auto page = ListJson("&include_summary=true&limit=1");
    ASSERT_EQ(page["documents"].size(), 1u);
    EXPECT_EQ(page["total"], 2);
    const std::string expected = page["documents"][0]["filename"] == "pg_b.txt" ? "Sum B." : "Sum A.";
    EXPECT_EQ(page["documents"][0]["summary_text"], expected);
}

// ---------------------------------------------------------------------------
// RequireNamespaceParam empty-?namespace= arm (distinct from missing-param).
// ---------------------------------------------------------------------------

TEST_F(FlatDocRoutesFull, ListEmptyNamespaceParam400) {
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Get("/api/v1/documents?namespace=", ReadHeaders());
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 400) << res->body;
    auto j = json::parse(res->body);
    EXPECT_EQ(j["error"]["code"], "CX_ERR_MISSING_PARAM");
    EXPECT_EQ(j["error"]["structured_data"]["missing_param"], "namespace");
}

TEST_F(FlatDocRoutesFull, GetByIdEmptyNamespaceParam400) {
    std::string id = SeedDoc("default", DocStatus::kReady, "x.txt");
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Get("/api/v1/documents/" + id + "?namespace=", ReadHeaders());
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400) << res->body;
}

// ---------------------------------------------------------------------------
// POST /documents body-validation arms.
// ---------------------------------------------------------------------------

TEST_F(FlatDocRoutesFull, PostInvalidJson400) {
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Post("/api/v1/documents", WriteHeaders(), "{not json", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400) << res->body;
}

TEST_F(FlatDocRoutesFull, PostNonObjectBody400) {
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Post("/api/v1/documents", WriteHeaders(), "[1,2,3]", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400) << res->body;
}

TEST_F(FlatDocRoutesFull, PostMissingContent400) {
    httplib::Client cli("127.0.0.1", port_);
    json body = {{"namespace", "default"}};  // no content
    auto res = cli.Post("/api/v1/documents", WriteHeaders(), body.dump(), "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400) << res->body;
}

// ---------------------------------------------------------------------------
// POST /documents service-error arm: per-doc submit failure -> meta.failed[0] -> 400.
// ---------------------------------------------------------------------------

TEST_F(FlatDocRoutesFull, PostPerDocSubmitFailure400) {
    submitter_->fail_ = true;  // every submit returns a CX_ERR Status
    httplib::Client cli("127.0.0.1", port_);
    json body = {{"namespace", "default"}, {"content", "boom"}, {"filename", "f.txt"}};
    auto res = cli.Post("/api/v1/documents", WriteHeaders(), body.dump(), "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400) << res->body;
    // The propagated failure descriptor carries the agent-friendly error envelope
    // (GEN-Agent failure item): a machine-readable error_code, not a free "error".
    auto j = json::parse(res->body);
    EXPECT_TRUE(j.contains("error_code")) << res->body;
    EXPECT_EQ(j.value("error_code", ""), "CX_ERR_INVALID_CONTENT") << res->body;
}

// ---------------------------------------------------------------------------
// GET /documents/{id} + DELETE /documents/{id} not-found arms.
// ---------------------------------------------------------------------------

TEST_F(FlatDocRoutesFull, GetByIdNamespaceNotFound404) {
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Get("/api/v1/documents/any-id?namespace=ghost-ns", ReadHeaders());
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 404) << res->body;
}

TEST_F(FlatDocRoutesFull, GetByIdDocNotFound) {
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Get("/api/v1/documents/no-such-doc?namespace=default", ReadHeaders());
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 404) << res->body;
}

TEST_F(FlatDocRoutesFull, DeleteByIdNamespaceNotFound404) {
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Delete("/api/v1/documents/any-id?namespace=ghost-ns", WriteHeaders());
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 404) << res->body;
}

TEST_F(FlatDocRoutesFull, DeleteByIdDocNotFound) {
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Delete("/api/v1/documents/no-such-doc?namespace=default", WriteHeaders());
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 404) << res->body;
}

// DELETE a seeded ready doc soft-deletes (204), then GET is 404 (kDeleted arm).
TEST_F(FlatDocRoutesFull, DeleteSeededDocThen404) {
    std::string id = SeedDoc("default", DocStatus::kReady, "del.txt");
    httplib::Client cli("127.0.0.1", port_);
    auto del = cli.Delete("/api/v1/documents/" + id + "?namespace=default", WriteHeaders());
    ASSERT_TRUE(del);
    EXPECT_EQ(del->status, 204) << del->body;
    auto get = cli.Get("/api/v1/documents/" + id + "?namespace=default", ReadHeaders());
    ASSERT_TRUE(get);
    EXPECT_EQ(get->status, 404);
}

// ---------------------------------------------------------------------------
// GET /documents list limit/offset query parsing.
// ---------------------------------------------------------------------------

TEST_F(FlatDocRoutesFull, ListWithLimitAndOffset) {
    for (int i = 0; i < 3; ++i) SeedDoc("default", DocStatus::kReady,
                                        "lo_" + std::to_string(i) + ".txt");
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Get("/api/v1/documents?namespace=default&limit=1&offset=1", ReadHeaders());
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    auto j = json::parse(res->body);
    EXPECT_EQ(j["total"], 3);
    EXPECT_EQ(j["documents"].size(), 1u);
}

// ---------------------------------------------------------------------------
// /watch validation arms (invalid JSON / missing path / empty-string targets /
// recursive flag) + DELETE unknown id.
// ---------------------------------------------------------------------------

TEST_F(FlatDocRoutesFull, WatchAddInvalidJson400) {
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Post("/api/v1/watch", WriteHeaders(), "{bad", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400) << res->body;
}

TEST_F(FlatDocRoutesFull, WatchAddMissingPath400) {
    httplib::Client cli("127.0.0.1", port_);
    json body = {{"target_namespaces", json::array({"default"})}};
    auto res = cli.Post("/api/v1/watch", WriteHeaders(), body.dump(), "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400) << res->body;
}

TEST_F(FlatDocRoutesFull, WatchAddAllEmptyTargets400) {
    httplib::Client cli("127.0.0.1", port_);
    // target_namespaces is a non-empty array, but all entries are empty strings, so
    // after the per-element filter the resulting list is empty -> the second arm.
    json body = {{"path", watch_dir_.string()},
                 {"target_namespaces", json::array({"", ""})}};
    auto res = cli.Post("/api/v1/watch", WriteHeaders(), body.dump(), "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400) << res->body;
}

TEST_F(FlatDocRoutesFull, WatchAddRecursiveFalse201) {
    httplib::Client cli("127.0.0.1", port_);
    json body = {{"path", watch_dir_.string()},
                 {"target_namespaces", json::array({"default"})},
                 {"recursive", false}};
    auto res = cli.Post("/api/v1/watch", WriteHeaders(), body.dump(), "application/json");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 201) << res->body;
    auto j = json::parse(res->body);
    EXPECT_EQ(j["recursive"], false);
}

TEST_F(FlatDocRoutesFull, WatchDeleteUnknownId404) {
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Delete("/api/v1/watch/no-such-watch-id", WriteHeaders());
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 404) << res->body;
}

// ---------------------------------------------------------------------------
// POST /namespaces/{id}/reload — admin recovery happy path.
// ---------------------------------------------------------------------------

TEST_F(FlatDocRoutesFull, ReloadNamespaceHappyPath) {
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Post("/api/v1/namespaces/default/reload", WriteHeaders(), "", "application/json");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    auto j = json::parse(res->body);
    EXPECT_EQ(j["namespace_id"], "default");
    EXPECT_EQ(j["status"], "reloaded");
}

// A store.db written by a newer binary: the reload is refused with the schema
// mismatch code and the versions in structured_data, and is not retryable.
TEST_F(FlatDocRoutesFull, ReloadNamespaceNewerSchemaReturnsStructuredMismatch) {
    // The harness lays the unit out as <data_root>/<ns>-u/store.db. Mark the
    // per-Unit framework feature (F09) as six versions ahead of this binary.
    const int supported = cortrix::store::F09SchemaProvider().CurrentVersion();
    const int newer = supported + 6;
    const std::string db_path =
        (harness_->data_root() / "default-u" / "store.db").string();
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(db_path.c_str(), &db), SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    const std::string sql = "UPDATE schema_version SET version = " +
                            std::to_string(newer) + " WHERE feature = 'F09'";
    const int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr);
    const int changed = sqlite3_changes(db);
    sqlite3_close(db);
    ASSERT_EQ(rc, SQLITE_OK);
    ASSERT_EQ(changed, 1);

    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Post("/api/v1/namespaces/default/reload", WriteHeaders(), "", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 422) << res->body;
    auto e = json::parse(res->body)["error"];
    EXPECT_EQ(e["code"], "CX_ERR_SCHEMA_VERSION_MISMATCH");
    EXPECT_EQ(e["category"], "permanent");
    EXPECT_EQ(e["retryable"], false);
    const std::string message = e["message"].get<std::string>();
    EXPECT_EQ(message.rfind("CX_ERR_SCHEMA_VERSION_MISMATCH: ", 0), 0u) << message;
    const auto& data = e["structured_data"];
    EXPECT_EQ(data["feature_name"], "F09");
    EXPECT_EQ(data["expected_version"], supported);
    EXPECT_EQ(data["current_version"], newer);
    EXPECT_EQ(data["action_required"],
              "Use a binary at least as new as the data, or restore the data "
              "directory from a backup taken before the upgrade.");
}

TEST_F(FlatDocRoutesFull, ReloadNamespaceNonAdmin403) {
    httplib::Client cli("127.0.0.1", port_);
    auto res = cli.Post("/api/v1/namespaces/default/reload", ReadHeaders(), "", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 403) << res->body;
}

// ---------------------------------------------------------------------------
// Batch-level envelope rejection arm: a separate fixture builds the
// BatchSubmitService with a tiny payload cap so the batch-of-1 POST is rejected at
// the envelope (status != 200) and the route propagates it verbatim (lines 185-188).
// ---------------------------------------------------------------------------

class FlatDocRoutesFullSmallLimits : public ::testing::Test {
protected:
    void SetUp() override {
        temp_dir_ = fs::temp_directory_path() /
                    ("cortrix_flatfull_sl_" + std::to_string(::getpid()));
        fs::create_directories(temp_dir_);

        config_.upload.max_file_size = 100 * 1024 * 1024;
        config_.upload.large_file_threshold = 100 * 1024 * 1024;

        harness_ = std::make_unique<cortrix::test::NsPoolHarness>(temp_dir_ / "pool");
        ASSERT_TRUE(harness_->Admit("default").ok());

        auth_ = std::make_unique<ApiKeyAuth>();
        write_key_ = "flatfull-sl-write-key";
        ApiKeyConfig wk;
        wk.key_hash = ApiKeyAuth::HashKey(write_key_);
        wk.tenant_id = "t-write";
        wk.permissions = kPermRead | kPermWrite | kPermAdmin;
        auth_->LoadKeys({wk});

        spc_ = std::make_unique<FlatStubSPC>();
        handler_ = std::make_unique<UploadHandler>(config_.upload, *spc_);

        submitter_ = std::make_unique<FlexSubmitter>();
        server::BatchLimits limits;
        limits.max_payload_bytes = 4;  // any non-trivial content overflows -> 413
        limits.max_doc_bytes = 4;
        batch_service_ = std::make_unique<BatchSubmitService>(submitter_.get(), limits);

        ASSERT_TRUE(task_mgr_.Init(":memory:").ok());
        scheduler_ = std::make_unique<async::TaskScheduler>(&task_mgr_, &cfg_);
        task_handler_ = std::make_unique<async::DocumentTaskHandler>(
            scheduler_.get(), &task_mgr_, /*pool=*/nullptr, &cfg_);

        port_ = cortrix::test::PickFreePort();
        server_ = std::make_unique<httplib::Server>();
        RegisterFlatDocumentRoutes(*server_, harness_->ipool(), *handler_,
                                   *batch_service_, *task_handler_, *auth_);
        server_thread_ = std::thread([this]() { server_->listen("127.0.0.1", port_); });

        httplib::Client probe("127.0.0.1", port_);
        for (int i = 0; i < 50; ++i) {
            auto r = probe.Get("/api/v1/documents?namespace=default", WriteHeaders());
            if (r) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    void TearDown() override {
        if (server_) server_->stop();
        if (server_thread_.joinable()) server_thread_.join();
        std::error_code ec;
        fs::remove_all(temp_dir_, ec);
    }

    httplib::Headers WriteHeaders() { return {{"Authorization", "Bearer " + write_key_}}; }

    CortrixConfig config_;
    fs::path temp_dir_;
    std::unique_ptr<cortrix::test::NsPoolHarness> harness_;
    std::unique_ptr<ApiKeyAuth> auth_;
    std::unique_ptr<FlatStubSPC> spc_;
    std::unique_ptr<UploadHandler> handler_;
    std::unique_ptr<FlexSubmitter> submitter_;
    std::unique_ptr<BatchSubmitService> batch_service_;
    async::TaskManager task_mgr_;
    InMemoryGlobalConfig cfg_;
    std::unique_ptr<async::TaskScheduler> scheduler_;
    std::unique_ptr<async::DocumentTaskHandler> task_handler_;
    std::unique_ptr<httplib::Server> server_;
    std::thread server_thread_;
    int port_ = 0;
    std::string write_key_;
};

TEST_F(FlatDocRoutesFullSmallLimits, PostBatchLevelRejectionPropagated) {
    httplib::Client cli("127.0.0.1", port_);
    json body = {{"namespace", "default"},
                 {"content", "this content exceeds the tiny payload cap"}};
    auto res = cli.Post("/api/v1/documents", WriteHeaders(), body.dump(), "application/json");
    ASSERT_TRUE(res);
    // The batch envelope rejects (payload too large) and the route surfaces that
    // status + body verbatim (non-202, non-200 partial).
    EXPECT_GE(res->status, 400) << res->body;
    EXPECT_NE(res->status, 202);
    auto j = json::parse(res->body);
    EXPECT_TRUE(j.contains("error")) << res->body;
}

}  // namespace
}  // namespace cortrix
