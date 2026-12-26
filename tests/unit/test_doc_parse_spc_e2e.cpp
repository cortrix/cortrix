// doc-parse → SPC end-to-end (B3 · Plan B · F42 §4.1.2): proves the async large-doc
// path wired by B1 (SPCPipeline::ProcessParsed split) + B2a (SPCManager::ProcessParsedDoc
// proxy) + B2b-1 (DocumentProcessor hands its parsed doc to SPC) actually runs THROUGH
// the REAL SPC pipeline and lands blocks — not just the call contract a mock verifies:
//
//   DocumentProcessor::ProcessTask
//     → F06 parse (StubParser drives per-page progress, returns a ParsedDoc)
//       → SPCManager::ProcessParsedDoc(parsed, spc_task)   [real, not MockSPCManager]
//         → NamespaceFacade::Acquire (real F05 pool)
//           → SPCPipeline::ProcessParsed (Chunk → F08 META → F03 enrich → embed →
//             assemble → F25 write) → real SQLite `blocks` + P-HNSW point
//     → TaskFinalizer::Complete → task.status = completed
//
// Unlike test_document_processor.cpp's WiredToSpc tests (which inject a MockSPCManager
// returning 0/-1 to verify the *call + finalize* contract), this wires the REAL
// SPCManager + SPCPipeline over an NsPoolHarness (the same proven F05 pool the spc
// pilot stands up) and asserts blocks actually persist. It closes the B3 gap: "real
// ProcessParsed writes blocks", which the mock path could never exercise.
//
// ProcessParsedDoc is a synchronous post-parse entry (not the SPCManager worker queue),
// so DocumentProcessor::ProcessTask runs the whole chain on the test thread — no worker
// thread writes the Unit store concurrently, so reads need no WAL-lock dance.
#include <nlohmann/json.hpp>
#include "cortrix/async/document_task_handler.h"
#include "cortrix/auth/api_key_auth.h"
#include "cortrix/config/config.h"
#include "cortrix/server/batch_submit_service.h"
#include "cortrix/server/i_task_submitter.h"
#include "cortrix/server/routes/flat_document_routes.h"
#include "cortrix/upload/upload_handler.h"
#include "httplib.h"
#include "support/free_port.h"
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <sqlite3.h>

#include "cortrix/async/document_processor.h"
#include "cortrix/async/task_handler.h"         // ITaskHandler (SignalingHandler base)
#include "cortrix/async/task_info.h"
#include "cortrix/async/task_manager.h"
#include "cortrix/async/task_scheduler.h"       // real F42 scheduler (async dispatch)
#include "cortrix/async/task_type.h"            // kTaskDocParse
#include "cortrix/async/worker_pool.h"          // real WorkerPool (task_type dispatch)
#include "cortrix/chunker/parent_child_chunker.h"
#include "cortrix/common/block_types.h"        // kBlockFile / kBlockMeta
#include "cortrix/common/data_types.h"         // CortrixDoc / CortrixBlock
#include "cortrix/common/in_memory_global_config.h"
#include "cortrix/id/hash.h"                    // SetDeploymentHashKeyForTesting
#include "cortrix/resource/namespace_facade.h"
#include "cortrix/spc/block_assembler.h"
#include "cortrix/spc/onnx_embedder.h"
#include "cortrix/spc/parser.h"                 // ParserOptions / on_page_progress
#include "cortrix/spc/parser_factory.h"
#include "cortrix/spc/spc_manager.h"
#include "cortrix/spc/spc_pipeline.h"
#include "cortrix/spc_enricher.h"               // F03 NullEnricher (IsAvailable()==false)
#include "cortrix/store/cortrix_store.h"
#include "cortrix/upload/upload_handler.h"

#include "ns_pool_test_helper.h"               // test::NsPoolHarness (F05 pool + FakeIndex)
#include "parser_stub.h"                        // spc::test::StubParser / MakeOnePageDoc
#include "test_name_util.h"

namespace cortrix {
namespace {

using spc::ParsedDoc;
using spc::ParserOptions;
using spc::test::MakeOnePageDoc;
using spc::test::StubParser;

// A multi-paragraph body long enough to chunk into several children under the default
// ChunkerConfig (child_size=200), so the write produces real child blocks (+ one F08 META).
std::string LongBody() {
    std::string s;
    for (int i = 0; i < 12; ++i) s += "Cortrix async ingest writes real blocks end to end. ";
    return s;  // ~600 chars
}

// A StubParser that drives opts.on_page_progress for pages 1..total (mirroring F06's
// per-page streaming) then returns `result` — same shape as test_document_processor.cpp.
std::unique_ptr<StubParser> MakeDrivingStub(int total_pages, ParsedDoc result) {
    auto stub = std::make_unique<StubParser>("docling", std::vector<std::string>{"pdf"});
    stub->SetResult(std::move(result));
    stub->SetOnParse([total_pages](const std::string&, const ParserOptions& opts) {
        if (!opts.on_page_progress) return;
        for (int p = 1; p <= total_pages; ++p) opts.on_page_progress(p, total_pages, true);
    });
    return stub;
}

// Wraps any ITaskHandler so the test can await its completion on a WorkerPool thread
// without polling the per-Unit store concurrently. ProcessTask delegates to inner_ (which
// runs the full parse → SPC write txn), then notifies — so when WaitFor returns the write
// is committed and the façade Released; the store is read only AFTER pool.Stop().
class SignalingHandler : public async::ITaskHandler {
public:
    explicit SignalingHandler(async::ITaskHandler* inner) : inner_(inner) {}
    Status ProcessTask(const async::TaskInfo& task) override {
        Status s = inner_->ProcessTask(task);
        {
            std::lock_guard<std::mutex> lk(mu_);
            last_status_ = s;
            ++done_;
        }
        cv_.notify_all();
        return s;
    }
    bool WaitFor(int count, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lk(mu_);
        return cv_.wait_for(lk, timeout, [&] { return done_ >= count; });
    }
    Status last_status() {
        std::lock_guard<std::mutex> lk(mu_);
        return last_status_;
    }

private:
    async::ITaskHandler* inner_;
    std::mutex mu_;
    std::condition_variable cv_;
    int done_ = 0;
    Status last_status_ = Status::Ok();
};

class DocParseSpcE2ETest : public ::testing::Test {
protected:
    void SetUp() override {
        // Stable, non-zero block ids from HashChildIdToBlockId (assembler).
        id::SetDeploymentHashKeyForTesting({0x0123456789abcdefULL, 0xfedcba9876543210ULL});

        harness_ = std::make_unique<test::NsPoolHarness>(
            std::filesystem::temp_directory_path() /
            ("doc_parse_spc_" + std::to_string(reinterpret_cast<uintptr_t>(this))));
        ASSERT_TRUE(harness_->Admit("test-ns").ok());

        ASSERT_TRUE(mgr_.Init(":memory:").ok());
        cfg_.Set("f42.worker_pool_size", "2");      // for the async-dispatch test (Test3)
        cfg_.Set("f06.parser_max_concurrent", "4");

        embedder_ = std::make_unique<OnnxEmbedder>("", 128);
        embedder_->Init();
        chunker_ = std::make_unique<chunker::ParentChildChunker>(chunker::ChunkerConfig{});
        assembler_ = std::make_unique<BlockAssembler>();

        // F06 factory with the driving stub (its ParsedDoc is what SPC processes).
        factory_ = std::make_unique<spc::DocumentParserFactory>(factory_cfg_);
        factory_->SetPrimaryParser(MakeDrivingStub(2, MakeOnePageDoc("docling", 0.95f, LongBody())));

        // Real SPCPipeline + SPCManager over the harness pool (NOT a mock). The manager
        // is NOT Start()ed: ProcessParsedDoc is the synchronous post-parse entry.
        auto pipeline = std::make_unique<SPCPipeline>(
            *factory_, *chunker_, *embedder_, *assembler_, enricher_);
        spc_mgr_ = std::make_unique<SPCManager>(spc_config_, harness_->ipool(), std::move(pipeline));

        // A real on-disk .pdf so the F06 factory pre-check stat() passes (the stub does
        // not read it — it returns the seeded ParsedDoc).
        // Unique per test: parallel ctest processes must not share the stub
        // (a sibling's TearDown/remove yanks it mid-parse; F-1 race family).
        filepath_ =
            (std::filesystem::temp_directory_path() /
             (std::string("b3_doc_parse_") +
              cortrix::test::SanitizedTestName() +
              ".pdf"))
                .string();
        std::ofstream(filepath_) << "%PDF-1.4 stub";
    }

    void TearDown() override {
        std::remove(filepath_.c_str());
        spc_mgr_.reset();   // before the harness pool it borrows
        harness_.reset();
    }

    // Create a doc on the test-ns store via a scoped façade and return its (D-I6) ULID.
    std::string SeedDoc(const std::string& title = "",
                        const std::string& source_path = "/spc/b3_doc_parse.pdf") {
        resource::NamespaceFacade f(harness_->ipool(), "test-ns");
        EXPECT_TRUE(f.Acquire().ok());
        CortrixDoc doc;
        doc.source_type = "test";
        doc.source_path = source_path;
        doc.title = title;
        EXPECT_EQ(f.store().doc_create(doc), 0);
        return doc.doc_id;
    }

    // Read back the doc's blocks through a scoped façade (no worker writes concurrently).
    std::vector<CortrixBlock> BlocksOf(const std::string& doc_id) {
        resource::NamespaceFacade f(harness_->ipool(), "test-ns");
        EXPECT_TRUE(f.Acquire().ok());
        std::vector<CortrixBlock> out;
        EXPECT_EQ(f.store().block_get_by_doc(doc_id, out), 0);
        return out;
    }

    // Run one statement on the test-ns database through a scoped façade.
    void ExecSql(const std::string& sql) {
        resource::NamespaceFacade f(harness_->ipool(), "test-ns");
        ASSERT_TRUE(f.Acquire().ok());
        char* err = nullptr;
        ASSERT_EQ(sqlite3_exec(f.store().db_handle(), sql.c_str(), nullptr, nullptr, &err),
                  SQLITE_OK)
            << (err ? err : "");
        sqlite3_free(err);
    }

    std::string TitleOf(const std::string& doc_id) {
        resource::NamespaceFacade f(harness_->ipool(), "test-ns");
        EXPECT_TRUE(f.Acquire().ok());
        CortrixDoc row;
        EXPECT_EQ(f.store().doc_get(doc_id, row), 0);
        return row.title;
    }

    // The doc_title of the document-level full-text row.
    std::string IndexTitleOf(const std::string& doc_id) {
        resource::NamespaceFacade f(harness_->ipool(), "test-ns");
        EXPECT_TRUE(f.Acquire().ok());
        sqlite3_stmt* st = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(f.store().db_handle(),
                                     "SELECT doc_title FROM doc_fts5_index WHERE doc_id = ?", -1,
                                     &st, nullptr), SQLITE_OK);
        sqlite3_bind_text(st, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT);
        std::string out = "<no row>";
        if (sqlite3_step(st) == SQLITE_ROW) {
            out = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
        }
        sqlite3_finalize(st);
        return out;
    }

    DocStatus StatusOf(const std::string& doc_id) {
        resource::NamespaceFacade f(harness_->ipool(), "test-ns");
        EXPECT_TRUE(f.Acquire().ok());
        CortrixDoc row;
        EXPECT_EQ(f.store().doc_get(doc_id, row), 0);
        return row.status;
    }

    // Create a queued task, mark it processing (as the worker would), return it.
    async::TaskInfo SeedProcessingTask(const std::string& doc_id,
                                       const std::string& filename = "big.pdf") {
        async::TaskInfo t;
        t.namespace_id = "test-ns";
        t.filename = filename;    // → SPCRouter::InferMimeType → application/pdf → kBlockFile
        t.filepath = filepath_;
        t.doc_id = doc_id;        // SPC writes under this doc_id (must match the seeded doc)
        t.content_hash = "h-b3";
        auto c = mgr_.CreateTask(t);
        EXPECT_TRUE(c.ok());
        EXPECT_TRUE(mgr_.MarkProcessing(c.value().task_id, 1).ok());
        return mgr_.GetTask(c.value().task_id).value();
    }

    std::unique_ptr<test::NsPoolHarness> harness_;
    async::TaskManager mgr_;
    InMemoryGlobalConfig cfg_;
    SPCConfig spc_config_;
    spc::ParserFactoryConfig factory_cfg_;
    std::unique_ptr<OnnxEmbedder> embedder_;
    std::unique_ptr<chunker::ParentChildChunker> chunker_;
    std::unique_ptr<BlockAssembler> assembler_;
    spc::NullEnricher enricher_;                 // lifetime ≥ spc_mgr_/pipeline
    std::unique_ptr<spc::DocumentParserFactory> factory_;
    std::unique_ptr<SPCManager> spc_mgr_;        // declared last → destroyed first
    std::string filepath_;
};

// E2E success: a parsed doc handed to the REAL SPCManager::ProcessParsedDoc runs the full
// post-parse pipeline and lands blocks (children + one F08 META) + a P-HNSW point; the task
// finalizes completed. This is what the MockSPCManager path can never prove.
TEST_F(DocParseSpcE2ETest, ParsedDocReachesSpcPipelineAndWritesBlocks) {
    const std::string doc_id = SeedDoc();
    async::DocumentProcessor proc(&mgr_, factory_.get(), &cfg_, nullptr, spc_mgr_.get());

    async::TaskInfo task = SeedProcessingTask(doc_id);
    Status s = proc.ProcessTask(task);
    EXPECT_TRUE(s.ok()) << s.message();

    // Task reached the terminal completed state (handler-owned finalize · §4.1.1).
    EXPECT_EQ(mgr_.GetTask(task.task_id).value().status, async::task_status::kCompleted);

    // Blocks really persisted in the test-ns store: ≥1 child (kBlockFile) + exactly one
    // doc-level F08 META (kBlockMeta), all carrying the doc_id.
    auto blocks = BlocksOf(doc_id);
    ASSERT_GT(blocks.size(), 0u);
    int meta = 0, children = 0;
    for (const auto& b : blocks) {
        EXPECT_EQ(b.doc_id, doc_id);
        if (b.block_type == static_cast<int>(kBlockMeta)) ++meta;
        else if (b.block_type == static_cast<int>(kBlockFile)) ++children;
    }
    EXPECT_EQ(meta, 1) << "exactly one F08 META block per doc";
    EXPECT_GT(children, 0) << "the chunked children landed as blocks";

    // L3 (default for async large docs) embedded + indexed → the P-HNSW index saw points.
    EXPECT_FALSE(harness_->fake_index()->added_ids().empty());
}

// The upload paths parse a server-side copy with a minted name; the blocks and the
// document-level index must carry the caller's file name (task.filename), not that
// copy's, or a search by file name finds nothing.
TEST_F(DocParseSpcE2ETest, IndexesTheCallersFilenameNotTheParsedCopy) {
    ParsedDoc parsed = MakeOnePageDoc("docling", 0.95f, LongBody());
    parsed.metadata.filename = "01MINTEDCOPYNAME.pdf";  // what the bridge reports
    parsed.metadata.doc_title = "01MINTEDCOPYNAME";
    factory_->SetPrimaryParser(MakeDrivingStub(2, parsed));

    const std::string doc_id = SeedDoc();
    async::DocumentProcessor proc(&mgr_, factory_.get(), &cfg_, nullptr, spc_mgr_.get());
    async::TaskInfo task = SeedProcessingTask(doc_id);  // task.filename = "big.pdf"
    ASSERT_TRUE(proc.ProcessTask(task).ok());

    auto blocks = BlocksOf(doc_id);
    ASSERT_GT(blocks.size(), 0u);
    int with_filename = 0;
    for (const auto& b : blocks) {
        EXPECT_EQ(b.metadata_json.find("01MINTEDCOPYNAME"), std::string::npos) << b.metadata_json;
        if (b.metadata_json.find("\"big.pdf\"") != std::string::npos) ++with_filename;
    }
    EXPECT_GT(with_filename, 0) << "the caller's file name is what got indexed";

    // The document-level full-text row (file-name search) holds it too.
    resource::NamespaceFacade f(harness_->ipool(), "test-ns");
    ASSERT_TRUE(f.Acquire().ok());
    sqlite3* db = f.store().db_handle();
    ASSERT_NE(db, nullptr);
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT filename, doc_title FROM doc_fts5_index WHERE doc_id = ?",
                                 -1, &st, nullptr), SQLITE_OK);
    sqlite3_bind_text(st, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT);
    ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
    EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 0)), "big.pdf");
    EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 1)), "big");
    sqlite3_finalize(st);
}

// The title the parser found in the content is stored on a document that has none. The
// document-level index keeps the file name, and the chunks keep the parser's doc_title.
TEST_F(DocParseSpcE2ETest, ContentTitleIsStoredButTheIndexKeepsTheFilename) {
    ParsedDoc parsed = MakeOnePageDoc("docling", 0.95f, LongBody());
    parsed.metadata.content_title = "Title From Content";
    parsed.metadata.doc_title = "parser_doc_title";
    factory_->SetPrimaryParser(MakeDrivingStub(2, parsed));

    const std::string doc_id = SeedDoc();
    async::DocumentProcessor proc(&mgr_, factory_.get(), &cfg_, nullptr, spc_mgr_.get());
    async::TaskInfo task = SeedProcessingTask(doc_id);
    ASSERT_TRUE(proc.ProcessTask(task).ok());

    EXPECT_EQ(TitleOf(doc_id), "Title From Content");
    EXPECT_EQ(IndexTitleOf(doc_id), "big");
    for (const auto& b : BlocksOf(doc_id)) {
        EXPECT_EQ(b.metadata_json.find("Title From Content"), std::string::npos) << b.metadata_json;
    }
}

// A caller's title is never replaced, and the index still holds the file name.
TEST_F(DocParseSpcE2ETest, ContentTitleNeverOverwritesACallerTitle) {
    ParsedDoc parsed = MakeOnePageDoc("docling", 0.95f, LongBody());
    parsed.metadata.content_title = "Title From Content";
    factory_->SetPrimaryParser(MakeDrivingStub(2, parsed));

    const std::string doc_id = SeedDoc("Caller Title");
    async::DocumentProcessor proc(&mgr_, factory_.get(), &cfg_, nullptr, spc_mgr_.get());
    async::TaskInfo task = SeedProcessingTask(doc_id);
    ASSERT_TRUE(proc.ProcessTask(task).ok());

    EXPECT_EQ(TitleOf(doc_id), "Caller Title");
    EXPECT_EQ(IndexTitleOf(doc_id), "big");
}

// The document-level index title is the file name without its extension whether the
// real title was given by the caller or found in the content, non-ASCII titles included.
// A real title in this column would change how default queries rank documents.
TEST_F(DocParseSpcE2ETest, IndexTitleColumnStaysTheFilenameStemWhateverTheRealTitleIs) {
    const std::string cjk_title = "\u5b63\u5ea6\u62a5\u544a Q1";
    for (const char* caller_title : {"", "Caller Title", "\u5b63\u5ea6\u62a5\u544a Q1"}) {
        ParsedDoc parsed = MakeOnePageDoc("docling", 0.95f, LongBody());
        parsed.metadata.content_title = cjk_title;
        factory_->SetPrimaryParser(MakeDrivingStub(2, parsed));

        const std::string doc_id = SeedDoc(caller_title);
        async::DocumentProcessor proc(&mgr_, factory_.get(), &cfg_, nullptr, spc_mgr_.get());
        async::TaskInfo task = SeedProcessingTask(doc_id);
        ASSERT_TRUE(proc.ProcessTask(task).ok());

        // The document row (what the list reads) keeps the real title.
        EXPECT_EQ(TitleOf(doc_id), *caller_title ? std::string(caller_title) : cjk_title);
        // The index column does not.
        EXPECT_EQ(IndexTitleOf(doc_id), "big") << "caller title: " << caller_title;
    }
}

// A submitter the list route never calls (it is only needed to build the routes).
class UnusedSubmitter : public server::ITaskSubmitter {
public:
    Result<async::TaskInfo> Submit(const async::SubmitRequest&) override {
        return Result<async::TaskInfo>(Status(StatusCode::kInternal, "unused"));
    }
};

// The title a document shows in the document list, and the document-level index title,
// after the real ingest pipeline. The list is read through the real
// GET /api/v1/documents route, so this checks the JSON clients get, not only the row.
// The expected index values are literals: the file name minus its last extension.
TEST_F(DocParseSpcE2ETest, ListShowsTheRealTitleWhileTheIndexTitleStaysTheFileNameStem) {
    struct Case {
        const char* filename;
        const char* caller_title;   // "" = take the title from the content
        const char* want_title;
        const char* want_index_title;
    };
    const Case cases[] = {
        {"x.pdf", "Caller Title", "Caller Title", "x"},
        {"x.pdf", "", "Content Title", "x"},
        {"a.b.v2.docx", "Caller Title", "Caller Title", "a.b.v2"},
        {"a.b.v2.docx", "", "Content Title", "a.b.v2"},
        {"README", "Caller Title", "Caller Title", "README"},
        {"README", "", "Content Title", "README"},
        {".gitignore", "Caller Title", "Caller Title", ".gitignore"},
        {".gitignore", "", "Content Title", ".gitignore"},
    };

    // The list route over the same pool the pipeline wrote to.
    ApiKeyAuth auth;
    ApiKeyConfig rk;
    rk.key_hash = ApiKeyAuth::HashKey("list-read-key");
    rk.tenant_id = "t-read";
    rk.permissions = kPermRead;
    auth.LoadKeys({rk});
    CortrixConfig config;
    UploadHandler upload(config.upload, *spc_mgr_);
    UnusedSubmitter submitter;
    server::BatchSubmitService batch(&submitter);
    async::TaskScheduler scheduler(&mgr_, &cfg_);
    async::DocumentTaskHandler task_handler(&scheduler, &mgr_, /*pool=*/nullptr, &cfg_);
    httplib::Server server;
    RegisterFlatDocumentRoutes(server, harness_->ipool(), upload, batch, task_handler, auth);
    const int port = test::PickFreePort();
    std::thread server_thread([&] { server.listen("127.0.0.1", port); });
    server.wait_until_ready();

    std::vector<std::string> doc_ids;
    for (const Case& c : cases) {
        ParsedDoc parsed = MakeOnePageDoc("docling", 0.95f, LongBody());
        parsed.metadata.content_title = "Content Title";
        factory_->SetPrimaryParser(MakeDrivingStub(2, parsed));
        const std::string doc_id = SeedDoc(c.caller_title, c.filename);
        doc_ids.push_back(doc_id);
        async::DocumentProcessor proc(&mgr_, factory_.get(), &cfg_, nullptr, spc_mgr_.get());
        async::TaskInfo task = SeedProcessingTask(doc_id, c.filename);
        ASSERT_TRUE(proc.ProcessTask(task).ok()) << c.filename;
    }

    httplib::Client cli("127.0.0.1", port);
    auto res = cli.Get("/api/v1/documents?namespace=test-ns&limit=100",
                       {{"Authorization", "Bearer list-read-key"}});
    server.stop();
    server_thread.join();
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    const nlohmann::json list = nlohmann::json::parse(res->body);

    for (size_t i = 0; i < doc_ids.size(); ++i) {
        const Case& c = cases[i];
        const nlohmann::json* listed = nullptr;
        for (const auto& d : list["documents"]) {
            if (d["document_id"] == doc_ids[i]) listed = &d;
        }
        ASSERT_NE(listed, nullptr) << c.filename;
        EXPECT_EQ((*listed)["filename"], c.filename);
        EXPECT_EQ((*listed)["title"], c.want_title)
            << c.filename << " / caller title: " << c.caller_title;
        EXPECT_EQ(IndexTitleOf(doc_ids[i]), c.want_index_title)
            << c.filename << " / caller title: " << c.caller_title;
    }
}

// A stored title that only repeats the file name is not a real title.
TEST_F(DocParseSpcE2ETest, ContentTitleReplacesATitleThatIsOnlyTheFilename) {
    ParsedDoc parsed = MakeOnePageDoc("docling", 0.95f, LongBody());
    parsed.metadata.content_title = "Title From Content";
    factory_->SetPrimaryParser(MakeDrivingStub(2, parsed));

    const std::string doc_id = SeedDoc("b3_doc_parse.pdf");
    async::DocumentProcessor proc(&mgr_, factory_.get(), &cfg_, nullptr, spc_mgr_.get());
    async::TaskInfo task = SeedProcessingTask(doc_id);
    ASSERT_TRUE(proc.ProcessTask(task).ok());

    EXPECT_EQ(TitleOf(doc_id), "Title From Content");
}

// No title anywhere: nothing is stored and the index falls back to the file name.
TEST_F(DocParseSpcE2ETest, NoContentTitleLeavesTheTitleEmptyAndIndexesTheFilename) {
    const std::string doc_id = SeedDoc();
    async::DocumentProcessor proc(&mgr_, factory_.get(), &cfg_, nullptr, spc_mgr_.get());
    async::TaskInfo task = SeedProcessingTask(doc_id);
    ASSERT_TRUE(proc.ProcessTask(task).ok());

    EXPECT_EQ(TitleOf(doc_id), "");
    EXPECT_EQ(IndexTitleOf(doc_id), "big");
}

// A second title write finds a real title already there and leaves it (so
// reprocessing the same doc_id keeps the stored title).
TEST_F(DocParseSpcE2ETest, ReprocessingKeepsTheStoredTitle) {
    ParsedDoc parsed = MakeOnePageDoc("docling", 0.95f, LongBody());
    parsed.metadata.content_title = "First Title";
    factory_->SetPrimaryParser(MakeDrivingStub(2, parsed));
    const std::string doc_id = SeedDoc();
    {
        async::DocumentProcessor proc(&mgr_, factory_.get(), &cfg_, nullptr, spc_mgr_.get());
        async::TaskInfo task = SeedProcessingTask(doc_id);
        ASSERT_TRUE(proc.ProcessTask(task).ok());
    }
    ASSERT_EQ(TitleOf(doc_id), "First Title");

    resource::NamespaceFacade f(harness_->ipool(), "test-ns");
    ASSERT_TRUE(f.Acquire().ok());
    EXPECT_EQ(f.store().doc_set_title_if_unset(doc_id, "Second Title"), -2);
    EXPECT_EQ(TitleOf(doc_id), "First Title");
}

// An empty document returns early from the pipeline, and still gets its title.
TEST_F(DocParseSpcE2ETest, EmptyDocumentStillGetsItsContentTitle) {
    ParsedDoc parsed = MakeOnePageDoc("docling", 0.95f, "");
    parsed.metadata.content_title = "Title Of An Empty Document";
    factory_->SetPrimaryParser(MakeDrivingStub(2, parsed));

    const std::string doc_id = SeedDoc();
    async::DocumentProcessor proc(&mgr_, factory_.get(), &cfg_, nullptr, spc_mgr_.get());
    async::TaskInfo task = SeedProcessingTask(doc_id);
    (void)proc.ProcessTask(task);

    EXPECT_EQ(BlocksOf(doc_id).size(), 0u) << "the document must have taken the empty path";
    EXPECT_EQ(TitleOf(doc_id), "Title Of An Empty Document");
}

TEST_F(DocParseSpcE2ETest, UploadNamesWithPathSeparatorsAreProcessed) {
    struct ParsedUpload {
        std::filesystem::path path;
        std::string bytes;
    };
    struct ParserCapture {
        std::mutex mutex;
        ParsedUpload upload;
    };
    auto capture = std::make_shared<ParserCapture>();
    auto stub = std::make_unique<StubParser>("docling", std::vector<std::string>{"md"});
    stub->SetResult(MakeOnePageDoc("docling", 0.95f, LongBody()));
    stub->SetOnParse([capture](const std::string& path, const ParserOptions&) {
        std::ifstream file(path, std::ios::binary);
        std::lock_guard<std::mutex> lock(capture->mutex);
        capture->upload = {path, std::string(std::istreambuf_iterator<char>(file), {})};
    });
    factory_->SetPrimaryParser(std::move(stub));

    struct UploadCase {
        std::string name;
        std::string body;
        UploadResult result;
        ParsedUpload parsed;
    };
    const std::vector<std::string> names = {
        "terms/a.md", "/abs/b.md", "../../up/c.md", std::string(240, 'x') + ".md", ".md",
    };
    std::vector<UploadCase> uploads;
    UploadHandler handler(UploadConfig{}, *spc_mgr_);
    spc_mgr_->Start();
    for (const auto& name : names) {
        SCOPED_TRACE(name);
        auto& upload = uploads.emplace_back(UploadCase{name, "Body for " + name + "\n", {}, {}});
        UploadRequest req;
        req.namespace_name = "test-ns";
        req.filename = name;
        req.mime_type = "text/markdown";
        req.file_data = upload.body.data();
        req.file_size = upload.body.size();
        {
            resource::NamespaceFacade f(harness_->ipool(), req.namespace_name);
            ASSERT_TRUE(f.Acquire().ok());
            const auto status = handler.HandleUpload(req, f.store(), f.blob(), &upload.result);
            ASSERT_TRUE(status.ok()) << status.message();
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (spc_mgr_->HasActiveTask(upload.result.doc_id) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ASSERT_FALSE(spc_mgr_->HasActiveTask(upload.result.doc_id)) << "Upload did not finish";
        std::lock_guard<std::mutex> lock(capture->mutex);
        std::swap(upload.parsed, capture->upload);
    }
    spc_mgr_->Stop();  // Join the worker before reading the store.

    resource::NamespaceFacade f(harness_->ipool(), "test-ns");
    ASSERT_TRUE(f.Acquire().ok());
    for (const auto& upload : uploads) {
        SCOPED_TRACE(upload.name);
        const auto& doc_id = upload.result.doc_id;
        CortrixDoc row;
        ASSERT_EQ(f.store().doc_get(doc_id, row), 0);
        EXPECT_EQ(row.source_path, upload.name);
        EXPECT_EQ(row.status, DocStatus::kReady) << row.error_message;
        if (row.status != DocStatus::kReady) continue;

        std::vector<CortrixBlock> blocks;
        ASSERT_EQ(f.store().block_get_by_doc(doc_id, blocks), 0);
        EXPECT_FALSE(blocks.empty());
        EXPECT_EQ(upload.parsed.bytes, upload.body);
        EXPECT_EQ(upload.parsed.path.parent_path(), "/tmp");
        EXPECT_EQ(upload.parsed.path.filename(), "cortrix_spc_" + doc_id + ".md");
        EXPECT_FALSE(std::filesystem::exists(upload.parsed.path));

        if (upload.name == "terms/a.md") {
            sqlite3_stmt* st = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(f.store().db_handle(),
                                         "SELECT filename FROM doc_fts5_index WHERE doc_id = ?",
                                         -1, &st, nullptr), SQLITE_OK);
            std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(st, sqlite3_finalize);
            ASSERT_EQ(sqlite3_bind_text(st, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT), SQLITE_OK);
            ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
            EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 0)), "a.md");
        }
    }
}

// A parse that dropped pages past the page limit publishes the document ready with
// a CX_WARN_PAGES_TRUNCATED message on the row, and the blocks say so too.
TEST_F(DocParseSpcE2ETest, TruncatedParsePublishesReadyWithAWarning) {
    ParsedDoc parsed = MakeOnePageDoc("docling", 0.95f, LongBody());
    parsed.metadata.page_count_total = 498;
    parsed.metadata.pages_truncated = true;
    parsed.metadata.max_pages_applied = 200;
    factory_->SetPrimaryParser(MakeDrivingStub(2, parsed));

    const std::string doc_id = SeedDoc();
    async::DocumentProcessor proc(&mgr_, factory_.get(), &cfg_, nullptr, spc_mgr_.get());
    async::TaskInfo task = SeedProcessingTask(doc_id);
    ASSERT_TRUE(proc.ProcessTask(task).ok());

    resource::NamespaceFacade f(harness_->ipool(), "test-ns");
    ASSERT_TRUE(f.Acquire().ok());
    CortrixDoc row;
    ASSERT_EQ(f.store().doc_get(doc_id, row), 0);
    EXPECT_EQ(row.status, DocStatus::kReady);
    EXPECT_EQ(row.error_message.rfind("CX_WARN_PAGES_TRUNCATED: ", 0), 0u) << row.error_message;
    EXPECT_NE(row.error_message.find("200 of 498"), std::string::npos) << row.error_message;
    EXPECT_EQ(row.error_message.find("kept whole"), std::string::npos) << row.error_message;

    bool tagged = false;
    for (const auto& b : BlocksOf(doc_id)) {
        tagged |= b.metadata_json.find("\"pages_truncated\":true") != std::string::npos;
    }
    EXPECT_TRUE(tagged) << "block metadata records the truncation";
}

// A paragraph that runs past the limit without usable per-page spans was kept whole,
// so part of its later-page text is indexed: the warning names that exception.
TEST_F(DocParseSpcE2ETest, TruncationWarningNamesAParagraphKeptWholePastTheLimit) {
    ParsedDoc parsed = MakeOnePageDoc("docling", 0.95f, LongBody());
    parsed.metadata.page_count_total = 2;
    parsed.metadata.pages_truncated = true;
    parsed.metadata.max_pages_applied = 1;
    parsed.metadata.paragraphs_kept_whole_past_limit = 1;
    factory_->SetPrimaryParser(MakeDrivingStub(2, parsed));

    const std::string doc_id = SeedDoc();
    async::DocumentProcessor proc(&mgr_, factory_.get(), &cfg_, nullptr, spc_mgr_.get());
    async::TaskInfo task = SeedProcessingTask(doc_id);
    ASSERT_TRUE(proc.ProcessTask(task).ok());

    resource::NamespaceFacade f(harness_->ipool(), "test-ns");
    ASSERT_TRUE(f.Acquire().ok());
    CortrixDoc row;
    ASSERT_EQ(f.store().doc_get(doc_id, row), 0);
    EXPECT_EQ(row.status, DocStatus::kReady);
    EXPECT_EQ(row.error_message,
              "CX_WARN_PAGES_TRUNCATED: indexed the first 1 of 2 pages; pages past the page limit "
              "(spc.max_pages = 1) were not indexed, except part of 1 paragraph that continues past "
              "page 1: the parser gave no usable per-page spans to cut it at the page break, so it "
              "was kept whole");
}

TEST_F(DocParseSpcE2ETest, TruncationWarningCountsParagraphsKeptWholePastTheLimit) {
    ParsedDoc parsed = MakeOnePageDoc("docling", 0.95f, LongBody());
    parsed.metadata.page_count_total = 498;
    parsed.metadata.pages_truncated = true;
    parsed.metadata.max_pages_applied = 200;
    parsed.metadata.paragraphs_kept_whole_past_limit = 3;
    factory_->SetPrimaryParser(MakeDrivingStub(2, parsed));

    const std::string doc_id = SeedDoc();
    async::DocumentProcessor proc(&mgr_, factory_.get(), &cfg_, nullptr, spc_mgr_.get());
    async::TaskInfo task = SeedProcessingTask(doc_id);
    ASSERT_TRUE(proc.ProcessTask(task).ok());

    resource::NamespaceFacade f(harness_->ipool(), "test-ns");
    ASSERT_TRUE(f.Acquire().ok());
    CortrixDoc row;
    ASSERT_EQ(f.store().doc_get(doc_id, row), 0);
    EXPECT_NE(row.error_message.find(", except part of 3 paragraphs that continue past page 200: "
                                     "the parser gave no usable per-page spans to cut them at the "
                                     "page break, so they were kept whole"),
              std::string::npos)
        << row.error_message;
}

// E2E failure (symmetric): a real SPC write failure (vector AddPoints forced to fail → C2
// rollback) propagates out of ProcessParsedDoc as rc=-1, and DocumentProcessor finalizes
// the task FAILED with CX_ERR_SPC_PROCESS_FAILED — and the rollback leaves no blocks behind.
TEST_F(DocParseSpcE2ETest, SpcWriteFailureRollsBackAndFinalizesFailed) {
    const std::string doc_id = SeedDoc();
    harness_->fake_index()->set_add_should_fail(true);  // L3 AddPoints fails → pipeline rolls back

    async::DocumentProcessor proc(&mgr_, factory_.get(), &cfg_, nullptr, spc_mgr_.get());
    async::TaskInfo task = SeedProcessingTask(doc_id);
    Status s = proc.ProcessTask(task);

    EXPECT_FALSE(s.ok());
    EXPECT_NE(s.message().find("CX_ERR_SPC_PROCESS_FAILED"), std::string::npos);
    EXPECT_EQ(mgr_.GetTask(task.task_id).value().status, async::task_status::kFailed);

    // C2 rollback wiped any partially-inserted blocks — nothing persisted.
    EXPECT_EQ(BlocksOf(doc_id).size(), 0u);
}

// E2E, the ready write fails on every try: the document's chunks are stored, but its
// row cannot be marked ready (the write is aborted each time). The retries do not
// change what follows: the task is finalized COMPLETED, and the row is left in
// processing with its chunks in place.
TEST_F(DocParseSpcE2ETest, ReadyWriteFailingOnEveryTryLeavesTheTaskCompletedAndTheRowProcessing) {
    const std::string doc_id = SeedDoc();
    ExecSql("CREATE TRIGGER abort_ready BEFORE UPDATE OF status ON documents WHEN OLD.doc_id = '" +
            doc_id + "' AND NEW.status = 'ready' BEGIN SELECT RAISE(ABORT, 'forced'); END");

    async::DocumentProcessor proc(&mgr_, factory_.get(), &cfg_, nullptr, spc_mgr_.get());
    async::TaskInfo task = SeedProcessingTask(doc_id);
    Status s = proc.ProcessTask(task);

    EXPECT_TRUE(s.ok()) << s.message();
    EXPECT_EQ(mgr_.GetTask(task.task_id).value().status, async::task_status::kCompleted);
    EXPECT_EQ(StatusOf(doc_id), DocStatus::kProcessing);
    EXPECT_GT(BlocksOf(doc_id).size(), 0u);
}

// E2E (truly async, main.cpp 7b topology): a kTaskDocParse submitted to the REAL scheduler
// is dispatched by a real WorkerPool thread to the DocumentProcessor handler, which parses
// then runs the real SPC pipeline and lands blocks — closing the full async loop end to end
// (Enqueue → pool dispatch → parse → SPC write → completed), not just a synchronous call.
TEST_F(DocParseSpcE2ETest, DocParseTaskDispatchedThroughPoolWritesBlocks) {
    const std::string doc_id = SeedDoc();
    async::DocumentProcessor proc(&mgr_, factory_.get(), &cfg_, nullptr, spc_mgr_.get());
    SignalingHandler signaling(&proc);

    async::TaskScheduler sched(&mgr_, &cfg_);
    async::WorkerPool pool(&sched, &cfg_);
    pool.RegisterHandler(async::kTaskDocParse, &signaling);
    ASSERT_TRUE(pool.Start().ok());

    // Submit a doc-parse task through the real scheduler (distinct content_hash → no debounce).
    async::SubmitRequest req;
    req.namespace_id = "test-ns";
    req.filename = "big.pdf";
    req.filepath = filepath_;
    req.doc_id = doc_id;
    req.content_hash = "h-b3-async";
    req.total_pages = 1;
    req.task_type = async::kTaskDocParse;
    auto r = sched.Enqueue(req);
    ASSERT_TRUE(r.ok());
    const std::string task_id = r.value().task_id;
    pool.Notify();

    ASSERT_TRUE(signaling.WaitFor(1, std::chrono::seconds(5)));
    pool.Stop();  // join workers before reading the store/FakeIndex (no read/write race)

    EXPECT_TRUE(signaling.last_status().ok()) << signaling.last_status().message();
    EXPECT_EQ(mgr_.GetTask(task_id).value().status, async::task_status::kCompleted);

    // The parse → SPC write really ran on the pool thread: blocks landed + a P-HNSW point.
    EXPECT_GT(BlocksOf(doc_id).size(), 0u);
    EXPECT_FALSE(harness_->fake_index()->added_ids().empty());
}


// #157: re-submitting a deleted document's id through the async path fails before any
// processing, with its own code, and the progress body reports it as not retryable.
TEST_F(DocParseSpcE2ETest, ResubmittedDeletedIdFailsWithItsOwnCode) {
    const std::string doc_id = SeedDoc();
    {
        resource::NamespaceFacade f(harness_->ipool(), "test-ns");
        ASSERT_TRUE(f.Acquire().ok());
        ASSERT_EQ(f.store().doc_soft_delete(doc_id, 1000), 0);
    }
    async::DocumentProcessor proc(&mgr_, factory_.get(), &cfg_, nullptr, spc_mgr_.get());
    async::TaskInfo task = SeedProcessingTask(doc_id);
    Status s = proc.ProcessTask(task);
    EXPECT_FALSE(s.ok());
    const async::TaskInfo row = mgr_.GetTask(task.task_id).value();
    EXPECT_EQ(row.status, async::task_status::kFailed);
    EXPECT_EQ(row.error_code, "CX_ERR_DOC_DELETED");
    EXPECT_EQ(BlocksOf(doc_id).size(), 0u);
    const nlohmann::json body = async::DocumentTaskHandler::BuildProgressBody(row);
    EXPECT_EQ(body["error_code"], "CX_ERR_DOC_DELETED");
    EXPECT_EQ(body["meta"]["retryable_if_fail"], false);
}

}  // namespace
}  // namespace cortrix
