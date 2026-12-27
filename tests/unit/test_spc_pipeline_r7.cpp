// R7 branch-coverage supplement for src/spc/spc_pipeline.cpp.
//
// The existing test_spc_pipeline.cpp drives the core orchestration (L0-L3, memory
// path, store/WAL fault injection, the NullEnricher path) but never installs the
// optional D3.5 seams, so their branches in Process()/ProcessParsed() are dead in
// the coverage build:
//   - the EnricherChain path (use_chain): I1 F03→F35→F38 fail-soft serial, the
//     contextualized_embedding flag (kFlagExtHasContextualized), WriteEnrichment +
//     WriteContextualized, and the F38 hype-question Block assembly + embed loop;
//   - the SparseIndexRegistry path (Q4 F40): EmbedBatchWithSparse + per-child
//     sparse_vec persist + inverted-index Add;
//   - the cleaning-config resolver field branches (anomaly off, threshold).
//
// This file installs real seams (a real EnricherChain with fake F03/F35 + a real
// HyPEEnricher driven by MockLlmClient; a real in-memory SparseIndexRegistry) over
// the SAME pool/façade plumbing test_spc_pipeline.cpp uses, and asserts the
// observable effects (sparse_vec rows, hype_question blocks, contextualized columns,
// dedup survivors). It is a standalone NEW file (does not touch the existing one).
//
// It also carries the corrected F10 dedup-disabled regression: the original
// SPCPipelineTest.F10_NsConfigResolver_DisablesDedup asserted that a 4400-'x'
// paragraph survives dedup-disabled as a child whose content_text == the full 4400
// string. That is impossible: para(4400,'x') has no separators, so the F34 child
// splitter (RecursiveChunker child_size=200) hard-cuts it into ~8 ~600-char slices
// per parent — no child ever equals the 4400-char paragraph, so the count is always
// 0 (release AND coverage). The intent (dedup-off keeps duplicates) is preserved
// here by counting TOTAL survivors vs DISTINCT texts instead.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <cstdio>
#include <ctime>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cortrix/spc/spc_pipeline.h"
#include "cortrix/spc/parser_factory.h"
#include "cortrix/spc/docling_parser.h"
#include "cortrix/spc/paddleocr_parser.h"
#include "cortrix/spc/onnx_embedder.h"
#include "cortrix/spc/block_assembler.h"
#include "cortrix/spc_enricher.h"            // NullEnricher (ctor injection)
#include "cortrix/spc/enricher_chain.h"      // I1 EnricherChain
#include "cortrix/spc/contextual_store.h"    // §3.8 W2 DeriveContextualVecLabel
#include "cortrix/spc_enricher/enrich_backfill_worker.h"  // §3.7 backfill worker
#include "cortrix/spc_enricher/enrich_retry_sweeper.h"    // §3.7 retry sweeper
#include "cortrix/spc_enricher/enrich_state_store.h"      // §3.7 coverage SoT helpers
#include "cortrix/spc_enricher/enricher_metrics.h"
#include "cortrix/async/task_manager.h"
#include "cortrix/async/task_scheduler.h"
#include "cortrix/async/task_info.h"
#include "cortrix/common/in_memory_global_config.h"
#include "cortrix/spc/hype_enricher.h"       // F38 HyPEEnricher (real, drives the hype side channel)
#include "cortrix/spc/spc_task.h"
#include "cortrix/chunker/parent_child_chunker.h"
#include "cortrix/retrieval/sparse_index_registry.h"  // Q4 F40

#include "cortrix/config/config.h"                // WatchDirConfig (versions: the importer)
#include "cortrix/connector/directory_importer.h"  // versions: a watched file's next event
#include "cortrix/connector/file_watcher.h"
#include "cortrix/spc/spc_manager.h"

#include "cortrix/catalog/batch_result.h"
#include "cortrix/catalog/catalog_types.h"
#include "cortrix/catalog/i_ns_router.h"
#include "cortrix/catalog/i_unit_router.h"
#include "cortrix/common/result.h"
#include "cortrix/common/status.h"
#include "cortrix/resource/f05_config.h"
#include "cortrix/resource/namespace_facade.h"
#include "cortrix/resource/namespace_pool.h"
#include "cortrix/store/cortrix_store.h"
#include "cortrix/store/cortrix_store_sqlite.h"
#include "cortrix/store/i_vector_store.h"
#include "cortrix/store/iindex.h"
#include "cortrix/store/iindex_factory.h"
#include "cortrix/store/write_coordinator.h"
#include "cortrix/id/hash.h"
#include "cortrix/id/ulid.h"

#include "cortrix/async/task_info.h"
#include "cortrix/common/block_types.h"
#include "cortrix/common/block_header.h"

#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include "mock_llm_client.h"

namespace cortrix {
namespace {

using ::testing::_;
using ::testing::Invoke;
using ::testing::NiceMock;
using ::testing::Return;

// ============================================================
// Test doubles — same shapes as test_spc_pipeline.cpp's pool plumbing.
// ============================================================

class FakeIndex : public cortrix::store::IIndex, public cortrix::store::IVectorStore {
public:
    explicit FakeIndex(std::size_t footprint = 0) : footprint_(footprint) {}
    Status AddPoint(const float*, uint64_t id, const observability::TraceContext*) override {
        if (add_should_fail_) return Status(StatusCode::kUnavailable, "forced add failure");
        added_ids_.push_back(id);
        return Status::Ok();
    }
    Status MarkDelete(uint64_t id, const observability::TraceContext*) override {
        deleted_ids_.push_back(id);
        return Status::Ok();
    }
    Status AddPoints(const std::vector<std::pair<const float*, uint64_t>>& pts,
                     const observability::TraceContext*) override {
        if (add_should_fail_) return Status(StatusCode::kUnavailable, "forced add failure");
        for (const auto& p : pts) added_ids_.push_back(p.second);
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
    // Reports the fixture's vector width (the embedder and the fakes are 128 wide)
    // so a stored vector of another width is refused the way production would.
    cortrix::store::IndexStats GetStats() override {
        cortrix::store::IndexStats s;
        s.dim = 128;
        return s;
    }
    std::size_t GetMemoryFootprintBytes() const override { return footprint_; }
    std::vector<std::pair<uint64_t, float>> Search(const float*, int,
                                                   const observability::TraceContext*) override {
        return {};
    }
    bool Exists(uint64_t, const observability::TraceContext*) override { return false; }
    Status Snapshot(const observability::TraceContext*) override { return Status::Ok(); }
    Status Recover(const observability::TraceContext*) override { return Status::Ok(); }

    void set_add_should_fail(bool v) { add_should_fail_ = v; }
    const std::vector<uint64_t>& added_ids() const { return added_ids_; }
    const std::vector<uint64_t>& deleted_ids() const { return deleted_ids_; }

private:
    std::size_t footprint_;
    std::vector<uint64_t> added_ids_;
    std::vector<uint64_t> deleted_ids_;
    bool add_should_fail_ = false;
};

class MockIndexFactory : public cortrix::store::IIndexFactory {
public:
    MOCK_METHOD((Result<std::unique_ptr<cortrix::store::IIndex>>), Create,
                (const std::string&, const cortrix::store::IndexConfig&), (override));
    MOCK_METHOD((Result<std::unique_ptr<cortrix::store::IIndex>>), Open,
                (const std::string&), (override));
};

class MockNSRouter : public cortrix::catalog::INSRouter {
public:
    MOCK_METHOD((Result<std::vector<cortrix::catalog::UnitDescriptor>>), LookupUnits,
                (const std::string&), (const, override));
    MOCK_METHOD((Result<cortrix::catalog::UnitDescriptor>), GetActiveUnit,
                (const std::string&), (const, override));
    MOCK_METHOD((Result<cortrix::catalog::NSMetadata>), GetNamespace,
                (const std::string&), (const, override));
    MOCK_METHOD((Result<cortrix::catalog::BatchResult<std::string>>), ListNamespaces,
                (const cortrix::catalog::ListNamespacesOptions&), (const, override));
    MOCK_METHOD(Status, CreateNamespace, (const cortrix::catalog::NSMetadata&), (override));
    MOCK_METHOD(Status, DeleteNamespace, (const std::string&), (override));
};

class MockUnitRouter : public cortrix::catalog::IUnitRouter {
public:
    MOCK_METHOD((Result<cortrix::catalog::UnitDescriptor>), GetUnit,
                (const std::string&), (const, override));
    MOCK_METHOD((Result<cortrix::catalog::UnitState>), GetUnitState,
                (const std::string&), (const, override));
    MOCK_METHOD(Status, UpdateUnitState,
                (const std::string&, cortrix::catalog::UnitState), (override));
    MOCK_METHOD(Status, UpdateUnitStats,
                (const std::string&, const cortrix::catalog::UnitStats&), (override));
    MOCK_METHOD((Result<bool>), ShouldSeal, (const std::string&), (const, override));
};

// Fake F03-style enricher (entities + summary). Mirrors test_enricher_chain.cpp.
class FakeSummaryEnricher : public cortrix::spc::ISpcEnricher {
public:
    cortrix::spc::EnrichResult Enrich(const std::string&,
                                      const cortrix::spc::DocumentMetadata&,
                                      const cortrix::spc::ChunkContext&) override {
        cortrix::spc::EnrichResult r;
        r.summary = "r7 fake summary";
        r.enricher_name = "LlmEnricher";  // maps to F07 enricher token "llm"
        r.enriched_score = 0.5f;
        cortrix::spc::Entity e;
        e.text = "Cortrix";
        e.type = "PRODUCT";
        r.entities.push_back(e);
        return r;
    }
    std::vector<cortrix::spc::EnrichResult> EnrichBatch(
        const std::vector<cortrix::spc::ChunkContext>& c) override {
        std::vector<cortrix::spc::EnrichResult> out;
        for (const auto& ctx : c)
            out.push_back(Enrich(ctx.chunk_text, *ctx.doc_metadata, ctx));
        return out;
    }
    bool IsAvailable() const override { return true; }
    std::string Name() const override { return "LlmEnricher"; }
};

// Fake F35-style enricher: stamps a contextualized embedding (drives the
// kFlagExtHasContextualized bit + WriteContextualized branch in the pipeline).
class FakeContextualEnricher : public cortrix::spc::ISpcEnricher {
public:
    cortrix::spc::EnrichResult Enrich(const std::string& text,
                                      const cortrix::spc::DocumentMetadata&,
                                      const cortrix::spc::ChunkContext&) override {
        cortrix::spc::EnrichResult r;
        r.contextualized_text = "ctx: " + text;
        r.contextualized_embedding = std::vector<float>(128, 0.01f);
        r.contextualized_status = 1;  // generated
        return r;
    }
    std::vector<cortrix::spc::EnrichResult> EnrichBatch(
        const std::vector<cortrix::spc::ChunkContext>& c) override {
        std::vector<cortrix::spc::EnrichResult> out;
        for (const auto& ctx : c)
            out.push_back(Enrich(ctx.chunk_text, *ctx.doc_metadata, ctx));
        return out;
    }
    bool IsAvailable() const override { return true; }
    std::string Name() const override { return "ContextualRetrievalEnricher"; }
};

// A head enricher that is configured but not available (the shape a failed
// provider probe leaves behind): the chain records a skipped step, the worker
// drops the member from the debt without writing anything, and the audit then
// re-owes it because the artifact is still missing.
class UnavailableHeadEnricher : public cortrix::spc::ISpcEnricher {
public:
    cortrix::spc::EnrichResult Enrich(const std::string&,
                                      const cortrix::spc::DocumentMetadata&,
                                      const cortrix::spc::ChunkContext&) override {
        return {};
    }
    std::vector<cortrix::spc::EnrichResult> EnrichBatch(
        const std::vector<cortrix::spc::ChunkContext>& c) override {
        return std::vector<cortrix::spc::EnrichResult>(c.size());
    }
    bool IsAvailable() const override { return false; }
    std::string Name() const override { return "LlmEnricher"; }
};

// The succeeding F35 fake under the production member name, so a re-owe that
// filters to f35 alone still reaches it (the chain maps any other name to f03).
class SucceedingContextualEnricher : public FakeContextualEnricher {
public:
    std::string Name() const override { return "f35_contextual_retrieval"; }
};

// Counts provider calls, one per chunk (the base EnrichBatch calls the virtual
// Enrich per chunk), under the production member name so a filter to f35 alone
// still reaches it — which is exactly what a label-only repair must not do.
class CountingContextualEnricher : public SucceedingContextualEnricher {
public:
    cortrix::spc::EnrichResult Enrich(const std::string& text,
                                      const cortrix::spc::DocumentMetadata& dm,
                                      const cortrix::spc::ChunkContext& ctx) override {
        ++calls;
        return SucceedingContextualEnricher::Enrich(text, dm, ctx);
    }
    std::atomic<int> calls{0};
};

const char* kDoclingMultiPara = R"JSON({
  "status": 0, "parser": "docling",
  "metadata": {"filename": "doc.txt", "page_count": 1, "doc_language": "en"},
  "pages": [{"page_num": 1, "page_text": "para one para two",
             "page_metadata": {"page_num": 1, "parser_used": "docling",
                               "page_confidence": 0.95, "is_scan_page": false, "char_count": 28},
             "paragraphs": [
               {"text": "ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA ALPHA",
                "page": 1, "type": "TEXT", "confidence": 0.95, "language": "en"},
               {"text": "BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA BETA",
                "page": 1, "type": "TEXT", "confidence": 0.95, "language": "en"}
             ]}]})JSON";

// ============================================================
// Fixture
// ============================================================

class SPCPipelineR7Test : public ::testing::Test {
protected:
    void SetUp() override {
        id::SetDeploymentHashKeyForTesting({0x0123456789abcdefULL, 0xfedcba9876543210ULL});
        tmp_root_ = std::filesystem::temp_directory_path() /
                    ("spc_pipe_r7_" + std::to_string(reinterpret_cast<uintptr_t>(this)));
        std::filesystem::create_directories(tmp_root_);
        config_.data_root = tmp_root_.string();
        std::filesystem::create_directories(tmp_root_ / "test-ns-u");

        pool_ = MakePool();
        ASSERT_TRUE(pool_->AdmitCreate("test-ns", 100).ok());
        ASSERT_NE(fake_index_, nullptr);
        facade_ = std::make_unique<resource::NamespaceFacade>(*pool_, "test-ns");
        ASSERT_TRUE(facade_->Acquire().ok());

        embedder_ = std::make_unique<OnnxEmbedder>("", 128);
        embedder_->Init();
        assembler_ = std::make_unique<BlockAssembler>();
        chunker_ = std::make_unique<cortrix::chunker::ParentChildChunker>(
            cortrix::chunker::ChunkerConfig{});
        RebuildFactory(kDoclingMultiPara);

        txt_path_ = WriteTmp(".txt", "real text on disk\n");
    }

    void TearDown() override {
        for (const auto& p : tmp_files_) std::remove(p.c_str());
        facade_.reset();
        pool_.reset();
        std::error_code ec;
        std::filesystem::remove_all(tmp_root_, ec);
    }

    std::string WriteTmp(const std::string& suffix, const std::string& content) {
        char tmpl[] = "/tmp/cortrix_spcr7_XXXXXX";
        int fd = ::mkstemp(tmpl);
        if (fd >= 0) ::close(fd);
        std::string path = std::string(tmpl) + suffix;
        std::rename(tmpl, path.c_str());
        std::ofstream f(path);
        f << content;
        f.close();
        tmp_files_.push_back(path);
        return path;
    }

    void RebuildFactory(const std::string& docling_json) {
        std::string script = WriteTmp(".py",
            "import sys\nprint('''" + docling_json + "''')\n");
        cortrix::spc::ParserFactoryConfig cfg;
        factory_ = std::make_unique<cortrix::spc::DocumentParserFactory>(cfg);
        cortrix::spc::DoclingParserConfig dc;
        dc.python_path = "python3";
        dc.script_path = script;
        factory_->SetPrimaryParser(std::make_unique<cortrix::spc::DoclingParser>(dc));
        cortrix::spc::PaddleOCRParserConfig pc;
        pc.python_path = "python3";
        pc.script_path = script;
        factory_->SetFallbackParser(std::make_unique<cortrix::spc::PaddleOCRParser>(pc));
        pipeline_ = std::make_unique<SPCPipeline>(
            *factory_, *chunker_, *embedder_, *assembler_, enricher_);
    }

    cortrix::catalog::UnitDescriptor Unit(const std::string& unit_id) {
        cortrix::catalog::UnitDescriptor u;
        u.unit_id = unit_id;
        u.tenant_id = "t1";
        return u;
    }

    resource::WriteCoordinatorFactory MakeRealCoordFactory() {
        return [](const std::string& data_dir, const cortrix::store::WriteCoordinatorConfig& cfg,
                  cortrix::store::IVectorStore* vs, cortrix::store::IMetadataStore* ms,
                  cortrix::store::IBlobStore* bs)
                   -> Result<std::unique_ptr<cortrix::store::WriteCoordinator>> {
            auto coord = std::make_unique<cortrix::store::WriteCoordinator>(data_dir, cfg, vs, ms, bs);
            Status init = coord->Init();
            if (!init.ok()) return init;
            return Result<std::unique_ptr<cortrix::store::WriteCoordinator>>(std::move(coord));
        };
    }

    std::unique_ptr<resource::DefaultNamespacePool> MakePool() {
        ON_CALL(ns_router_, GetActiveUnit(_))
            .WillByDefault(Invoke([this](const std::string& ns) {
                return Result<cortrix::catalog::UnitDescriptor>(Unit(ns + "-u"));
            }));
        ON_CALL(index_factory_, Open(_))
            .WillByDefault(Invoke([this](const std::string&) {
                auto idx = std::make_unique<FakeIndex>(0);
                fake_index_ = idx.get();
                return Result<std::unique_ptr<cortrix::store::IIndex>>(std::move(idx));
            }));
        return std::make_unique<resource::DefaultNamespacePool>(
            &index_factory_, MakeRealCoordFactory(), &ns_router_, &unit_router_, config_);
    }

    std::string CreateDoc(const std::string& source_path = "/spc/doc.txt") {
        cortrix::CortrixDoc doc;
        doc.source_type = "test";
        doc.source_path = source_path;
        EXPECT_EQ(facade_->store().doc_create(doc), 0);
        EXPECT_FALSE(doc.doc_id.empty());
        return doc.doc_id;
    }

    std::vector<cortrix::CortrixBlock> BlocksOf(const std::string& doc_id) {
        std::vector<cortrix::CortrixBlock> out;
        EXPECT_EQ(facade_->store().block_get_by_doc(doc_id, out), 0);
        return out;
    }

    std::unique_ptr<SPCTask> MakeTask(const std::string& source_path,
                                       const std::string& mime_type,
                                       const std::string& doc_id) {
        auto t = std::make_unique<SPCTask>();
        t->task_id = 1;
        t->doc_id = doc_id;
        t->namespace_name = "test-ns";
        t->source_path = source_path;
        t->mime_type = mime_type;
        t->priority = SPCPriority::kP0;
        t->stage = SPCStage::kQueued;
        t->cancelled.store(false);
        return t;
    }

    void SeedEnrichRow(sqlite3* db, uint64_t block_id, const std::string& doc_id,
                       const std::string& status, int64_t due = 1) {
        cortrix::spc::EnrichStateRow row;
        row.block_id = block_id;
        row.child_id = "c" + std::to_string(block_id);
        row.doc_id = doc_id;
        row.status = status;
        row.failed_members = status == cortrix::spc::kEnrichStatusOk ? "" : "f03";
        row.next_retry_at = due;
        row.updated_at = 1;
        ASSERT_TRUE(cortrix::spc::UpsertEnrichState(db, row).ok());
    }

    int CountSql(const char* sql) {
        sqlite3* db = facade_->store().db_handle();
        EXPECT_NE(db, nullptr);
        sqlite3_stmt* st = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(db, sql, -1, &st, nullptr), SQLITE_OK);
        int n = 0;
        if (st && sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
        return n;
    }

    // ── pool plumbing ──
    std::filesystem::path tmp_root_;
    resource::F05Config config_;
    NiceMock<MockIndexFactory> index_factory_;
    NiceMock<MockNSRouter> ns_router_;
    NiceMock<MockUnitRouter> unit_router_;
    FakeIndex* fake_index_ = nullptr;
    std::unique_ptr<resource::DefaultNamespacePool> pool_;
    std::unique_ptr<resource::NamespaceFacade> facade_;

    // ── real pipeline ──
    std::unique_ptr<cortrix::spc::DocumentParserFactory> factory_;
    std::unique_ptr<cortrix::chunker::ParentChildChunker> chunker_;
    std::unique_ptr<OnnxEmbedder> embedder_;
    std::unique_ptr<BlockAssembler> assembler_;
    cortrix::spc::NullEnricher enricher_;
    std::unique_ptr<SPCPipeline> pipeline_;

    std::vector<std::string> tmp_files_;
    std::string txt_path_;
};

// Build a MockLlmClient that returns K newline-separated questions for any prompt,
// so HyPEEnricher::GenerateHypeQuestions parses exactly K=3 questions (success path).
std::shared_ptr<llm::MockLlmClient> MakeHypeLlm() {
    auto mock = std::make_shared<llm::MockLlmClient>();
    llm::ChatCompletionResponse ok;
    ok.status = Status::Ok();
    ok.finish_reason = "stop";
    ok.model = "gpt-4o-mini";
    ok.content = "What is alpha?\nWhy beta?\nHow gamma?";  // exactly 3 lines (K default)
    EXPECT_CALL(*mock, Chat(_, _)).WillRepeatedly(Return(ok));
    return mock;
}

// ============================================================
// F10 corrected dedup-disabled regression (replaces the broken
// SPCPipelineTest.F10_NsConfigResolver_DisablesDedup assertion).
// ============================================================

// Two byte-identical large paragraphs, dedup DISABLED via the NS resolver. Each
// paragraph (4400 'x', no separators) is split by the F34 child splitter into
// several ~600-char children; the two paragraphs yield IDENTICAL child sequences.
// With dedup off, every child survives, so the surviving child count strictly
// exceeds the number of DISTINCT child texts (duplicates were kept). The mirror
// (dedup on) collapses to exactly the distinct count. This proves the resolved NS
// config (dedup_enabled=false) took effect — without the impossible
// "content_text == full 4400-char paragraph" assumption of the original test.
TEST_F(SPCPipelineR7Test, F10_NsResolverDisablesDedup_KeepsDuplicateChildren) {
    const std::string para(4400, 'x');
    const std::string json =
        std::string(R"JSON({"status":0,"parser":"docling",)JSON") +
        R"JSON("metadata":{"filename":"dup.txt","page_count":1,"doc_language":"en"},)JSON" +
        R"JSON("pages":[{"page_num":1,"page_text":"x","page_metadata":{"page_num":1,)JSON" +
        R"JSON("parser_used":"docling","page_confidence":0.95,"is_scan_page":false,"char_count":1},)JSON" +
        R"JSON("paragraphs":[{"text":")JSON" + para +
        R"JSON(","page":1,"type":"TEXT","confidence":0.95,"language":"en"},)JSON" +
        R"JSON({"text":")JSON" + para +
        R"JSON(","page":1,"type":"TEXT","confidence":0.95,"language":"en"}]}]})JSON";
    RebuildFactory(json);

    pipeline_->SetCleaningConfigResolver([](const std::string&) {
        cortrix::spc::CleaningConfig c;
        c.dedup_enabled = false;  // NS override under test
        return c;
    });

    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    int rc = pipeline_->Process(*task, *facade_);
    ASSERT_EQ(rc, 0) << task->error_message;

    std::vector<std::string> child_texts;
    for (const auto& b : BlocksOf(doc_id)) {
        if (b.block_type == static_cast<int>(kBlockFile) && !b.child_id.empty())
            child_texts.push_back(b.content_text);
    }
    std::unordered_set<std::string> distinct(child_texts.begin(), child_texts.end());
    ASSERT_GT(child_texts.size(), 0u);
    EXPECT_GT(child_texts.size(), distinct.size())
        << "dedup disabled via NS config → duplicate children must survive "
           "(total=" << child_texts.size() << " distinct=" << distinct.size() << ")";
}

// Mirror: with the resolver left default (dedup ENABLED) the identical children
// collapse — surviving child texts are all distinct. Confirms the resolver's false
// in the test above is what kept the duplicates (not some other effect).
TEST_F(SPCPipelineR7Test, F10_DefaultResolverEnablesDedup_CollapsesDuplicates) {
    const std::string para(4400, 'x');
    const std::string json =
        std::string(R"JSON({"status":0,"parser":"docling",)JSON") +
        R"JSON("metadata":{"filename":"dup.txt","page_count":1,"doc_language":"en"},)JSON" +
        R"JSON("pages":[{"page_num":1,"page_text":"x","page_metadata":{"page_num":1,)JSON" +
        R"JSON("parser_used":"docling","page_confidence":0.95,"is_scan_page":false,"char_count":1},)JSON" +
        R"JSON("paragraphs":[{"text":")JSON" + para +
        R"JSON(","page":1,"type":"TEXT","confidence":0.95,"language":"en"},)JSON" +
        R"JSON({"text":")JSON" + para +
        R"JSON(","page":1,"type":"TEXT","confidence":0.95,"language":"en"}]}]})JSON";
    RebuildFactory(json);
    // No resolver installed → DataCleaner keeps its default config (dedup on).

    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    int rc = pipeline_->Process(*task, *facade_);
    ASSERT_EQ(rc, 0) << task->error_message;

    std::vector<std::string> child_texts;
    for (const auto& b : BlocksOf(doc_id)) {
        if (b.block_type == static_cast<int>(kBlockFile) && !b.child_id.empty())
            child_texts.push_back(b.content_text);
    }
    std::unordered_set<std::string> distinct(child_texts.begin(), child_texts.end());
    ASSERT_GT(child_texts.size(), 0u);
    EXPECT_EQ(child_texts.size(), distinct.size())
        << "default config dedup on → no two surviving children share text";
}

// The enrichment chain runs before cleaning, so a chunk the cleaner then drops
// as a duplicate has hype questions but no stored block for them to point back
// to. Such a chunk must get no hype blocks: a question block whose source chunk
// does not exist is a hit that resolves to nothing.
TEST_F(SPCPipelineR7Test, Hype_NoBlocksForChildrenDroppedByDedup) {
    const std::string para(4400, 'x');
    const std::string json =
        std::string(R"JSON({"status":0,"parser":"docling",)JSON") +
        R"JSON("metadata":{"filename":"dup.txt","page_count":1,"doc_language":"en"},)JSON" +
        R"JSON("pages":[{"page_num":1,"page_text":"x","page_metadata":{"page_num":1,)JSON" +
        R"JSON("parser_used":"docling","page_confidence":0.95,"is_scan_page":false,"char_count":1},)JSON" +
        R"JSON("paragraphs":[{"text":")JSON" + para +
        R"JSON(","page":1,"type":"TEXT","confidence":0.95,"language":"en"},)JSON" +
        R"JSON({"text":")JSON" + para +
        R"JSON(","page":1,"type":"TEXT","confidence":0.95,"language":"en"}]}]})JSON";
    RebuildFactory(json);
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());
    chain.Append(std::make_shared<FakeContextualEnricher>());
    chain.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, MakeHypeLlm(), nullptr));
    pipeline_->SetEnricherChain(&chain);
    // No cleaning resolver installed → dedup on (the default).

    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    pipeline_->SetEnricherChain(nullptr);

    // Positive controls: duplicates were dropped, chunks were stored, hype ran.
    ASSERT_GT(task->cleaning_summary.chunks_skipped_dedup, 0)
        << "the cleaner dropped the second paragraph's chunks as duplicates";
    const int stored = CountSql(
        "SELECT COUNT(*) FROM blocks WHERE child_id IS NOT NULL AND child_id != ''");
    ASSERT_GT(stored, 0);
    ASSERT_EQ(task->cleaning_summary.chunks_input,
              stored + task->cleaning_summary.chunks_skipped_dedup)
        << "every chunk fed into cleaning was either stored or dropped as a duplicate";
    const int hype = CountSql("SELECT COUNT(*) FROM blocks WHERE block_type=16");
    ASSERT_GT(hype, 0) << "positive control: hype blocks were written";
    ASSERT_EQ(CountSql("SELECT COUNT(*) FROM blocks WHERE block_type=16"
                       " AND json_extract(metadata_json, '$.source_child_id') IS NOT NULL"),
              hype)
        << "every hype block carries a source chunk id (so the check below cannot be"
           " masked by a missing key)";

    EXPECT_EQ(hype, stored * 3)
        << "three questions per stored chunk, none for the dropped duplicates";
    EXPECT_EQ(CountSql(
                  "SELECT COUNT(*) FROM blocks WHERE block_type=16"
                  " AND json_extract(metadata_json, '$.source_child_id') NOT IN"
                  " (SELECT child_id FROM blocks WHERE child_id IS NOT NULL AND child_id != '')"),
              0)
        << "every hype block must name a chunk that exists";
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state"), stored)
        << "the ledger covers stored chunks only, as before";
}

// Resolver that turns anomaly detection OFF (the other §3.4 boolean field). Exercises
// the resolver SetConfig branch with anomaly_detection_enabled=false (DetectAnomaly
// early-returns). The doc still writes; no child carries a cleaning.* anomaly key.
TEST_F(SPCPipelineR7Test, F10_NsResolverDisablesAnomaly_NoAnomalyKeys) {
    pipeline_->SetCleaningConfigResolver([](const std::string&) {
        cortrix::spc::CleaningConfig c;
        c.anomaly_detection_enabled = false;
        return c;
    });

    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    int rc = pipeline_->Process(*task, *facade_);
    ASSERT_EQ(rc, 0) << task->error_message;

    int with_anomaly = 0;
    for (const auto& b : BlocksOf(doc_id)) {
        if (b.metadata_json.find("cleaning.anomaly_reason") != std::string::npos) ++with_anomaly;
    }
    EXPECT_EQ(with_anomaly, 0) << "anomaly detection disabled → no cleaning.anomaly_reason keys";
    EXPECT_GT(BlocksOf(doc_id).size(), 0u);
}

// ============================================================
// EnricherChain (use_chain) path — F03 + F35 + F38 installed.
// ============================================================

// A full F03→F35→F38 chain over the L3 path. Exercises:
//   - the use_chain branch (enricher_chain_ && AnyAvailable());
//   - EnrichChunks + the parent_text_by_id / src_*_ids provenance build;
//   - the contextualized_embedding flag (kFlagExtHasContextualized) + WriteContextualized;
//   - WriteEnrichment (enriched_score + entities);
//   - the F38 hype-question Block assembly + embed loop (block_type=16 rows persisted).
TEST_F(SPCPipelineR7Test, EnricherChain_F03F35F38_PersistsEnrichmentAndHypeBlocks) {
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());     // F03
    chain.Append(std::make_shared<FakeContextualEnricher>());  // F35
    chain.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, MakeHypeLlm(), /*parent_store=*/nullptr));  // F38
    ASSERT_TRUE(chain.AnyAvailable());
    pipeline_->SetEnricherChain(&chain);

    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    int rc = pipeline_->Process(*task, *facade_);
    ASSERT_EQ(rc, 0) << task->error_message;
    EXPECT_EQ(task->stage, SPCStage::kDone);

    // F03: enriched_score + entities persisted (WriteEnrichment branch).
    EXPECT_GT(CountSql("SELECT COUNT(*) FROM blocks WHERE enriched_score > 0"), 0);
    EXPECT_GT(CountSql("SELECT COUNT(*) FROM entities"), 0);

    // F38: hype_question blocks (block_type=16 = kBlockHypeQuestion) written, one
    // set per source child (K=3 each). Their presence proves the hype assembly +
    // embed loop ran (level>=3 && !hype_by_child.empty()).
    EXPECT_GT(CountSql("SELECT COUNT(*) FROM blocks WHERE block_type = 16"), 0);

    // Each F08 META + child + hype block landed; child blocks present.
    EXPECT_GT(CountSql("SELECT COUNT(*) FROM blocks WHERE child_id IS NOT NULL AND child_id != ''"), 0);

    // The chain reset to nullptr is a valid no-op afterward.
    pipeline_->SetEnricherChain(nullptr);
}

// Chain installed but NO member available (all IsAvailable()==false) → the use_chain
// gate (AnyAvailable()) is false AND the ctor NullEnricher is also unavailable, so the
// whole enrich stage short-circuits (no entities, no hype). Confirms the false arm of
// the `(use_chain || enricher_.IsAvailable())` guard with a non-null but empty-effect
// chain (distinct from the nullptr-chain reset already covered elsewhere).
TEST_F(SPCPipelineR7Test, EnricherChain_NoneAvailable_ShortCircuits) {
    // HyPEEnricher with a NULL llm client => IsAvailable()==false.
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, /*llm_client=*/nullptr, /*parent_store=*/nullptr));
    EXPECT_FALSE(chain.AnyAvailable());
    pipeline_->SetEnricherChain(&chain);

    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    int rc = pipeline_->Process(*task, *facade_);
    ASSERT_EQ(rc, 0) << task->error_message;

    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM entities"), 0);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM blocks WHERE block_type = 16"), 0);
    EXPECT_GT(BlocksOf(doc_id).size(), 0u);  // chunks + META still written
}

// Chain on the L2 path (no embedding): the enrich stage still runs (it precedes
// embed and only needs text), so F03 entities persist, but the F38 hype blocks are
// skipped (the hype assembly is gated on level>=3). Covers the "chain ran but hype
// blocks skipped" arm — the `level >= 3 && !hype_by_child.empty()` false branch.
TEST_F(SPCPipelineR7Test, EnricherChain_L2_EnrichesButSkipsHypeBlocks) {
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());
    chain.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, MakeHypeLlm(), nullptr));
    pipeline_->SetEnricherChain(&chain);

    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 2;  // chunks, no embedding → no hype blocks
    int rc = pipeline_->Process(*task, *facade_);
    ASSERT_EQ(rc, 0) << task->error_message;

    EXPECT_GT(CountSql("SELECT COUNT(*) FROM entities"), 0);     // F03 ran on L2
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM blocks WHERE block_type = 16"), 0);  // no hype on L2
}

// ============================================================
// enrich_state coverage rows (addendum §3.7) — the per-chunk SoT the retry
// sweeper scans. One row per enriched-eligible child; 'ok' when every owed
// chain member succeeded, 'pending_retry' + failed_members csv otherwise.
// ============================================================

// F03-slot fake that always degrades (step status != 0, the F03/F38 failure shape).
class FailingSummaryEnricher : public cortrix::spc::ISpcEnricher {
public:
    cortrix::spc::EnrichResult Enrich(const std::string&,
                                      const cortrix::spc::DocumentMetadata&,
                                      const cortrix::spc::ChunkContext&) override {
        cortrix::spc::EnrichResult r;
        r.status = 3;  // any non-zero step status (kLlmApi-shaped degrade)
        r.error_msg = "CX_ERR_ENRICHER_LLM_API: synthetic transport burst";
        return r;
    }
    std::vector<cortrix::spc::EnrichResult> EnrichBatch(
        const std::vector<cortrix::spc::ChunkContext>& c) override {
        std::vector<cortrix::spc::EnrichResult> out;
        for (const auto& ctx : c)
            out.push_back(Enrich(ctx.chunk_text, *ctx.doc_metadata, ctx));
        return out;
    }
    bool IsAvailable() const override { return true; }
    std::string Name() const override { return "LlmEnricher"; }
};

// F35-style fake failing the F35 way: the step status stays 0 (fail-soft) and the
// outcome is only visible in contextualized_status == 2 — exactly the shape the
// member-aware debt detection must catch.
class FailingContextualEnricher : public cortrix::spc::ISpcEnricher {
public:
    cortrix::spc::EnrichResult Enrich(const std::string&,
                                      const cortrix::spc::DocumentMetadata&,
                                      const cortrix::spc::ChunkContext&) override {
        cortrix::spc::EnrichResult r;
        r.contextualized_status = 2;  // failed (LLM error inside F35)
        r.error_msg = "CX_ERR_F35_LLM_FAILED: synthetic";
        return r;
    }
    std::vector<cortrix::spc::EnrichResult> EnrichBatch(
        const std::vector<cortrix::spc::ChunkContext>& c) override {
        std::vector<cortrix::spc::EnrichResult> out;
        for (const auto& ctx : c)
            out.push_back(Enrich(ctx.chunk_text, *ctx.doc_metadata, ctx));
        return out;
    }
    bool IsAvailable() const override { return true; }
    std::string Name() const override { return "f35_contextual_retrieval"; }
};

// All chain members succeed → every child row lands status='ok', no retry stamp,
// and there is exactly one enrich_state row per child block.
TEST_F(SPCPipelineR7Test, EnrichState_OkChainWritesOkRowPerChild) {
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());
    chain.Append(std::make_shared<FakeContextualEnricher>());
    chain.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, MakeHypeLlm(), nullptr));
    pipeline_->SetEnricherChain(&chain);

    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;

    const int children =
        CountSql("SELECT COUNT(*) FROM blocks WHERE child_id IS NOT NULL AND child_id != ''");
    ASSERT_GT(children, 0);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state"), children);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE status='ok'"), children);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE next_retry_at IS NOT NULL"), 0);
    pipeline_->SetEnricherChain(nullptr);
}

// [D10a] Persist failure AFTER a successful enrich stage must be re-owed in
// enrich_state, not just WARN-logged: sabotage the entities table so
// WriteEnrichment fails while the chain member itself succeeded. The row must
// land pending_retry owing f03 with a persist-flavored last_error, so the
// sweeper regenerates and re-persists it.
TEST_F(SPCPipelineR7Test, EnrichState_PersistFailureAfterSuccessfulEnrichIsOwed) {
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());
    pipeline_->SetEnricherChain(&chain);

    ASSERT_EQ(sqlite3_exec(facade_->store().db_handle(), "DROP TABLE entities",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;

    const int rows = CountSql("SELECT COUNT(*) FROM enrich_state");
    ASSERT_GT(rows, 0);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE status='pending_retry'"), rows);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE failed_members LIKE '%f03%'"),
              rows);
    // QA 2026-07-12 F-6: the merge must owe EXACTLY f03 here — an over-owe
    // ("f03,f35") would sail through the LIKE above unnoticed.
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE failed_members='f03'"),
              rows);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE last_error LIKE "
                       "'CX_ERR_SPC_PERSIST_FAILED%'"),
              rows);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE next_retry_at IS NOT NULL"),
              rows);
    pipeline_->SetEnricherChain(nullptr);
}

TEST_F(SPCPipelineR7Test, EnrichState_EmptyChildErrorFallsBackToPersistenceError) {
    class EnricherWithoutErrorMessage final : public FailingSummaryEnricher {
    public:
        cortrix::spc::EnrichResult Enrich(const std::string& text,
                                          const cortrix::spc::DocumentMetadata& doc,
                                          const cortrix::spc::ChunkContext& ctx) override {
            auto result = FailingSummaryEnricher::Enrich(text, doc, ctx);
            result.error_msg.clear();
            result.contextualized_status = 2;
            return result;
        }
    } enricher;

    ASSERT_EQ(sqlite3_exec(facade_->store().db_handle(),
                           "CREATE TRIGGER reject_contextualized_update "
                           "BEFORE UPDATE OF contextualized_status ON blocks "
                           "BEGIN SELECT RAISE(ABORT, 'forced contextualized write failure'); END",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    // The single-enricher path records the empty per-child error as supplied.
    SPCPipeline pipeline(*factory_, *chunker_, *embedder_, *assembler_, enricher);
    auto task = MakeTask(txt_path_, "text/plain", CreateDoc());
    task->processing_level = 2;
    ASSERT_EQ(pipeline.Process(*task, *facade_), 0) << task->error_message;

    const int rows = CountSql("SELECT COUNT(*) FROM enrich_state");
    ASSERT_GT(rows, 0);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE status='pending_retry' "
                       "AND failed_members='f03,f35' AND last_error LIKE "
                       "'CX_ERR_SPC_PERSIST_FAILED[f35]: %forced contextualized write failure'"),
              rows);
}

// F03 slot fails (step status != 0) → pending_retry rows owing exactly f03, with
// the retry stamp and the error detail.
TEST_F(SPCPipelineR7Test, EnrichState_F03FailureOwedAsPendingRetry) {
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FailingSummaryEnricher>());
    pipeline_->SetEnricherChain(&chain);

    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;

    const int rows = CountSql("SELECT COUNT(*) FROM enrich_state");
    ASSERT_GT(rows, 0);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE status='pending_retry'"), rows);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE failed_members='f03'"), rows);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE next_retry_at IS NOT NULL"), rows);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE last_error LIKE 'CX_ERR%'"), rows);
    pipeline_->SetEnricherChain(nullptr);
}

// F35 fail-soft (step status 0, contextualized_status 2) → the member-aware
// detection still owes f35; the ok F03 head is NOT owed.
TEST_F(SPCPipelineR7Test, EnrichState_F35SoftFailureDetectedViaContextualizedStatus) {
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());        // ok F03
    chain.Append(std::make_shared<FailingContextualEnricher>());  // f35 soft-fail
    pipeline_->SetEnricherChain(&chain);

    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;

    const int rows = CountSql("SELECT COUNT(*) FROM enrich_state");
    ASSERT_GT(rows, 0);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE failed_members='f35'"), rows);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE status='pending_retry'"), rows);
    pipeline_->SetEnricherChain(nullptr);
}

// F38 hype degrade (LLM fails inside GenerateHypeQuestions → step status != 0)
// → rows owe exactly f38 while the ok F03 head stays un-owed.
TEST_F(SPCPipelineR7Test, EnrichState_HypeFailureOwedAsF38) {
    auto failing_llm = std::make_shared<llm::MockLlmClient>();
    llm::ChatCompletionResponse fail;
    fail.status = Status::Unavailable("LLM_TRANSPORT: synthetic");
    EXPECT_CALL(*failing_llm, Chat(_, _)).WillRepeatedly(Return(fail));

    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());
    chain.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, failing_llm, nullptr));
    pipeline_->SetEnricherChain(&chain);

    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;

    const int rows = CountSql("SELECT COUNT(*) FROM enrich_state");
    ASSERT_GT(rows, 0);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE failed_members='f38'"), rows);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE status='pending_retry'"), rows);
    pipeline_->SetEnricherChain(nullptr);
}

// §3.8 W2 dual-vector (F35-9 B): a chain producing contextualized embeddings
// writes one contextual_vec_labels row per child, the label is the deterministic
// derivation, and the label POINT actually entered the vector index alongside
// the child's own point.
TEST_F(SPCPipelineR7Test, ContextualDualVector_LabelRowsAndIndexPoints) {
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());
    chain.Append(std::make_shared<FakeContextualEnricher>());
    pipeline_->SetEnricherChain(&chain);

    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;

    const int children = CountSql(
        "SELECT COUNT(*) FROM blocks WHERE child_id IS NOT NULL AND child_id != ''");
    ASSERT_GT(children, 0);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM contextual_vec_labels"), children);

    sqlite3* db = facade_->store().db_handle();
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(
                  db, "SELECT label, child_id FROM contextual_vec_labels",
                  -1, &st, nullptr),
              SQLITE_OK);
    const auto& ids = fake_index_->added_ids();
    int rows = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        ++rows;
        const auto label = static_cast<uint64_t>(sqlite3_column_int64(st, 0));
        const std::string child =
            reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
        EXPECT_EQ(label, cortrix::spc::DeriveContextualVecLabel(child));
        EXPECT_NE(std::find(ids.begin(), ids.end(), label), ids.end())
            << "contextual label point missing from the vector index";
    }
    sqlite3_finalize(st);
    EXPECT_EQ(rows, children);
    pipeline_->SetEnricherChain(nullptr);
}

// Contextual points and the rollback: an ingest that fails after its points went in
// leaves no contextual point behind. Each contextual point sits under its own
// derived label, not one of the txn's block ids; the rollback reaches it
// through the label row, written before the points and keyed by block id, and
// drops the row too. Fails the block insert, so every point (primary and
// contextual) was added before the rollback ran.
TEST_F(SPCPipelineR7Test, ContextualDualVector_RollbackDropsContextualPoints) {
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());
    chain.Append(std::make_shared<FakeContextualEnricher>());
    pipeline_->SetEnricherChain(&chain);

    std::string doc_id = CreateDoc();
    sqlite3* db = facade_->store().db_handle();
    ASSERT_EQ(sqlite3_exec(db,
                           "CREATE TEMP TRIGGER force_block_insert_failure"
                           " BEFORE INSERT ON blocks BEGIN SELECT RAISE(ABORT, 'forced'); END;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK)
        << sqlite3_errmsg(db);
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    EXPECT_NE(pipeline_->Process(*task, *facade_), 0);
    EXPECT_NE(task->error_message.find("block_insert"), std::string::npos)
        << task->error_message;
    ASSERT_EQ(sqlite3_exec(db, "DROP TRIGGER force_block_insert_failure",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    const std::vector<uint64_t> added = fake_index_->added_ids();
    ASSERT_FALSE(added.empty());
    const std::vector<uint64_t>& deleted = fake_index_->deleted_ids();
    for (uint64_t id : added) {
        EXPECT_NE(std::find(deleted.begin(), deleted.end(), id), deleted.end())
            << "point " << id << " left in the index after the rollback";
    }
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM contextual_vec_labels"), 0);
    pipeline_->SetEnricherChain(nullptr);
}

// No available enricher at all → the enrich stage never ran → no coverage debt
// concept → zero enrich_state rows (rows would otherwise fake 'ok' coverage).
TEST_F(SPCPipelineR7Test, EnrichState_NoEnricherWritesNoRows) {
    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state"), 0);
}

// ============================================================
// §3.7 backfill worker + retry sweeper (enrich_state → repair).
// ============================================================

TEST(EnrichBackfillSchedule, ExponentialCappedForwardOnly) {
    using W = cortrix::spc::EnrichBackfillWorker;
    EXPECT_EQ(W::NextRetryDelaySec(0), 60);
    EXPECT_EQ(W::NextRetryDelaySec(1), 300);
    EXPECT_EQ(W::NextRetryDelaySec(2), 900);
    EXPECT_EQ(W::NextRetryDelaySec(3), 3600);
    EXPECT_EQ(W::NextRetryDelaySec(4), 21600);
    EXPECT_EQ(W::NextRetryDelaySec(7), 21600);   // capped
    EXPECT_EQ(W::NextRetryDelaySec(-1), 60);     // clamped
}

// A summary provider that blocks inside the call until the test lets it go, then
// fails. It models a delivery that is in flight while an operator resets the row.
class PausingFailingSummaryEnricher : public FakeSummaryEnricher {
public:
    cortrix::spc::EnrichResult Enrich(const std::string&,
                                      const cortrix::spc::DocumentMetadata&,
                                      const cortrix::spc::ChunkContext&) override {
        {
            std::lock_guard<std::mutex> lk(mu_);
            called_ = true;
        }
        cv_.notify_all();
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [&] { return resume_; });
        }
        cortrix::spc::EnrichResult r;
        r.status = 1;  // non-zero: the member failed, nothing is written for it
        r.error_msg = "synthetic provider failure";
        r.enricher_name = "LlmEnricher";
        return r;
    }
    void WaitUntilCalled() {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [&] { return called_; });
    }
    void Resume() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            resume_ = true;
        }
        cv_.notify_all();
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool called_ = false;
    bool resume_ = false;
};

// The sequence a reviewer reproduced on the production SQL: a recovery delivery
// (pending, attempts 9, one over the cap) is charged to failed_permanent/10 before
// the provider call; an operator reset lands during the call (pending/0); the
// provider then fails. Without a guard the worker's end-of-run write put its
// pre-call snapshot (failed_permanent/10) over the reset. With the generation
// guard the stale write is dropped and the reset keeps its fresh budget.
TEST_F(SPCPipelineR7Test, EnrichBackfill_ResetDuringDeliveryKeepsItsFreshBudget) {
    auto failing_llm = std::make_shared<llm::MockLlmClient>();
    llm::ChatCompletionResponse fail;
    fail.status = Status::Unavailable("LLM_TRANSPORT: synthetic burst");
    EXPECT_CALL(*failing_llm, Chat(_, _)).WillRepeatedly(Return(fail));
    cortrix::spc::EnricherChain broken;
    broken.Append(std::make_shared<FailingSummaryEnricher>());
    broken.Append(std::make_shared<FailingContextualEnricher>());
    broken.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, failing_llm, nullptr));
    pipeline_->SetEnricherChain(&broken);
    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    pipeline_->SetEnricherChain(nullptr);
    sqlite3* db = facade_->store().db_handle();
    ASSERT_NE(db, nullptr);
    // One pending row, one over the cap: the next delivery is the recovery one.
    ASSERT_EQ(sqlite3_exec(db,
        "DELETE FROM enrich_state WHERE block_id NOT IN"
        " (SELECT MIN(block_id) FROM enrich_state);"
        "UPDATE enrich_state SET attempts=9, next_retry_at=1",
        nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state"), 1);
    ASSERT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE status='pending_retry'"
                       " AND attempts=9 AND generation=0"), 1);

    auto pausing = std::make_shared<PausingFailingSummaryEnricher>();
    cortrix::spc::EnricherChain chain;
    chain.Append(pausing);
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker worker(*pool_, &chain, *embedder_, &mgr);
    async::TaskInfo t;
    t.task_id = 1;
    t.namespace_id = "test-ns";
    t.doc_id = doc_id;
    std::thread delivery([&] { (void)worker.ProcessTask(t); });

    // The provider has been called: the row was charged to the terminal state.
    pausing->WaitUntilCalled();
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE status='failed_permanent'"
                       " AND attempts=10 AND generation=0"), 1);

    // The operator resets while the provider call is still open.
    auto reset = cortrix::spc::ResetGivenUpEnrichRows(db, /*now=*/4242);
    ASSERT_TRUE(reset.ok());
    EXPECT_EQ(reset.value().moved, 1);
    EXPECT_EQ(reset.value().orphaned, 0);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE status='pending_retry'"
                       " AND attempts=0 AND generation=1"), 1);

    // The failing delivery completes; its outcome must not overwrite the reset.
    pausing->Resume();
    delivery.join();
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE status='pending_retry'"
                       " AND attempts=0 AND next_retry_at=4242"
                       " AND last_error='reset by operator' AND generation=1"), 1)
        << "the delivery's stale snapshot overwrote the operator's reset";
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE status='failed_permanent'"), 0);
}

// Positive control for the test above: the same delivery without a reset ends
// the row as failed_permanent with 10 attempts, so the guard is what keeps the
// reset, not an accident of the sequence.
TEST_F(SPCPipelineR7Test, EnrichBackfill_RecoveryDeliveryWithoutResetGivesUp) {
    auto failing_llm = std::make_shared<llm::MockLlmClient>();
    llm::ChatCompletionResponse fail;
    fail.status = Status::Unavailable("LLM_TRANSPORT: synthetic burst");
    EXPECT_CALL(*failing_llm, Chat(_, _)).WillRepeatedly(Return(fail));
    cortrix::spc::EnricherChain broken;
    broken.Append(std::make_shared<FailingSummaryEnricher>());
    broken.Append(std::make_shared<FailingContextualEnricher>());
    broken.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, failing_llm, nullptr));
    pipeline_->SetEnricherChain(&broken);
    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    pipeline_->SetEnricherChain(nullptr);
    sqlite3* db = facade_->store().db_handle();
    ASSERT_NE(db, nullptr);
    ASSERT_EQ(sqlite3_exec(db,
        "DELETE FROM enrich_state WHERE block_id NOT IN"
        " (SELECT MIN(block_id) FROM enrich_state);"
        "UPDATE enrich_state SET attempts=9, next_retry_at=1",
        nullptr, nullptr, nullptr), SQLITE_OK);

    auto pausing = std::make_shared<PausingFailingSummaryEnricher>();
    cortrix::spc::EnricherChain chain;
    chain.Append(pausing);
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker worker(*pool_, &chain, *embedder_, &mgr);
    async::TaskInfo t;
    t.task_id = 1;
    t.namespace_id = "test-ns";
    t.doc_id = doc_id;
    std::thread delivery([&] { (void)worker.ProcessTask(t); });
    pausing->WaitUntilCalled();
    pausing->Resume();
    delivery.join();
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE status='failed_permanent'"
                       " AND attempts=10 AND generation=0"), 1);
}

// ---- Enrichment titles: ingest versus backfill -------------------------------------
// Enrichers that record the doc_title they were given, so a test can compare what the
// ingest passed with what the backfill passes.
struct TitleLog {
    std::mutex mu;
    std::vector<std::string> titles;
    void Add(const std::string& t) {
        std::lock_guard<std::mutex> lk(mu);
        titles.push_back(t);
    }
};

class TitleLoggingFailingSummary : public FailingSummaryEnricher {
public:
    explicit TitleLoggingFailingSummary(TitleLog* log) : log_(log) {}
    cortrix::spc::EnrichResult Enrich(const std::string& t,
                                      const cortrix::spc::DocumentMetadata& dm,
                                      const cortrix::spc::ChunkContext& c) override {
        log_->Add(dm.doc_title);
        return FailingSummaryEnricher::Enrich(t, dm, c);
    }
private:
    TitleLog* log_;
};

class TitleLoggingFailingContextual : public FailingContextualEnricher {
public:
    explicit TitleLoggingFailingContextual(TitleLog* log) : log_(log) {}
    cortrix::spc::EnrichResult Enrich(const std::string& t,
                                      const cortrix::spc::DocumentMetadata& dm,
                                      const cortrix::spc::ChunkContext& c) override {
        log_->Add(dm.doc_title);
        return FailingContextualEnricher::Enrich(t, dm, c);
    }
private:
    TitleLog* log_;
};

class TitleLoggingSummary : public FakeSummaryEnricher {
public:
    explicit TitleLoggingSummary(TitleLog* log) : log_(log) {}
    cortrix::spc::EnrichResult Enrich(const std::string& t,
                                      const cortrix::spc::DocumentMetadata& dm,
                                      const cortrix::spc::ChunkContext& c) override {
        log_->Add(dm.doc_title);
        return FakeSummaryEnricher::Enrich(t, dm, c);
    }
private:
    TitleLog* log_;
};

class TitleLoggingContextual : public SucceedingContextualEnricher {
public:
    explicit TitleLoggingContextual(TitleLog* log) : log_(log) {}
    cortrix::spc::EnrichResult Enrich(const std::string& t,
                                      const cortrix::spc::DocumentMetadata& dm,
                                      const cortrix::spc::ChunkContext& c) override {
        log_->Add(dm.doc_title);
        return SucceedingContextualEnricher::Enrich(t, dm, c);
    }
private:
    TitleLog* log_;
};

// A hype LLM that records every prompt; it fails (ingest) or answers (backfill).
std::shared_ptr<llm::MockLlmClient> MakePromptLoggingLlm(TitleLog* log, bool fail) {
    auto mock = std::make_shared<llm::MockLlmClient>();
    llm::ChatCompletionResponse resp;
    if (fail) {
        resp.status = Status::Unavailable("LLM_TRANSPORT: synthetic burst");
    } else {
        resp.status = Status::Ok();
        resp.finish_reason = "stop";
        resp.model = "gpt-4o-mini";
        resp.content = "What is alpha?\nWhy beta?\nHow gamma?";
    }
    EXPECT_CALL(*mock, Chat(_, _))
        .WillRepeatedly(Invoke([log, resp](const std::string& prompt, const llm::LlmCallConfig&) {
            log->Add(prompt);
            return resp;
        }));
    return mock;
}

std::string DoclingJsonWithTitles(const std::string& doc_title, const std::string& content_title) {
    std::string j = kDoclingMultiPara;
    const std::string head = "\"metadata\": {\"filename\": \"doc.txt\",";
    j.replace(j.find(head), head.size(),
              head + " \"doc_title\": \"" + doc_title + "\", \"content_title\": \"" +
                  content_title + "\",");
    return j;
}

size_t CountContaining(const std::vector<std::string>& v, const std::string& needle) {
    return static_cast<size_t>(std::count_if(v.begin(), v.end(), [&](const std::string& s) {
        return s.find(needle) != std::string::npos;
    }));
}

// The backfill hands the enrichers the title the ingest used (stored with the chunks),
// not documents.title, which by now holds the title found in the content.
class EnrichBackfillTitle : public SPCPipelineR7Test {
protected:
    // Ingest under a failing chain, then repair under a working one. Returns after both.
    void IngestThenBackfill(const std::string& parser_title, const std::string& content_title) {
        RebuildFactory(DoclingJsonWithTitles(parser_title, content_title));
        auto ingest_llm = MakePromptLoggingLlm(&ingest_prompts, /*fail=*/true);
        cortrix::spc::EnricherChain broken;
        broken.Append(std::make_shared<TitleLoggingFailingSummary>(&ingest_titles));
        broken.Append(std::make_shared<TitleLoggingFailingContextual>(&ingest_titles));
        broken.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
            cortrix::spc::HyPEConfig{}, ingest_llm, nullptr));
        pipeline_->SetEnricherChain(&broken);
        doc_id = CreateDoc();
        auto task = MakeTask(txt_path_, "text/plain", doc_id);
        task->processing_level = 3;
        ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
        pipeline_->SetEnricherChain(nullptr);
        ASSERT_FALSE(ingest_titles.titles.empty());
        ASSERT_GT(CountSql("SELECT COUNT(*) FROM enrich_state"), 0);
    }

    void Backfill() {
        auto repair_llm = MakePromptLoggingLlm(&repair_prompts, /*fail=*/false);
        cortrix::spc::EnricherChain working;
        working.Append(std::make_shared<TitleLoggingSummary>(&repair_titles));
        working.Append(std::make_shared<TitleLoggingContextual>(&repair_titles));
        working.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
            cortrix::spc::HyPEConfig{}, repair_llm, nullptr));
        async::TaskManager mgr;
        ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks_title.db").string()).ok());
        cortrix::spc::EnrichBackfillWorker worker(*pool_, &working, *embedder_, &mgr);
        async::TaskInfo t;
        t.task_id = 1;
        t.namespace_id = "test-ns";
        t.doc_id = doc_id;
        ASSERT_TRUE(worker.ProcessTask(t).ok());
        ASSERT_FALSE(repair_titles.titles.empty());
    }

    static void ExpectAll(const std::vector<std::string>& got, const std::string& want) {
        for (const auto& g : got) EXPECT_EQ(g, want);
    }

    std::string doc_id;
    TitleLog ingest_titles, repair_titles, ingest_prompts, repair_prompts;
};

TEST_F(EnrichBackfillTitle, PassesTheTitleTheIngestUsedNotTheStoredOne) {
    IngestThenBackfill("Parser Title", "Heading Title");
    CortrixDoc row;
    ASSERT_EQ(facade_->store().doc_get(doc_id, row), 0);
    ASSERT_EQ(row.title, "Heading Title") << "positive control: the content title was stored";

    ExpectAll(ingest_titles.titles, "Parser Title");
    Backfill();
    ExpectAll(repair_titles.titles, "Parser Title");
    EXPECT_GT(CountContaining(ingest_prompts.titles, "Document: Parser Title"), 0u);
    EXPECT_EQ(CountContaining(ingest_prompts.titles, "Heading Title"), 0u);
    EXPECT_GT(CountContaining(repair_prompts.titles, "Document: Parser Title"), 0u);
    EXPECT_EQ(CountContaining(repair_prompts.titles, "Heading Title"), 0u);
}

// A present doc_title of "" is a real value: the ingest passed no title, so the repair
// passes none, even though the row now has a title from the content.
TEST_F(EnrichBackfillTitle, AnEmptyIngestTitleStaysEmpty) {
    IngestThenBackfill("", "Heading Title");
    ExpectAll(ingest_titles.titles, "");
    Backfill();
    ExpectAll(repair_titles.titles, "");
    EXPECT_EQ(CountContaining(repair_prompts.titles, "Document: "), 0u);
}

// The title comes from the chunks, so a document with no parent rows is repaired with it.
TEST_F(EnrichBackfillTitle, WorksForADocumentWithNoParentRows) {
    IngestThenBackfill("Parser Title", "Heading Title");
    sqlite3* db = facade_->store().db_handle();
    ASSERT_EQ(sqlite3_exec(db, "PRAGMA foreign_keys=OFF; UPDATE blocks SET parent_id=NULL;"
                               "DELETE FROM parents", nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(CountSql("SELECT COUNT(*) FROM parents"), 0);
    Backfill();
    ExpectAll(repair_titles.titles, "Parser Title");
}

// Chunks written before the title was kept with them: the parents hold it.
TEST_F(EnrichBackfillTitle, FallsBackToTheParentsWhenNoChunkHasTheKey) {
    IngestThenBackfill("Parser Title", "Heading Title");
    sqlite3* db = facade_->store().db_handle();
    ASSERT_EQ(sqlite3_exec(db,
        "UPDATE blocks SET metadata_json = json_remove(metadata_json, '$.doc_title')"
        " WHERE child_id IS NOT NULL AND child_id != ''", nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(CountSql("SELECT COUNT(*) FROM blocks WHERE child_id != ''"
                       " AND json_extract(metadata_json, '$.doc_title') IS NOT NULL"), 0);
    Backfill();
    ExpectAll(repair_titles.titles, "Parser Title");
}

// Neither the chunks nor the parents have it: no title, never documents.title.
TEST_F(EnrichBackfillTitle, UsesNoTitleWhenNeitherChunksNorParentsHaveOne) {
    IngestThenBackfill("Parser Title", "Heading Title");
    sqlite3* db = facade_->store().db_handle();
    ASSERT_EQ(sqlite3_exec(db,
        "UPDATE blocks SET metadata_json = json_remove(metadata_json, '$.doc_title')"
        " WHERE child_id IS NOT NULL AND child_id != '';"
        "UPDATE parents SET metadata_json = json_remove(metadata_json, '$.doc_title')",
        nullptr, nullptr, nullptr), SQLITE_OK);
    Backfill();
    ExpectAll(repair_titles.titles, "");
}

// Full repair cycle: ingest under a fully-failing chain (debt f03,f35,f38) →
// run the backfill worker with a WORKING chain → every artifact lands with
// write-parity and the rows flip 'ok'. A second run is a no-op (idempotent).
TEST_F(SPCPipelineR7Test, EnrichBackfill_RepairsPendingRowsEndToEnd) {
    // (1) ingest with everything failing → pending rows owing all three members.
    auto failing_llm = std::make_shared<llm::MockLlmClient>();
    llm::ChatCompletionResponse fail;
    fail.status = Status::Unavailable("LLM_TRANSPORT: synthetic burst");
    EXPECT_CALL(*failing_llm, Chat(_, _)).WillRepeatedly(Return(fail));
    cortrix::spc::EnricherChain broken;
    broken.Append(std::make_shared<FailingSummaryEnricher>());
    broken.Append(std::make_shared<FailingContextualEnricher>());
    broken.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, failing_llm, nullptr));
    pipeline_->SetEnricherChain(&broken);

    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    pipeline_->SetEnricherChain(nullptr);

    const int rows = CountSql("SELECT COUNT(*) FROM enrich_state");
    ASSERT_GT(rows, 0);
    ASSERT_EQ(CountSql(
        "SELECT COUNT(*) FROM enrich_state WHERE failed_members='f03,f35,f38'"), rows);
    ASSERT_EQ(CountSql("SELECT COUNT(*) FROM entities"), 0);
    ASSERT_EQ(CountSql("SELECT COUNT(*) FROM contextual_vec_labels"), 0);
    ASSERT_EQ(CountSql("SELECT COUNT(*) FROM blocks WHERE block_type=16"), 0);

    // (2) repair with a working chain.
    cortrix::spc::EnricherChain working;
    working.Append(std::make_shared<FakeSummaryEnricher>());
    working.Append(std::make_shared<FakeContextualEnricher>());
    working.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, MakeHypeLlm(), nullptr));

    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker worker(*pool_, &working, *embedder_, &mgr);
    async::TaskInfo t;
    t.task_id = 1;
    t.namespace_id = "test-ns";
    t.doc_id = doc_id;
    ASSERT_TRUE(worker.ProcessTask(t).ok());

    const int children = CountSql(
        "SELECT COUNT(*) FROM blocks WHERE child_id IS NOT NULL AND child_id != ''");
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE status='ok'"), rows);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE attempts=1"), rows);
    EXPECT_GT(CountSql("SELECT COUNT(*) FROM entities"), 0);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM contextual_vec_labels"), children);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM blocks WHERE block_type=16"), children * 3);
    EXPECT_GT(CountSql("SELECT COUNT(*) FROM blocks WHERE enriched_score IS NOT NULL"), 0);

    // (3) idempotent: nothing pending → Complete, no duplicate artifacts.
    const int entities_before = CountSql("SELECT COUNT(*) FROM entities");
    const int hype_before = CountSql("SELECT COUNT(*) FROM blocks WHERE block_type=16");
    ASSERT_TRUE(worker.ProcessTask(t).ok());
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM entities"), entities_before);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM blocks WHERE block_type=16"), hype_before);
}

// QA 2026-07-12 F-5: a backfill whose enrich SUCCEEDS but whose persist fails
// must leave a non-empty last_error on the row — the unconditional flip used
// to rewrite it from an empty rep.last_error, blanking the diagnosis ingest
// had recorded (the exact blank-last_error shape D12 closed on ingest).
TEST_F(SPCPipelineR7Test, EnrichBackfill_PersistFailureKeepsNonEmptyLastError) {
    cortrix::spc::EnricherChain broken;
    broken.Append(std::make_shared<FailingSummaryEnricher>());
    pipeline_->SetEnricherChain(&broken);
    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    pipeline_->SetEnricherChain(nullptr);
    const int rows = CountSql("SELECT COUNT(*) FROM enrich_state");
    ASSERT_GT(rows, 0);

    // Sabotage persist only: WriteEnrichment commits score+entities atomically,
    // so a missing entities table fails the write after a successful re-enrich.
    ASSERT_EQ(sqlite3_exec(facade_->store().db_handle(), "DROP TABLE entities",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    cortrix::spc::EnricherChain working;
    working.Append(std::make_shared<FakeSummaryEnricher>());
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker worker(*pool_, &working, *embedder_, &mgr);
    async::TaskInfo t;
    t.task_id = 1;
    t.namespace_id = "test-ns";
    t.doc_id = doc_id;
    ASSERT_TRUE(worker.ProcessTask(t).ok());

    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE status='pending_retry'"),
              rows);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE failed_members LIKE '%f03%'"),
              rows);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE last_error LIKE "
                       "'CX_ERR_SPC_PERSIST_FAILED[f03]%'"),
              rows);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE last_error IS NULL "
                       "OR last_error=''"),
              0);
}

// The summary repair folds the summary into the block's metadata column. Stored
// metadata that does not parse as a JSON object is left untouched rather than
// replaced: a replacement would drop every other key, the cleaner's mark among
// them. The enrichment itself (score, entities) is still persisted.
TEST_F(SPCPipelineR7Test, EnrichBackfill_MalformedMetadataIsLeftUntouchedBySummaryRepair) {
    cortrix::spc::EnricherChain broken;
    broken.Append(std::make_shared<FailingSummaryEnricher>());
    pipeline_->SetEnricherChain(&broken);
    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    pipeline_->SetEnricherChain(nullptr);
    ASSERT_GT(CountSql("SELECT COUNT(*) FROM enrich_state WHERE status='pending_retry'"), 0);

    // Damage one child's metadata by hand (no writer produces this; the repair
    // must still not make it worse).
    uint64_t block_id = 0;
    for (const auto& b : BlocksOf(doc_id)) {
        if (!b.child_id.empty()) { block_id = b.block_id; break; }
    }
    ASSERT_NE(block_id, 0u);
    sqlite3* db = facade_->store().db_handle();
    {
        sqlite3_stmt* st = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(db, "UPDATE blocks SET metadata_json='{' WHERE block_id=?1",
                                     -1, &st, nullptr), SQLITE_OK);
        sqlite3_bind_int64(st, 1, static_cast<sqlite3_int64>(block_id));
        ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
        sqlite3_finalize(st);
    }
    const std::string id = std::to_string(static_cast<int64_t>(block_id));
    const std::string malformed_sql =
        "SELECT COUNT(*) FROM blocks WHERE block_id=" + id + " AND metadata_json='{'";
    ASSERT_EQ(CountSql(malformed_sql.c_str()), 1) << "positive control: the malformed text is in place";

    cortrix::spc::EnricherChain working;
    working.Append(std::make_shared<FakeSummaryEnricher>());
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks_meta.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker worker(*pool_, &working, *embedder_, &mgr);
    async::TaskInfo t;
    t.task_id = 1;
    t.namespace_id = "test-ns";
    t.doc_id = doc_id;
    ASSERT_TRUE(worker.ProcessTask(t).ok());

    EXPECT_EQ(CountSql(malformed_sql.c_str()), 1)
        << "metadata that does not parse is left untouched, not replaced by the summary";
    const std::string scored_sql =
        "SELECT COUNT(*) FROM blocks WHERE block_id=" + id + " AND enriched_score IS NOT NULL";
    EXPECT_EQ(CountSql(scored_sql.c_str()), 1) << "the enrichment itself was persisted";
    const std::string ok_sql =
        "SELECT COUNT(*) FROM enrich_state WHERE block_id=" + id + " AND status='ok'";
    EXPECT_EQ(CountSql(ok_sql.c_str()), 1) << "the repaired row reads ok";
}

// Partial repair: the working chain still fails one member (hype LLM down) →
// only that member stays owed, attempts advance, next_retry_at follows the
// backoff schedule.
TEST_F(SPCPipelineR7Test, EnrichBackfill_PartialRepairKeepsOwedMember) {
    cortrix::spc::EnricherChain broken;
    broken.Append(std::make_shared<FailingSummaryEnricher>());
    pipeline_->SetEnricherChain(&broken);
    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    pipeline_->SetEnricherChain(nullptr);
    const int rows = CountSql("SELECT COUNT(*) FROM enrich_state");
    ASSERT_GT(rows, 0);

    // Repair chain whose f03 STILL fails → still owed, attempts=1, future retry.
    cortrix::spc::EnricherChain still_broken;
    still_broken.Append(std::make_shared<FailingSummaryEnricher>());
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks2.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker worker(*pool_, &still_broken, *embedder_, &mgr);
    async::TaskInfo t;
    t.task_id = 2;
    t.namespace_id = "test-ns";
    t.doc_id = doc_id;
    ASSERT_TRUE(worker.ProcessTask(t).ok());

    EXPECT_EQ(CountSql(
        "SELECT COUNT(*) FROM enrich_state WHERE status='pending_retry'"), rows);
    EXPECT_EQ(CountSql(
        "SELECT COUNT(*) FROM enrich_state WHERE failed_members='f03' AND attempts=1"),
        rows);
    EXPECT_EQ(CountSql(
        "SELECT COUNT(*) FROM enrich_state WHERE next_retry_at IS NOT NULL"), rows);
}

// Sweeper: due rows → lease + one kTaskEnrichBackfill enqueue per doc; not-due /
// leased rows are skipped on the next tick.
TEST_F(SPCPipelineR7Test, EnrichSweeper_EnqueuesDueDocsAndLeases) {
    sqlite3* db = facade_->store().db_handle();
    ASSERT_NE(db, nullptr);
    auto seed = [&](uint64_t block_id, const std::string& doc, int64_t due) {
        cortrix::spc::EnrichStateRow r;
        r.block_id = block_id;
        r.doc_id = doc;
        r.child_id = "c" + std::to_string(block_id);
        r.status = cortrix::spc::kEnrichStatusPendingRetry;
        r.failed_members = "f03";
        r.next_retry_at = due;
        r.updated_at = 1;
        ASSERT_TRUE(cortrix::spc::UpsertEnrichState(db, r).ok());
    };
    seed(901, "doc-due", /*due=*/1);                       // long past → due
    seed(902, "doc-later", /*due=*/32503680000LL);         // year 3000 → not due

    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks3.db").string()).ok());
    cortrix::InMemoryGlobalConfig cfg;
    async::TaskScheduler sched(&mgr, &cfg);
    cortrix::spc::EnrichRetrySweeper sweeper(*pool_, &sched, /*workers=*/nullptr,
                                             /*config=*/nullptr);

    EXPECT_EQ(sweeper.RunSweepNow("test-ns"), 1);  // doc-due only
    // Leased: an immediate second sweep finds nothing due.
    EXPECT_EQ(sweeper.RunSweepNow("test-ns"), 0);
    EXPECT_EQ(CountSql(
        "SELECT COUNT(*) FROM enrich_state WHERE doc_id='doc-later' AND next_retry_at > 32503670000"), 1);
}

TEST_F(SPCPipelineR7Test, SweepAggregatesEnrichStateGaugesAcrossNamespaces) {
    auto& metrics = cortrix::spc::EnricherMetrics::Instance();
    metrics.ResetForTest();
    std::filesystem::create_directories(tmp_root_ / "other-ns-u");
    ASSERT_TRUE(pool_->AdmitCreate("other-ns", 100).ok());
    resource::NamespaceFacade other(*pool_, "other-ns");
    ASSERT_TRUE(other.Acquire().ok());
    auto* db = facade_->store().db_handle();
    auto* other_db = other.store().db_handle();
    ASSERT_NE(db, nullptr);
    ASSERT_NE(other_db, nullptr);
    SeedEnrichRow(db, 901, "doc-a", cortrix::spc::kEnrichStatusPendingRetry, 32503680000LL);
    SeedEnrichRow(db, 902, "doc-a", cortrix::spc::kEnrichStatusFailedPermanent);
    SeedEnrichRow(other_db, 903, "doc-b", cortrix::spc::kEnrichStatusPendingRetry, 32503680000LL);
    SeedEnrichRow(other_db, 904, "doc-b", cortrix::spc::kEnrichStatusPendingRetry, 32503680000LL);
    SeedEnrichRow(other_db, 905, "doc-b", cortrix::spc::kEnrichStatusFailedPermanent);
    cortrix::spc::EnrichRetrySweeper sweeper(*pool_, nullptr, nullptr, nullptr);
    EXPECT_EQ(sweeper.RunSweepNow(), 0);
    const auto out = metrics.RenderOpenMetrics();
    EXPECT_NE(out.find("cortrix_enricher_pending_chunks 3\n"), std::string::npos);
    EXPECT_NE(out.find("cortrix_enricher_failed_chunks 2\n"), std::string::npos);
    EXPECT_EQ(sweeper.RunSweepNow("test-ns"), 0);
    EXPECT_EQ(metrics.RenderOpenMetrics(), out);
    metrics.ResetForTest();
}

TEST_F(SPCPipelineR7Test, SweeperStartCountsGaugesBeforeFirstWait) {
    auto& metrics = cortrix::spc::EnricherMetrics::Instance();
    metrics.ResetForTest();
    auto* db = facade_->store().db_handle();
    ASSERT_NE(db, nullptr);
    SeedEnrichRow(db, 901, "doc-due", cortrix::spc::kEnrichStatusPendingRetry);
    SeedEnrichRow(db, 902, "doc-failed", cortrix::spc::kEnrichStatusFailedPermanent);
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "startup-tasks.db").string()).ok());
    cortrix::InMemoryGlobalConfig cfg;
    async::TaskScheduler sched(&mgr, &cfg);
    cortrix::spc::EnrichRetrySweeper sweeper(*pool_, &sched, nullptr, nullptr);
    sweeper.set_test_interval_ms(60000);
    sweeper.Start();
    bool counted = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    do {
        const auto out = metrics.RenderOpenMetrics();
        counted = out.find("cortrix_enricher_pending_chunks 1\n") != std::string::npos &&
                  out.find("cortrix_enricher_failed_chunks 1\n") != std::string::npos;
        if (counted) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (std::chrono::steady_clock::now() < deadline);
    sweeper.Stop();
    EXPECT_TRUE(counted);
    auto active = sched.HasActiveTaskFor("test-ns", "doc-due", async::kTaskEnrichBackfill);
    ASSERT_TRUE(active.ok());
    EXPECT_FALSE(active.value());
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE next_retry_at=1"), 2);
    metrics.ResetForTest();
}

TEST_F(SPCPipelineR7Test, ResolveDocEnrichmentCoverageReturnsCountsNullOnNoRowsAndUnloadedNamespace) {
    auto* db = facade_->store().db_handle();
    ASSERT_NE(db, nullptr);
    SeedEnrichRow(db, 901, "doc-a", cortrix::spc::kEnrichStatusOk);
    SeedEnrichRow(db, 902, "doc-a", cortrix::spc::kEnrichStatusPendingRetry);
    SeedEnrichRow(db, 903, "doc-a", cortrix::spc::kEnrichStatusPendingRetry);
    SeedEnrichRow(db, 904, "doc-a", cortrix::spc::kEnrichStatusFailedPermanent);
    SeedEnrichRow(db, 905, "doc-b", cortrix::spc::kEnrichStatusOk);
    const nlohmann::json expected = {
        {"total", 4}, {"ok", 1}, {"pending_retry", 2}, {"failed_permanent", 1}};
    EXPECT_EQ(cortrix::spc::ResolveDocEnrichmentCoverage(*pool_, "test-ns", "doc-a"), expected);
    EXPECT_TRUE(cortrix::spc::ResolveDocEnrichmentCoverage(*pool_, "test-ns", "no-rows").is_null());
    EXPECT_TRUE(cortrix::spc::ResolveDocEnrichmentCoverage(*pool_, "unloaded", "doc-a").is_null());
}

// §3.7.6 enqueue dedup: while a doc's backfill task is still queued/processing,
// a lease expiry must NOT enqueue a second one — the queue-side invariant is at
// most one active backfill task per doc. Once the task reaches a terminal state,
// a due doc is enqueued again (recovery is not blocked by history).
TEST_F(SPCPipelineR7Test, EnrichSweeper_SkipsDocsWithActiveBackfillTask) {
    sqlite3* db = facade_->store().db_handle();
    ASSERT_NE(db, nullptr);
    cortrix::spc::EnrichStateRow r;
    r.block_id = 911;
    r.doc_id = "doc-dup";
    r.child_id = "c911";
    r.status = cortrix::spc::kEnrichStatusPendingRetry;
    r.failed_members = "f03";
    r.next_retry_at = 1;  // long past → due
    r.updated_at = 1;
    ASSERT_TRUE(cortrix::spc::UpsertEnrichState(db, r).ok());

    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks4.db").string()).ok());
    cortrix::InMemoryGlobalConfig cfg;
    // Disable the 5s Enqueue debounce so the assertions below exercise ONLY the
    // sweeper-side dedup guard (with debounce on, the recovery enqueue would
    // merge into the just-completed task and hide the row-count signal).
    cfg.Set("f42.watcher_debounce_seconds", "0");
    async::TaskScheduler sched(&mgr, &cfg);
    cortrix::spc::EnrichRetrySweeper sweeper(*pool_, &sched, /*workers=*/nullptr,
                                             /*config=*/nullptr);

    ASSERT_EQ(sweeper.RunSweepNow("test-ns"), 1);
    auto first = mgr.FindRecentTaskByDocId("test-ns", "doc-dup",
                                           async::kTaskEnrichBackfill, 3600);
    ASSERT_TRUE(first.ok() && first.value().has_value());
    const std::string task_id = first.value()->task_id;

    // Simulate lease expiry while the task is still queued: the doc is due again,
    // but the sweeper must skip it instead of stacking a duplicate.
    r.next_retry_at = 1;
    ASSERT_TRUE(cortrix::spc::UpsertEnrichState(db, r).ok());
    EXPECT_EQ(sweeper.RunSweepNow("test-ns"), 0);
    EXPECT_EQ(mgr.CountAll().value(), 1);

    // Terminal task + still-due doc → enqueue works again.
    ASSERT_TRUE(mgr.MarkProcessing(task_id, 1).ok());
    ASSERT_TRUE(mgr.MarkCompleted(task_id, "doc-dup").ok());
    r.next_retry_at = 1;
    ASSERT_TRUE(cortrix::spc::UpsertEnrichState(db, r).ok());
    EXPECT_EQ(sweeper.RunSweepNow("test-ns"), 1);
    EXPECT_EQ(mgr.CountAll().value(), 2);
}

// §3.7.6 guard must see EVERY live status, with no age cutoff (review of PR #63):
// a task in `cancelling` and a queued task older than any recency window are
// both still active — a duplicate behind either would break the invariant.
TEST_F(SPCPipelineR7Test, EnrichSweeper_GuardSeesCancellingAndOldActiveTasks) {
    sqlite3* db = facade_->store().db_handle();
    ASSERT_NE(db, nullptr);
    auto seed_due = [&](uint64_t block_id, const std::string& doc) {
        cortrix::spc::EnrichStateRow r;
        r.block_id = block_id;
        r.doc_id = doc;
        r.child_id = "c" + std::to_string(block_id);
        r.status = cortrix::spc::kEnrichStatusPendingRetry;
        r.failed_members = "f03";
        r.next_retry_at = 1;
        r.updated_at = 1;
        ASSERT_TRUE(cortrix::spc::UpsertEnrichState(db, r).ok());
    };
    seed_due(921, "doc-cancelling");
    seed_due(922, "doc-old");

    const std::string tasks_db = (tmp_root_ / "tasks5.db").string();
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init(tasks_db).ok());
    cortrix::InMemoryGlobalConfig cfg;
    cfg.Set("f42.watcher_debounce_seconds", "0");
    async::TaskScheduler sched(&mgr, &cfg);
    cortrix::spc::EnrichRetrySweeper sweeper(*pool_, &sched, /*workers=*/nullptr,
                                             /*config=*/nullptr);

    ASSERT_EQ(sweeper.RunSweepNow("test-ns"), 2);
    ASSERT_EQ(mgr.CountAll().value(), 2);

    // doc-cancelling: processing -> cancelling (RequestCancel on a processing row).
    auto t1 = mgr.FindRecentTaskByDocId("test-ns", "doc-cancelling",
                                        async::kTaskEnrichBackfill, 3600);
    ASSERT_TRUE(t1.ok() && t1.value().has_value());
    ASSERT_TRUE(mgr.MarkProcessing(t1.value()->task_id, 1).ok());
    ASSERT_TRUE(mgr.RequestCancel(t1.value()->task_id, nullptr).ok());
    ASSERT_EQ(mgr.GetTask(t1.value()->task_id).value().status,
              std::string(async::task_status::kCancelling));

    // doc-old: still queued, but created far in the past (older than any recency
    // window). Backdate through a second connection; the manager runs WAL so a
    // concurrent writer is fine.
    {
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open(tasks_db.c_str(), &raw), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(raw,
                      "UPDATE tasks SET created_at='2000-01-01T00:00:00.000Z' "
                      "WHERE doc_id='doc-old'", nullptr, nullptr, nullptr),
                  SQLITE_OK);
        sqlite3_close(raw);
    }
    auto old_visible = mgr.FindRecentTaskByDocId("test-ns", "doc-old",
                                                 async::kTaskEnrichBackfill, 3600);
    ASSERT_TRUE(old_visible.ok());
    ASSERT_FALSE(old_visible.value().has_value())
        << "precondition: the recency lookup no longer sees the backdated task";

    // Both docs due again; both still have an active task → nothing enqueued.
    seed_due(921, "doc-cancelling");
    seed_due(922, "doc-old");
    EXPECT_EQ(sweeper.RunSweepNow("test-ns"), 0);
    EXPECT_EQ(mgr.CountAll().value(), 2);
}

// §3.7.6 the dedup lookup must fail CLOSED (review round 2 of PR #63): when
// HasActiveTaskFor cannot answer — a transient task-store read error, SQLITE_BUSY
// under load being the realistic one — the doc must be skipped with its lease
// INTACT. Failing open leases the doc and re-enqueues it, which is precisely the
// duplicate this guard exists to prevent.
TEST_F(SPCPipelineR7Test, EnrichSweeper_DedupLookupFailureFailsClosed) {
    sqlite3* db = facade_->store().db_handle();
    ASSERT_NE(db, nullptr);
    auto seed_due = [&](uint64_t block_id, const std::string& doc) {
        cortrix::spc::EnrichStateRow r;
        r.block_id = block_id;
        r.doc_id = doc;
        r.child_id = "c" + std::to_string(block_id);
        r.status = cortrix::spc::kEnrichStatusPendingRetry;
        r.failed_members = "f03";
        r.next_retry_at = 1;  // long past → due
        r.updated_at = 1;
        ASSERT_TRUE(cortrix::spc::UpsertEnrichState(db, r).ok());
    };
    seed_due(931, "doc-lookupfail");

    const std::string tasks_db = (tmp_root_ / "tasks6.db").string();
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init(tasks_db).ok());
    cortrix::InMemoryGlobalConfig cfg;
    cfg.Set("f42.watcher_debounce_seconds", "0");
    async::TaskScheduler sched(&mgr, &cfg);
    cortrix::spc::EnrichRetrySweeper sweeper(*pool_, &sched, /*workers=*/nullptr,
                                             /*config=*/nullptr);

    ASSERT_EQ(sweeper.RunSweepNow("test-ns"), 1);
    ASSERT_EQ(mgr.CountAll().value(), 1);

    // Break the dedup lookup by renaming the table out from under it, so
    // HasActiveTaskFor's prepare fails. RENAME rather than DROP so the outage can
    // be reversed below and proven transient-safe.
    auto exec_on_tasks_db = [&](const char* sql) {
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open(tasks_db.c_str(), &raw), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(raw, sql, nullptr, nullptr, nullptr), SQLITE_OK);
        sqlite3_close(raw);
    };
    exec_on_tasks_db("ALTER TABLE tasks RENAME TO tasks_hidden");

    // Lease expiry while the lookup is broken.
    seed_due(931, "doc-lookupfail");
    sweeper.RunSweepNow("test-ns");

    // THE discriminating assertion. RunSweepNow returns 0 in BOTH builds here —
    // once the table is gone Enqueue fails too — so the return value proves
    // nothing about which behaviour ran. What separates them is the LEASE, which
    // lives in the namespace store and is untouched by the rename: failing open
    // consumes it (next_retry_at jumps to now+600); failing closed leaves the doc
    // due at 1. Do not weaken this to a return-value check.
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state "
                       "WHERE doc_id='doc-lookupfail' AND next_retry_at = 1"), 1)
        << "lease was consumed on an unanswerable dedup lookup — guard failed open";

    // Restore. The outage must have cost nothing: the original task is still the
    // only one, and the guard now skips for the right reason.
    exec_on_tasks_db("ALTER TABLE tasks_hidden RENAME TO tasks");
    EXPECT_EQ(sweeper.RunSweepNow("test-ns"), 0);
    EXPECT_EQ(mgr.CountAll().value(), 1) << "outage left a duplicate behind";

    // And nothing was lost: once that task goes terminal the doc enqueues again.
    auto t = mgr.FindRecentTaskByDocId("test-ns", "doc-lookupfail",
                                       async::kTaskEnrichBackfill, 3600);
    ASSERT_TRUE(t.ok() && t.value().has_value());
    ASSERT_TRUE(mgr.MarkProcessing(t.value()->task_id, 1).ok());
    ASSERT_TRUE(mgr.MarkCompleted(t.value()->task_id, "doc-lookupfail").ok());
    seed_due(931, "doc-lookupfail");
    EXPECT_EQ(sweeper.RunSweepNow("test-ns"), 1);
    EXPECT_EQ(mgr.CountAll().value(), 2);
}

// §3.7.6 the at-most-one-active invariant must hold under CONCURRENT sweeps
// (review round 3 of PR #63). RunSweepNow has two production callers — the timer
// thread and the backfill ops route — and the per-doc guard spans
// HasActiveTaskFor → LeaseDocRetries → Enqueue with no lock held across them, so
// without serialization both sweeps can observe "no active task" for the same doc
// and both enqueue. Debounce is disabled here exactly as the review asked, so the
// sweeper-side guard is the only thing under test.
TEST_F(SPCPipelineR7Test, EnrichSweeper_ConcurrentSweepsCreateOneTask) {
    sqlite3* db = facade_->store().db_handle();
    ASSERT_NE(db, nullptr);

    const std::string tasks_db = (tmp_root_ / "tasks7.db").string();
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init(tasks_db).ok());
    cortrix::InMemoryGlobalConfig cfg;
    // Review's own repro condition: with the debounce on, the loser's Enqueue
    // merges into the winner's row and hides whether the guard did anything.
    cfg.Set("f42.watcher_debounce_seconds", "0");
    async::TaskScheduler sched(&mgr, &cfg);
    cortrix::spc::EnrichRetrySweeper sweeper(*pool_, &sched, /*workers=*/nullptr,
                                             /*config=*/nullptr);

    auto seed_due = [&](uint64_t block_id, const std::string& doc) {
        cortrix::spc::EnrichStateRow r;
        r.block_id = block_id;
        r.doc_id = doc;
        r.child_id = "c" + std::to_string(block_id);
        r.status = cortrix::spc::kEnrichStatusPendingRetry;
        r.failed_members = "f03";
        r.next_retry_at = 1;  // long past → due
        r.updated_at = 1;
        ASSERT_TRUE(cortrix::spc::UpsertEnrichState(db, r).ok());
    };

    // Counts rows in the TASKS db (the fixture's CountSql reads the namespace
    // store instead), which is where a duplicate would actually appear.
    auto count_tasks_for = [&](const std::string& doc) -> int {
        sqlite3* raw = nullptr;
        EXPECT_EQ(sqlite3_open(tasks_db.c_str(), &raw), SQLITE_OK);
        sqlite3_stmt* st = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(raw,
                      "SELECT COUNT(*) FROM tasks"
                      " WHERE namespace_id=?1 AND doc_id=?2 AND task_type=?3",
                      -1, &st, nullptr),
                  SQLITE_OK);
        sqlite3_bind_text(st, 1, "test-ns", -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, doc.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 3, async::kTaskEnrichBackfill);
        int n = (sqlite3_step(st) == SQLITE_ROW) ? sqlite3_column_int(st, 0) : -1;
        sqlite3_finalize(st);
        sqlite3_close(raw);
        return n;
    };

    // Each round uses a fresh doc: the previous round's doc is leased 600s
    // forward, so exactly one doc is due per round and the signal stays clean.
    // Repeated because the interleaving is probabilistic — one round proves
    // nothing, and the defect-injection run below is what pins the count down.
    constexpr int kRounds = 120;
    for (int round = 0; round < kRounds; ++round) {
        const std::string doc = "doc-race-" + std::to_string(round);
        seed_due(940 + static_cast<uint64_t>(round), doc);

        // Barrier, not sleep: both threads spin until each has arrived, so they
        // enter RunSweepNow as close together as the scheduler allows.
        std::atomic<int> arrived{0};
        std::atomic<bool> go{false};
        int r1 = -1, r2 = -1;
        auto body = [&](int* out) {
            arrived.fetch_add(1, std::memory_order_release);
            while (!go.load(std::memory_order_acquire)) {
            }
            // Single-namespace form = the shape the backfill route calls.
            *out = sweeper.RunSweepNow("test-ns");
        };
        std::thread t1(body, &r1);
        std::thread t2(body, &r2);
        while (arrived.load(std::memory_order_acquire) < 2) {
        }
        go.store(true, std::memory_order_release);
        t1.join();
        t2.join();

        // THE discriminating assertion: the row count in the tasks table. The
        // return value alone is not enough — the debounce merge branch also
        // counts toward `enqueued`, so a returned 1 can still hide a second row.
        ASSERT_EQ(count_tasks_for(doc), 1)
            << "round " << round << ": concurrent sweeps created "
            << count_tasks_for(doc) << " backfill tasks for " << doc;
        // Exactly one sweep did the work; the other skipped without enqueueing.
        ASSERT_EQ(r1 + r2, 1) << "round " << round << ": r1=" << r1 << " r2=" << r2;
    }
}

// ============================================================
// SparseIndexRegistry (Q4 F40) path.
// ============================================================

// With the sparse registry wired, the L3 embed switches to EmbedBatchWithSparse and
// the write phase persists each child's sparse_vec + indexes it. Exercises:
//   - the sparse_registry_ != nullptr branch in Stage 4 (EmbedBatchWithSparse);
//   - the per-child WriteSparseVec + GetOrOpen + sparse->Add branch in the write loop.
// Assert via blocks.sparse_vec being non-null for child rows.
TEST_F(SPCPipelineR7Test, SparseRegistry_PersistsSparseVecForChildren) {
    cortrix::retrieval::SparseIndexRegistry registry(/*data_dir=*/"");  // in-memory per-NS
    pipeline_->SetSparseIndexRegistry(&registry);

    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    int rc = pipeline_->Process(*task, *facade_);
    ASSERT_EQ(rc, 0) << task->error_message;
    EXPECT_EQ(task->stage, SPCStage::kDone);

    // sparse_vec persisted on at least one child row (the F40 write branch ran).
    EXPECT_GT(CountSql("SELECT COUNT(*) FROM blocks WHERE child_id IS NOT NULL "
                       "AND child_id != '' AND sparse_vec IS NOT NULL"), 0);

    pipeline_->SetSparseIndexRegistry(nullptr);  // reset is a valid no-op
}

// Sparse registry on the L2 path: L2 skips embedding entirely, so EmbedBatchWithSparse
// is NOT called and no sparse_vec is written — the sparse branch is gated behind
// level>=3. Covers the "registry set but level<3" arm (sparse path not taken).
TEST_F(SPCPipelineR7Test, SparseRegistry_L2_NoSparseVecWritten) {
    cortrix::retrieval::SparseIndexRegistry registry("");
    pipeline_->SetSparseIndexRegistry(&registry);

    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 2;
    int rc = pipeline_->Process(*task, *facade_);
    ASSERT_EQ(rc, 0) << task->error_message;

    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM blocks WHERE sparse_vec IS NOT NULL"), 0);
    EXPECT_GT(BlocksOf(doc_id).size(), 0u);
}

// Both seams together (chain + sparse) on L3 — the realistic production wiring; makes
// sure the interleaved write-phase branches (WriteEnrichment + WriteContextualized +
// WriteSparseVec + WriteScore for the SAME child row) all run without conflict.
TEST_F(SPCPipelineR7Test, ChainAndSparse_Combined_L3_AllPersisted) {
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());
    chain.Append(std::make_shared<FakeContextualEnricher>());
    pipeline_->SetEnricherChain(&chain);
    cortrix::retrieval::SparseIndexRegistry registry("");
    pipeline_->SetSparseIndexRegistry(&registry);

    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    int rc = pipeline_->Process(*task, *facade_);
    ASSERT_EQ(rc, 0) << task->error_message;

    EXPECT_GT(CountSql("SELECT COUNT(*) FROM blocks WHERE enriched_score > 0"), 0);
    EXPECT_GT(CountSql("SELECT COUNT(*) FROM blocks WHERE child_id IS NOT NULL "
                       "AND child_id != '' AND sparse_vec IS NOT NULL"), 0);
    EXPECT_GT(CountSql("SELECT COUNT(*) FROM blocks WHERE semantic_score IS NOT NULL"), 0);
}

// ============================================================
// F38 hype embed-failure degrade (F38-8): when the embedder is asked to embed the
// hype question texts and fails, the hype blocks are dropped (non-fatal) but the doc
// still writes. We can't make the stub embedder fail directly, so instead we verify
// the symmetric guard: a chain whose F38 produces questions but the doc is L3 with a
// vector-add failure rolls everything back (the hype vec_points are part of the same
// AddPoints set). This exercises the AddPoints-failure rollback WITH hype blocks in
// the write set.
// ============================================================
TEST_F(SPCPipelineR7Test, EnricherChainHype_VecAddFailure_RollsBackAll) {
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());
    chain.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, MakeHypeLlm(), nullptr));
    pipeline_->SetEnricherChain(&chain);

    fake_index_->set_add_should_fail(true);  // force AddPoints to fail

    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    int rc = pipeline_->Process(*task, *facade_);
    EXPECT_EQ(rc, -1);
    EXPECT_EQ(task->stage, SPCStage::kError);
    EXPECT_NE(task->error_message.find("AddPoints"), std::string::npos);
    EXPECT_EQ(BlocksOf(doc_id).size(), 0u);  // rolled back incl. hype + META blocks
}

// ---------------------------------------------------------------------------
// Sweeper liveness and accounting (issues #145, #149). Each test below is first
// run against the unmodified sweeper and must FAIL there; the fix makes it pass,
// and removing the fix must make it fail again (defect re-injection).
// ---------------------------------------------------------------------------

// #149: documents skipped by the active-task guard keep the front of the
// due-ordering because the skip happens before the lease advances next_retry_at.
// With more skipped documents than the per-sweep cap, every other document is
// starved. Seeded so the stuck documents are strictly earlier in the ordering
// (due=1 vs due=2) — this does not depend on how SQLite breaks ties.
TEST_F(SPCPipelineR7Test, EnrichSweeper_StarvationThresholdServesHealthyDocs) {
    sqlite3* db = facade_->store().db_handle();
    ASSERT_NE(db, nullptr);
    auto seed = [&](uint64_t block_id, const std::string& doc, int64_t due) {
        cortrix::spc::EnrichStateRow r;
        r.block_id = block_id;
        r.doc_id = doc;
        r.child_id = "c" + std::to_string(block_id);
        r.status = cortrix::spc::kEnrichStatusPendingRetry;
        r.failed_members = "f03";
        r.next_retry_at = due;
        r.updated_at = 1;
        ASSERT_TRUE(cortrix::spc::UpsertEnrichState(db, r).ok());
    };
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks_starve.db").string()).ok());
    cortrix::InMemoryGlobalConfig cfg;
    cfg.Set("f42.watcher_debounce_seconds", "0");
    async::TaskScheduler sched(&mgr, &cfg);

    // 40 stuck documents: due first, each already holding a queued backfill task.
    for (int i = 0; i < 40; ++i) {
        char name[32];
        std::snprintf(name, sizeof name, "doc-stuck-%02d", i);
        seed(2000 + i, name, /*due=*/1);
        async::SubmitRequest req;
        req.namespace_id = "test-ns";
        req.doc_id = name;
        req.content_hash = name;
        req.filename = "enrich-backfill";
        req.task_type = async::kTaskEnrichBackfill;
        ASSERT_TRUE(sched.Enqueue(req).ok());
    }
    ASSERT_EQ(mgr.CountAll().value(), 40);
    // 10 healthy documents: due, no task.
    for (int i = 0; i < 10; ++i) {
        char name[32];
        std::snprintf(name, sizeof name, "doc-healthy-%02d", i);
        seed(3000 + i, name, /*due=*/2);
    }

    cortrix::spc::EnrichRetrySweeper sweeper(*pool_, &sched, /*workers=*/nullptr,
                                             /*config=*/nullptr);
    // Every healthy document gets a task in ONE sweep. Shipped: the 32-document
    // batch is filled entirely by stuck documents, so this returns 0.
    EXPECT_EQ(sweeper.RunSweepNow("test-ns"), 10);
    EXPECT_EQ(mgr.CountAll().value(), 50);
}

// #149, operator path: the backfill route makes every pending row due "now" and
// sweeps immediately. If that flatten also rewrites the rows that were just
// swept, every document's due time is equal again on the next call and the same
// first 32 win every time. With tasks completing between calls and repairs
// failing (rows stay pending), 18 of 50 documents never receive a task.
// The flatten is the store function the route calls.
TEST_F(SPCPipelineR7Test, EnrichSweeper_OperatorStormReachesEveryDoc) {
    sqlite3* db = facade_->store().db_handle();
    ASSERT_NE(db, nullptr);
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    for (int i = 0; i < 50; ++i) {
        char name[32];
        std::snprintf(name, sizeof name, "doc-storm-%02d", i);
        cortrix::spc::EnrichStateRow r;
        r.block_id = 4000 + i;
        r.doc_id = name;
        r.child_id = "c" + std::to_string(4000 + i);
        r.status = cortrix::spc::kEnrichStatusPendingRetry;
        r.failed_members = "f03";
        r.next_retry_at = now - 100 + i;  // all due, distinct
        r.updated_at = 1;
        ASSERT_TRUE(cortrix::spc::UpsertEnrichState(db, r).ok());
    }
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks_storm.db").string()).ok());
    cortrix::InMemoryGlobalConfig cfg;
    cfg.Set("f42.watcher_debounce_seconds", "0");
    async::TaskScheduler sched(&mgr, &cfg);
    cortrix::spc::EnrichRetrySweeper sweeper(*pool_, &sched, /*workers=*/nullptr,
                                             /*config=*/nullptr);

    auto flatten_like_the_route = [&](int64_t at) {
        auto r = cortrix::spc::MakeAllPendingDueNow(db, at);  // what the route calls
        ASSERT_TRUE(r.ok()) << r.status().message();
    };
    // A second connection to the task database, as test_task_scheduler does:
    // the worker "ran and failed the repair", so tasks go terminal while the
    // ledger rows stay pending.
    const std::string tasks_path = (tmp_root_ / "tasks_storm.db").string();
    auto complete_all_tasks = [&]() {
        sqlite3* probe = nullptr;
        ASSERT_EQ(sqlite3_open(tasks_path.c_str(), &probe), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(probe,
            "UPDATE tasks SET status='completed' WHERE status='queued'",
            nullptr, nullptr, nullptr), SQLITE_OK) << sqlite3_errmsg(probe);
        sqlite3_close(probe);
    };
    auto distinct_docs_with_a_task = [&]() -> int {
        sqlite3* probe = nullptr;
        if (sqlite3_open(tasks_path.c_str(), &probe) != SQLITE_OK) return -1;
        sqlite3_stmt* st = nullptr;
        int n = -1;
        if (sqlite3_prepare_v2(probe, "SELECT COUNT(DISTINCT doc_id) FROM tasks",
                               -1, &st, nullptr) == SQLITE_OK &&
            sqlite3_step(st) == SQLITE_ROW) {
            n = sqlite3_column_int(st, 0);
        }
        sqlite3_finalize(st);
        sqlite3_close(probe);
        return n;
    };

    for (int round = 0; round < 3; ++round) {
        flatten_like_the_route(now + round);
        sweeper.RunSweepNow("test-ns");
        complete_all_tasks();
    }
    // After three operator calls every document has been given at least one task.
    EXPECT_EQ(distinct_docs_with_a_task(), 50);
}

// #145: a submission that merges into a just-completed task created nothing.
// The sweeper must not count it and must not keep the 600 s lease it took.
// Default debounce window (5 s) — that is the shipped configuration under which
// the merge happens.
TEST_F(SPCPipelineR7Test, EnrichSweeper_CountsOnlyCreatedTasksAndReturnsLease) {
    sqlite3* db = facade_->store().db_handle();
    ASSERT_NE(db, nullptr);
    cortrix::spc::EnrichStateRow r;
    r.block_id = 5001;
    r.doc_id = "doc-merge";
    r.child_id = "c5001";
    r.status = cortrix::spc::kEnrichStatusPendingRetry;
    r.failed_members = "f03";
    r.next_retry_at = 1;
    r.updated_at = 1;
    ASSERT_TRUE(cortrix::spc::UpsertEnrichState(db, r).ok());

    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks_merge.db").string()).ok());
    cortrix::InMemoryGlobalConfig cfg;  // default debounce: 5 s
    async::TaskScheduler sched(&mgr, &cfg);
    cortrix::spc::EnrichRetrySweeper sweeper(*pool_, &sched, /*workers=*/nullptr,
                                             /*config=*/nullptr);

    ASSERT_EQ(sweeper.RunSweepNow("test-ns"), 1);
    auto first = mgr.FindRecentTaskByDocId("test-ns", "doc-merge",
                                           async::kTaskEnrichBackfill, 3600);
    ASSERT_TRUE(first.ok() && first.value().has_value());
    const std::string task_id = first.value()->task_id;
    ASSERT_TRUE(mgr.MarkProcessing(task_id, 1).ok());
    ASSERT_TRUE(mgr.MarkCompleted(task_id, "doc-merge").ok());

    // Row due again within the debounce window of the completed task.
    r.next_retry_at = 1;
    ASSERT_TRUE(cortrix::spc::UpsertEnrichState(db, r).ok());
    const int64_t before = static_cast<int64_t>(std::time(nullptr));
    // Shipped: the submission merges into the completed task, is counted as 1,
    // and the row is leased to now+600 although no task exists.
    EXPECT_EQ(sweeper.RunSweepNow("test-ns"), 0);
    EXPECT_EQ(mgr.CountAll().value(), 1) << "no second task should exist";
    EXPECT_EQ(CountSql(("SELECT COUNT(*) FROM enrich_state WHERE doc_id='doc-merge'"
                        " AND next_retry_at <= " + std::to_string(before + 5)).c_str()), 1)
        << "lease must be returned when nothing was created";
}

// ---------------------------------------------------------------------------
// Attempt accounting and the audit guard (the remaining half of #62). Each test
// is first run against the unmodified worker/audit and must FAIL there.
// ---------------------------------------------------------------------------

namespace {
// Rows of one document as (block_id, status, attempts, child_id, last_error).
// last_error is NULL on ok rows; both text columns are read NULL-safe.
struct LedgerRow {
    uint64_t block_id = 0;
    std::string status;
    int attempts = 0;
    std::string child_id;
    std::string last_error;
};
std::vector<LedgerRow> LedgerOf(sqlite3* db, const std::string& doc_id) {
    std::vector<LedgerRow> out;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db,
            "SELECT block_id, status, attempts, child_id, last_error FROM enrich_state"
            " WHERE doc_id=?1 ORDER BY block_id",
            -1, &st, nullptr) != SQLITE_OK) return out;
    sqlite3_bind_text(st, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT);
    auto text = [&](int col) {
        const unsigned char* t = sqlite3_column_text(st, col);
        return std::string(t ? reinterpret_cast<const char*>(t) : "");
    };
    while (sqlite3_step(st) == SQLITE_ROW) {
        LedgerRow r;
        r.block_id = static_cast<uint64_t>(sqlite3_column_int64(st, 0));
        r.status = text(1);
        r.attempts = sqlite3_column_int(st, 2);
        r.child_id = text(3);
        r.last_error = text(4);
        out.push_back(std::move(r));
    }
    sqlite3_finalize(st);
    return out;
}
void SetLedger(sqlite3* db, uint64_t block_id, const char* status, int attempts) {
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db,
        "UPDATE enrich_state SET status=?1, attempts=?2, next_retry_at=NULL WHERE block_id=?3",
        -1, &st, nullptr), SQLITE_OK);
    sqlite3_bind_text(st, 1, status, -1, SQLITE_STATIC);
    sqlite3_bind_int(st, 2, attempts);
    sqlite3_bind_int64(st, 3, static_cast<sqlite3_int64>(block_id));
    ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
    sqlite3_finalize(st);
}
}  // namespace

// A post-call storage failure (the vector add) fails the task after the provider
// was called. The attempt must already be counted; the shipped flip never runs
// on this path, so shipped leaves attempts at 0 and the cap is unreachable.
TEST_F(SPCPipelineR7Test, EnrichBackfill_ChargeSurvivesPostCallWriteFailure) {
    auto failing_llm = std::make_shared<llm::MockLlmClient>();
    llm::ChatCompletionResponse fail;
    fail.status = Status::Unavailable("LLM_TRANSPORT: synthetic burst");
    EXPECT_CALL(*failing_llm, Chat(_, _)).WillRepeatedly(Return(fail));
    cortrix::spc::EnricherChain broken;
    broken.Append(std::make_shared<FailingSummaryEnricher>());
    broken.Append(std::make_shared<FailingContextualEnricher>());
    broken.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, failing_llm, nullptr));
    pipeline_->SetEnricherChain(&broken);
    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    pipeline_->SetEnricherChain(nullptr);
    sqlite3* db = facade_->store().db_handle();
    ASSERT_FALSE(LedgerOf(db, doc_id).empty());

    cortrix::spc::EnricherChain working;
    working.Append(std::make_shared<FakeSummaryEnricher>());
    working.Append(std::make_shared<FakeContextualEnricher>());
    working.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, MakeHypeLlm(), nullptr));
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks_charge1.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker worker(*pool_, &working, *embedder_, &mgr);
    // The ingest wrote the document's parent rows and its document-level
    // full-text row long before this repair; a failed repair must not take them.
    const std::string parents_sql = "SELECT COUNT(*) FROM parents WHERE doc_id='" + doc_id + "'";
    const std::string fts_sql = "SELECT COUNT(*) FROM doc_fts5_index WHERE doc_id='" + doc_id + "'";
    const int parents_before = CountSql(parents_sql.c_str());
    const int fts_before = CountSql(fts_sql.c_str());
    ASSERT_GT(parents_before, 0) << "positive control: the ingest left parent rows";
    ASSERT_GT(fts_before, 0) << "positive control: the ingest left the full-text row";
    fake_index_->set_add_should_fail(true);  // the vector add fails after the provider ran
    async::TaskInfo t; t.task_id = 1; t.namespace_id = "test-ns"; t.doc_id = doc_id;
    EXPECT_FALSE(worker.ProcessTask(t).ok());
    fake_index_->set_add_should_fail(false);

    for (const auto& r : LedgerOf(db, doc_id)) {
        EXPECT_EQ(r.status, cortrix::spc::kEnrichStatusPendingRetry);
        EXPECT_EQ(r.attempts, 1) << "block " << r.block_id;
    }
    // The rollback compensates only what the repair itself wrote: the parents and
    // the full-text row belong to the committed ingest and survive.
    EXPECT_EQ(CountSql(parents_sql.c_str()), parents_before)
        << "a failed repair must not delete the document's parent rows";
    EXPECT_EQ(CountSql(fts_sql.c_str()), fts_before)
        << "a failed repair must not delete the document's full-text row";
}

// Rows whose chunk no longer exists are never repaired and, shipped, never
// counted either — due for ever. The entry charge bounds them: one over the
// flip's cap, then terminal.
TEST_F(SPCPipelineR7Test, EnrichBackfill_ChargeBoundsStaleRows) {
    auto failing_llm = std::make_shared<llm::MockLlmClient>();
    llm::ChatCompletionResponse fail;
    fail.status = Status::Unavailable("LLM_TRANSPORT: synthetic burst");
    EXPECT_CALL(*failing_llm, Chat(_, _)).WillRepeatedly(Return(fail));
    cortrix::spc::EnricherChain broken;
    broken.Append(std::make_shared<FailingSummaryEnricher>());
    broken.Append(std::make_shared<FailingContextualEnricher>());
    broken.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, failing_llm, nullptr));
    pipeline_->SetEnricherChain(&broken);
    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    pipeline_->SetEnricherChain(nullptr);
    sqlite3* db = facade_->store().db_handle();
    const size_t rows = LedgerOf(db, doc_id).size();
    ASSERT_GT(rows, 0u);
    ASSERT_EQ(facade_->store().block_delete_by_doc(doc_id), 0);  // chunks gone, ledger kept

    cortrix::spc::EnricherChain working;
    working.Append(std::make_shared<FakeSummaryEnricher>());
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks_stale.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker worker(*pool_, &working, *embedder_, &mgr);
    async::TaskInfo t; t.task_id = 1; t.namespace_id = "test-ns"; t.doc_id = doc_id;
    // The entry bound is one over the flip's cap: nine deliveries count and stay
    // pending (no flip ever reaches a stale row), the tenth gives up.
    for (int i = 0; i < 9; ++i) ASSERT_TRUE(worker.ProcessTask(t).ok());
    auto ledger = LedgerOf(db, doc_id);
    ASSERT_EQ(ledger.size(), rows);
    for (const auto& r : ledger) {
        EXPECT_EQ(r.status, cortrix::spc::kEnrichStatusPendingRetry) << "block " << r.block_id;
        EXPECT_EQ(r.attempts, 9) << "block " << r.block_id;
    }
    ASSERT_TRUE(worker.ProcessTask(t).ok());
    ledger = LedgerOf(db, doc_id);
    for (const auto& r : ledger) {
        EXPECT_EQ(r.status, cortrix::spc::kEnrichStatusFailedPermanent) << "block " << r.block_id;
        EXPECT_EQ(r.attempts, 10) << "block " << r.block_id;
    }
    auto due = cortrix::spc::ListDueDocs(db, /*now=*/32503680000LL, 100);
    ASSERT_TRUE(due.ok());
    EXPECT_TRUE(due.value().empty());
}

// A handler that throws out of ProcessTask (a provider client raising instead
// of returning a status) leaves no flip. The charge must already be durable.
TEST_F(SPCPipelineR7Test, EnrichBackfill_ChargeDurableAcrossHandlerCrash) {
    auto failing_llm = std::make_shared<llm::MockLlmClient>();
    llm::ChatCompletionResponse fail;
    fail.status = Status::Unavailable("LLM_TRANSPORT: synthetic burst");
    EXPECT_CALL(*failing_llm, Chat(_, _)).WillRepeatedly(Return(fail));
    cortrix::spc::EnricherChain broken;
    broken.Append(std::make_shared<FailingSummaryEnricher>());
    broken.Append(std::make_shared<FailingContextualEnricher>());
    broken.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, failing_llm, nullptr));
    pipeline_->SetEnricherChain(&broken);
    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    pipeline_->SetEnricherChain(nullptr);
    sqlite3* db = facade_->store().db_handle();

    auto throwing_llm = std::make_shared<llm::MockLlmClient>();
    EXPECT_CALL(*throwing_llm, Chat(_, _))
        .WillRepeatedly(::testing::Throw(std::runtime_error("provider client raised")));
    cortrix::spc::EnricherChain crashing;
    crashing.Append(std::make_shared<FakeSummaryEnricher>());
    crashing.Append(std::make_shared<FakeContextualEnricher>());
    crashing.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, throwing_llm, nullptr));
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks_crash.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker worker(*pool_, &crashing, *embedder_, &mgr);
    async::TaskInfo t; t.task_id = 1; t.namespace_id = "test-ns"; t.doc_id = doc_id;
    EXPECT_ANY_THROW(worker.ProcessTask(t));

    for (const auto& r : LedgerOf(db, doc_id)) {
        EXPECT_EQ(r.status, cortrix::spc::kEnrichStatusPendingRetry);
        EXPECT_EQ(r.attempts, 1) << "block " << r.block_id;
    }
}

// A row that has spent its attempts and whose next delivery dies before the flip
// is not given up on by the entry charge: the bound is one over the cap, so the
// delivery after that can still heal it. Shipped, the count never moved on a
// crashed delivery at all.
TEST_F(SPCPipelineR7Test, EnrichBackfill_ChargeAtCapLeavesOneGraceDelivery) {
    auto failing_llm = std::make_shared<llm::MockLlmClient>();
    llm::ChatCompletionResponse fail;
    fail.status = Status::Unavailable("LLM_TRANSPORT: synthetic burst");
    EXPECT_CALL(*failing_llm, Chat(_, _)).WillRepeatedly(Return(fail));
    cortrix::spc::EnricherChain broken;
    broken.Append(std::make_shared<FailingSummaryEnricher>());
    broken.Append(std::make_shared<FailingContextualEnricher>());
    broken.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, failing_llm, nullptr));
    pipeline_->SetEnricherChain(&broken);
    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    pipeline_->SetEnricherChain(nullptr);
    sqlite3* db = facade_->store().db_handle();
    auto ledger = LedgerOf(db, doc_id);
    ASSERT_FALSE(ledger.empty());
    for (const auto& r : ledger) SetLedger(db, r.block_id, cortrix::spc::kEnrichStatusPendingRetry, 8);

    auto throwing_llm = std::make_shared<llm::MockLlmClient>();
    EXPECT_CALL(*throwing_llm, Chat(_, _))
        .WillRepeatedly(::testing::Throw(std::runtime_error("provider client raised")));
    cortrix::spc::EnricherChain crashing;
    crashing.Append(std::make_shared<FakeSummaryEnricher>());
    crashing.Append(std::make_shared<FakeContextualEnricher>());
    crashing.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, throwing_llm, nullptr));
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks_grace.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker crasher(*pool_, &crashing, *embedder_, &mgr);
    async::TaskInfo t; t.task_id = 1; t.namespace_id = "test-ns"; t.doc_id = doc_id;
    EXPECT_ANY_THROW(crasher.ProcessTask(t));  // ninth delivery dies before the flip
    for (const auto& r : LedgerOf(db, doc_id)) {
        EXPECT_EQ(r.status, cortrix::spc::kEnrichStatusPendingRetry)
            << "block " << r.block_id << ": the entry charge must not give up at the cap";
        EXPECT_EQ(r.attempts, 9) << "block " << r.block_id;
    }

    cortrix::spc::EnricherChain working;
    working.Append(std::make_shared<FakeSummaryEnricher>());
    working.Append(std::make_shared<FakeContextualEnricher>());
    working.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, MakeHypeLlm(), nullptr));
    cortrix::spc::EnrichBackfillWorker healer(*pool_, &working, *embedder_, &mgr);
    ASSERT_TRUE(healer.ProcessTask(t).ok());  // the one grace delivery heals it
    for (const auto& r : LedgerOf(db, doc_id)) {
        EXPECT_EQ(r.status, cortrix::spc::kEnrichStatusOk) << "block " << r.block_id;
        EXPECT_EQ(r.attempts, 10) << "block " << r.block_id;
    }
}

// The audit re-owes a missing artifact without resetting the counter, and gives
// up at the cap instead of resurrecting a row that already spent its attempts.
TEST_F(SPCPipelineR7Test, EnrichAudit_KeepsAttemptsAndGivesUpAtCap) {
    auto failing_llm = std::make_shared<llm::MockLlmClient>();
    llm::ChatCompletionResponse fail;
    fail.status = Status::Unavailable("LLM_TRANSPORT: synthetic burst");
    EXPECT_CALL(*failing_llm, Chat(_, _)).WillRepeatedly(Return(fail));
    cortrix::spc::EnricherChain broken;
    broken.Append(std::make_shared<FailingSummaryEnricher>());
    pipeline_->SetEnricherChain(&broken);
    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    pipeline_->SetEnricherChain(nullptr);
    sqlite3* db = facade_->store().db_handle();
    auto ledger = LedgerOf(db, doc_id);
    ASSERT_FALSE(ledger.empty());
    const uint64_t a = ledger[0].block_id;

    // Said done at attempts 5, score still missing → re-owed, count kept.
    SetLedger(db, a, cortrix::spc::kEnrichStatusOk, 5);
    auto synth = cortrix::spc::SynthesizeEnrichAuditRows(db, {"f03"}, /*now=*/1000);
    ASSERT_TRUE(synth.ok()) << synth.status().message();
    EXPECT_EQ(synth.value(), 1);
    auto after = LedgerOf(db, doc_id);
    ASSERT_FALSE(after.empty());
    EXPECT_EQ(after[0].status, cortrix::spc::kEnrichStatusPendingRetry);
    EXPECT_EQ(after[0].attempts, 5) << "the audit observes, it does not deliver";

    // Same row, attempts spent → given up on instead of resurrected.
    SetLedger(db, a, cortrix::spc::kEnrichStatusOk, 8);
    synth = cortrix::spc::SynthesizeEnrichAuditRows(db, {"f03"}, /*now=*/1001);
    ASSERT_TRUE(synth.ok()) << synth.status().message();
    after = LedgerOf(db, doc_id);
    ASSERT_FALSE(after.empty());
    EXPECT_EQ(after[0].status, cortrix::spc::kEnrichStatusFailedPermanent);
    EXPECT_EQ(after[0].attempts, 8);
}

// An unavailable head member: the worker drops it from the debt without writing,
// the audit re-owes it on every operator call. Shipped, the counter is reset to
// 0 each time and the row cycles for ever; now it climbs and gives up at the cap.
TEST_F(SPCPipelineR7Test, EnrichAudit_UnavailableHeadMemberTerminates) {
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<UnavailableHeadEnricher>());
    chain.Append(std::make_shared<FakeContextualEnricher>());
    chain.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, MakeHypeLlm(), nullptr));
    ASSERT_TRUE(chain.AnyAvailable());
    pipeline_->SetEnricherChain(&chain);
    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    pipeline_->SetEnricherChain(nullptr);
    sqlite3* db = facade_->store().db_handle();

    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks_null.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker worker(*pool_, &chain, *embedder_, &mgr);
    async::TaskInfo t; t.task_id = 1; t.namespace_id = "test-ns"; t.doc_id = doc_id;
    const std::unordered_set<std::string> members{"f03", "f35", "f38"};
    int last_synth = -1;
    for (int lap = 1; lap <= 10; ++lap) {
        auto synth = cortrix::spc::SynthesizeEnrichAuditRows(db, members, 1000 + lap);
        ASSERT_TRUE(synth.ok()) << synth.status().message();
        last_synth = synth.value();
        ASSERT_TRUE(worker.ProcessTask(t).ok());
    }
    auto ledger = LedgerOf(db, doc_id);
    ASSERT_FALSE(ledger.empty());
    for (const auto& r : ledger) {
        EXPECT_EQ(r.status, cortrix::spc::kEnrichStatusFailedPermanent) << "block " << r.block_id;
        EXPECT_EQ(r.attempts, 8) << "block " << r.block_id;
    }
    EXPECT_EQ(last_synth, 0) << "a terminal row must not be re-owed";
}

// A chunk whose provider work is complete and only the index label is missing
// is re-owed and healed in one lap, keeping its count — including at the cap,
// where a provider failure would have been given up on. The repair calls no
// provider: the point is re-added from the stored vector.
TEST_F(SPCPipelineR7Test, EnrichAudit_LabelOnlyMissHealsAndIsExemptAtCap) {
    auto f35 = std::make_shared<CountingContextualEnricher>();
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());
    chain.Append(f35);
    chain.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, MakeHypeLlm(), nullptr));
    pipeline_->SetEnricherChain(&chain);
    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    pipeline_->SetEnricherChain(nullptr);
    sqlite3* db = facade_->store().db_handle();
    auto ledger = LedgerOf(db, doc_id);
    ASSERT_FALSE(ledger.empty());
    ASSERT_GT(CountSql("SELECT COUNT(*) FROM contextual_vec_labels"), 0);
    const int calls_after_ingest = f35->calls.load();
    ASSERT_GT(calls_after_ingest, 0) << "positive control: ingest called the provider";
    auto drop_label = [&](uint64_t block_id) {
        sqlite3_stmt* st = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(db, "DELETE FROM contextual_vec_labels WHERE block_id=?1",
                                     -1, &st, nullptr), SQLITE_OK);
        sqlite3_bind_int64(st, 1, static_cast<sqlite3_int64>(block_id));
        ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
        sqlite3_finalize(st);
    };
    const uint64_t a = ledger[0].block_id;
    const uint64_t ctx_label = cortrix::spc::DeriveContextualVecLabel(ledger[0].child_id);
    auto label_adds = [&]() {
        const auto& ids = fake_index_->added_ids();
        return static_cast<int>(std::count(ids.begin(), ids.end(), ctx_label));
    };
    const std::unordered_set<std::string> members{"f03", "f35", "f38"};
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks_label.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker worker(*pool_, &chain, *embedder_, &mgr);
    async::TaskInfo t; t.task_id = 1; t.namespace_id = "test-ns"; t.doc_id = doc_id;
    // block_id is a 64-bit hash stored as a signed INTEGER; format it signed, or a
    // value with the top bit set becomes an out-of-range literal that matches nothing.
    const std::string label_sql =
        "SELECT COUNT(*) FROM contextual_vec_labels WHERE block_id=" +
        std::to_string(static_cast<int64_t>(a));

    // Below the cap: re-owed with its count kept, healed in one delivery.
    drop_label(a); SetLedger(db, a, cortrix::spc::kEnrichStatusOk, 3);
    int adds = label_adds();
    auto synth = cortrix::spc::SynthesizeEnrichAuditRows(db, members, 1000);
    ASSERT_TRUE(synth.ok()) << synth.status().message();
    EXPECT_EQ(synth.value(), 1);
    ASSERT_TRUE(worker.ProcessTask(t).ok());
    auto after = LedgerOf(db, doc_id);
    ASSERT_FALSE(after.empty());
    EXPECT_EQ(after[0].status, cortrix::spc::kEnrichStatusOk);
    EXPECT_EQ(after[0].attempts, 4);
    EXPECT_EQ(CountSql(label_sql.c_str()), 1);
    EXPECT_EQ(f35->calls.load(), calls_after_ingest) << "a label repair calls no provider";
    EXPECT_EQ(label_adds(), adds + 1) << "the point is re-added from the stored vector";

    // At the cap: the provider work is done and only the label is missing, so
    // the row is not given up on — one more delivery writes the label.
    drop_label(a); SetLedger(db, a, cortrix::spc::kEnrichStatusOk, 8);
    adds = label_adds();
    synth = cortrix::spc::SynthesizeEnrichAuditRows(db, members, 1001);
    ASSERT_TRUE(synth.ok()) << synth.status().message();
    EXPECT_EQ(synth.value(), 1);
    ASSERT_TRUE(worker.ProcessTask(t).ok());
    after = LedgerOf(db, doc_id);
    ASSERT_FALSE(after.empty());
    EXPECT_EQ(after[0].status, cortrix::spc::kEnrichStatusOk)
        << "a label-only miss must stay repairable at the cap";
    EXPECT_EQ(after[0].attempts, 9);
    EXPECT_EQ(CountSql(label_sql.c_str()), 1);
    EXPECT_EQ(f35->calls.load(), calls_after_ingest) << "a label repair calls no provider";
    EXPECT_EQ(label_adds(), adds + 1);
}

// The ingest indexes a chunk's contextual point and writes its label row only for
// chunks the cleaner did not mark skip-index. The audit and the backfill must
// apply that same rule: a skip-index chunk with complete contextual columns owes
// no label, and no delivery may add a point for it — whether the stale row is
// label-only, a chain row whose contextual member is stripped to label-only, or a
// chain row that re-runs the contextual member because its columns are gone.
TEST_F(SPCPipelineR7Test, EnrichAudit_SkipIndexChunkOwesNoLabelAndGetsNoPoint) {
    auto f35 = std::make_shared<CountingContextualEnricher>();
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());
    chain.Append(f35);
    chain.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, MakeHypeLlm(), nullptr));
    pipeline_->SetEnricherChain(&chain);
    // Every chunk is oversized → the cleaner marks each one skip-index (kept, not indexed).
    pipeline_->SetCleaningConfigResolver([](const std::string&) {
        cortrix::spc::CleaningConfig c;
        c.max_chunk_chars = 1;
        return c;
    });
    // The fixture document yields one chunk; three documents give the three rows below.
    std::vector<std::string> docs;
    for (int i = 0; i < 3; ++i) {
        std::string doc_id = CreateDoc();
        auto task = MakeTask(txt_path_, "text/plain", doc_id);
        task->processing_level = 3;
        ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
        docs.push_back(doc_id);
    }
    pipeline_->SetEnricherChain(nullptr);
    pipeline_->SetCleaningConfigResolver(nullptr);
    sqlite3* db = facade_->store().db_handle();

    // The facts this test rests on, asserted so a fixture change cannot make it vacuous.
    struct Child { uint64_t block_id; std::string child_id; uint64_t label; };
    std::vector<Child> children;
    for (const auto& doc_id : docs) {
        int n = 0;
        for (const auto& b : BlocksOf(doc_id)) {
            if (b.child_id.empty()) continue;
            ++n;
            cortrix::spc::Block view;  // the ingest's own reading of the stored mark
            view.metadata_json = nlohmann::json::parse(b.metadata_json, nullptr, false);
            ASSERT_TRUE(cortrix::spc::ShouldSkipIndex(view))
                << "the cleaner marked every chunk skip-index";
            children.push_back({b.block_id, b.child_id,
                                cortrix::spc::DeriveContextualVecLabel(b.child_id)});
        }
        ASSERT_EQ(n, 1) << "one chunk per fixture document";
    }
    const std::string with_vector_sql =
        std::string("SELECT COUNT(*) FROM blocks WHERE child_id IS NOT NULL"
                    " AND child_id != '' AND ") +
        cortrix::spc::kBlockHasStoredContextualVectorSql;
    ASSERT_EQ(CountSql(with_vector_sql.c_str()), 3) << "the chain wrote the contextual columns";
    ASSERT_GT(CountSql("SELECT COUNT(*) FROM blocks WHERE block_type=16"), 0)
        << "hype blocks are written for skip-index chunks (the ingest's rule)";
    ASSERT_EQ(CountSql("SELECT COUNT(*) FROM contextual_vec_labels"), 0)
        << "positive control: the ingest wrote no label for a skip-index chunk";
    auto label_adds = [&](uint64_t label) {
        const auto& ids = fake_index_->added_ids();
        return static_cast<int>(std::count(ids.begin(), ids.end(), label));
    };
    for (const auto& c : children) {
        ASSERT_EQ(label_adds(c.label), 0) << "the ingest indexed no contextual point";
    }
    const int calls_after_ingest = f35->calls.load();
    ASSERT_GT(calls_after_ingest, 0) << "positive control: the chain ran the contextual member";

    // The audit applies the ingest's rule: nothing is owed.
    auto synth = cortrix::spc::SynthesizeEnrichAuditRows(db, {"f03", "f35", "f38"}, 1000);
    ASSERT_TRUE(synth.ok()) << synth.status().message();
    EXPECT_EQ(synth.value(), 0) << "a skip-index chunk has no label to miss";

    // Stale rows an earlier audit left behind, one shape per document: doc 0 is
    // label-only debt; doc 1 is a chain row whose contextual member is stripped to
    // label-only; doc 2 is a chain row that re-runs the member (its columns removed).
    auto seed = [&](const Child& c, const std::string& doc_id, const char* owed) {
        cortrix::spc::EnrichStateRow r;
        r.block_id = c.block_id;
        r.doc_id = doc_id;
        r.child_id = c.child_id;
        r.status = cortrix::spc::kEnrichStatusPendingRetry;
        r.failed_members = owed;
        r.attempts = 3;
        r.next_retry_at = 0;
        r.updated_at = 1000;
        ASSERT_TRUE(cortrix::spc::UpsertEnrichState(db, r).ok());
    };
    seed(children[0], docs[0], "f35");
    seed(children[1], docs[1], "f03,f35");
    seed(children[2], docs[2], "f35");
    {
        sqlite3_stmt* st = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(db,
            "UPDATE blocks SET contextualized_embedding=NULL WHERE block_id=?1",
            -1, &st, nullptr), SQLITE_OK);
        sqlite3_bind_int64(st, 1, static_cast<sqlite3_int64>(children[2].block_id));
        ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
        sqlite3_finalize(st);
    }
    ASSERT_EQ(CountSql(with_vector_sql.c_str()), 2);

    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks_skip.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker worker(*pool_, &chain, *embedder_, &mgr);
    for (size_t i = 0; i < docs.size(); ++i) {
        async::TaskInfo t;
        t.task_id = 1 + static_cast<int>(i);
        t.namespace_id = "test-ns";
        t.doc_id = docs[i];
        ASSERT_TRUE(worker.ProcessTask(t).ok()) << docs[i];
    }

    // No delivery indexed an excluded chunk, on any of the three paths.
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM contextual_vec_labels"), 0)
        << "a backfill must not write a label the ingest deliberately did not";
    for (const auto& c : children) {
        EXPECT_EQ(label_adds(c.label), 0) << "no contextual point for child " << c.child_id;
    }
    // Doc 0 was settled without a delivery (not charged); docs 1 and 2 were delivered.
    auto l0 = LedgerOf(db, docs[0]);
    ASSERT_EQ(l0.size(), 1u);
    EXPECT_EQ(l0[0].status, cortrix::spc::kEnrichStatusOk);
    EXPECT_EQ(l0[0].attempts, 3) << "a settled row is not charged";
    auto l1 = LedgerOf(db, docs[1]);
    ASSERT_EQ(l1.size(), 1u);
    EXPECT_EQ(l1[0].status, cortrix::spc::kEnrichStatusOk);
    EXPECT_EQ(l1[0].attempts, 4);
    auto l2 = LedgerOf(db, docs[2]);
    ASSERT_EQ(l2.size(), 1u);
    EXPECT_EQ(l2[0].status, cortrix::spc::kEnrichStatusOk);
    EXPECT_EQ(l2[0].attempts, 4);
    EXPECT_EQ(f35->calls.load(), calls_after_ingest + 1)
        << "only the row whose columns were removed needed the provider";
    EXPECT_EQ(CountSql(with_vector_sql.c_str()), 3)
        << "the contextual columns are restored, without a point";
}

// Before the gates existed, every audit + backfill added a contextual point and a
// label row for chunks the cleaner excluded. The audit now removes those entries
// through the namespace's own index: the point is marked deleted, the label row
// goes, the chunk's columns and stored vector stay, and nothing is re-owed.
TEST_F(SPCPipelineR7Test, EnrichAudit_ReconcileRemovesPointsOfSkipIndexChunks) {
    ASSERT_EQ(&facade_->vec_index(), static_cast<cortrix::store::IIndex*>(fake_index_))
        << "the facade's index is the fixture's fake, so its recorders see the deletes";
    auto f35 = std::make_shared<CountingContextualEnricher>();
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());
    chain.Append(f35);
    chain.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, MakeHypeLlm(), nullptr));
    pipeline_->SetEnricherChain(&chain);
    pipeline_->SetCleaningConfigResolver([](const std::string&) {
        cortrix::spc::CleaningConfig c;
        c.max_chunk_chars = 1;  // every chunk oversized → skip-index
        return c;
    });
    std::vector<std::string> docs;
    for (int i = 0; i < 3; ++i) {
        std::string doc_id = CreateDoc();
        auto task = MakeTask(txt_path_, "text/plain", doc_id);
        task->processing_level = 3;
        ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
        docs.push_back(doc_id);
    }
    pipeline_->SetEnricherChain(nullptr);
    pipeline_->SetCleaningConfigResolver(nullptr);
    sqlite3* db = facade_->store().db_handle();

    // Emulate the pre-gate state: a label row and an index point per excluded chunk.
    std::vector<uint64_t> labels;
    const std::vector<float> vec(128, 0.01f);
    for (const auto& doc_id : docs) {
        for (const auto& b : BlocksOf(doc_id)) {
            if (b.child_id.empty()) continue;
            cortrix::spc::Block view;
            view.metadata_json = nlohmann::json::parse(b.metadata_json, nullptr, false);
            ASSERT_TRUE(cortrix::spc::ShouldSkipIndex(view)) << "fact: the chunk is skip-index";
            const uint64_t label = cortrix::spc::DeriveContextualVecLabel(b.child_id);
            ASSERT_TRUE(cortrix::spc::WriteContextualVecLabel(
                            db, cortrix::spc::ContextualVecLabelRow{label, b.block_id, b.child_id}).ok());
            ASSERT_TRUE(facade_->vec_index().AddPoints({{vec.data(), label}}).ok());
            labels.push_back(label);
        }
    }
    ASSERT_EQ(labels.size(), 3u) << "one chunk per fixture document";
    const std::string with_vector_sql =
        std::string("SELECT COUNT(*) FROM blocks WHERE child_id IS NOT NULL"
                    " AND child_id != '' AND ") + cortrix::spc::kBlockHasStoredContextualVectorSql;
    ASSERT_EQ(CountSql(with_vector_sql.c_str()), 3);
    ASSERT_EQ(CountSql("SELECT COUNT(*) FROM contextual_vec_labels"), 3) << "positive control";
    ASSERT_TRUE(fake_index_->deleted_ids().empty());

    auto removed = cortrix::spc::ReconcileExcludedContextualLabels(
        db, [&](uint64_t label) { return facade_->vec_index().MarkDelete(label); });
    ASSERT_TRUE(removed.status.ok()) << removed.status.message();
    EXPECT_EQ(removed.removed, 3);
    std::vector<uint64_t> deleted = fake_index_->deleted_ids();
    std::sort(deleted.begin(), deleted.end());
    std::sort(labels.begin(), labels.end());
    EXPECT_EQ(deleted, labels) << "every excluded label's point was marked deleted";
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM contextual_vec_labels"), 0);
    EXPECT_EQ(CountSql(with_vector_sql.c_str()), 3) << "columns and stored vectors stay";

    // Nothing is re-owed afterwards: the audit's gate excludes the same chunks.
    auto synth = cortrix::spc::SynthesizeEnrichAuditRows(db, {"f03", "f35", "f38"}, 1000);
    ASSERT_TRUE(synth.ok()) << synth.status().message();
    EXPECT_EQ(synth.value(), 0);
}

// Below processing level 3 the ingest writes no points and no hype blocks (and,
// its chunks carry no embedding, which is not an invalid embedding, so they are
// not skip-index either — the level gate alone does the work). The audit must
// not owe the index-side artifacts for such a document, and a stale row owing
// hype must settle without a provider call or a hype block.
TEST_F(SPCPipelineR7Test, EnrichAudit_LevelTwoDocOwesNoHypeBlocks) {
    auto hype_llm = std::make_shared<llm::MockLlmClient>();
    std::atomic<int> hype_calls{0};
    llm::ChatCompletionResponse ok;
    ok.status = Status::Ok();
    ok.finish_reason = "stop";
    ok.model = "gpt-4o-mini";
    ok.content = "What is alpha?\nWhy beta?\nHow gamma?";
    EXPECT_CALL(*hype_llm, Chat(_, _))
        .WillRepeatedly(Invoke([&](const std::string&, const llm::LlmCallConfig&) {
            ++hype_calls;
            return ok;
        }));
    auto f35 = std::make_shared<CountingContextualEnricher>();
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());
    chain.Append(f35);
    chain.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, hype_llm, nullptr));
    pipeline_->SetEnricherChain(&chain);
    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 2;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    pipeline_->SetEnricherChain(nullptr);
    sqlite3* db = facade_->store().db_handle();
    {
        // The document row carries the task's level, as the manager writes it.
        sqlite3_stmt* st = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(db,
            "UPDATE documents SET processing_level=2 WHERE doc_id=?1", -1, &st, nullptr),
            SQLITE_OK);
        sqlite3_bind_text(st, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT);
        ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
        sqlite3_finalize(st);
    }

    // The facts this test rests on.
    uint64_t block_id = 0;
    std::string child_id;
    int n = 0;
    for (const auto& b : BlocksOf(doc_id)) {
        if (b.child_id.empty()) continue;
        ++n;
        block_id = b.block_id;
        child_id = b.child_id;
        cortrix::spc::Block view;  // the ingest's own reading of the stored mark
        view.metadata_json = nlohmann::json::parse(b.metadata_json, nullptr, false);
        ASSERT_FALSE(cortrix::spc::ShouldSkipIndex(view))
            << "a missing embedding is not an invalid one: a level-2 chunk is not skip-index,"
               " so the level gate alone must keep the audit from owing the label";
    }
    ASSERT_EQ(n, 1) << "one chunk per fixture document";
    const std::string with_vector_sql =
        std::string("SELECT COUNT(*) FROM blocks WHERE child_id IS NOT NULL"
                    " AND child_id != '' AND ") +
        cortrix::spc::kBlockHasStoredContextualVectorSql;
    ASSERT_EQ(CountSql(with_vector_sql.c_str()), 1) << "the chain wrote the contextual columns";
    const int hype_calls_after_ingest = hype_calls.load();
    ASSERT_GT(hype_calls_after_ingest, 0) << "positive control: the chain ran hype at level 2";
    ASSERT_EQ(CountSql("SELECT COUNT(*) FROM blocks WHERE block_type=16"), 0)
        << "positive control: no hype blocks below level 3";
    ASSERT_EQ(CountSql("SELECT COUNT(*) FROM contextual_vec_labels"), 0);
    ASSERT_TRUE(fake_index_->added_ids().empty()) << "no points at level 2";

    // The audit applies the ingest's rule: nothing index-side is owed.
    auto synth = cortrix::spc::SynthesizeEnrichAuditRows(db, {"f03", "f35", "f38"}, 1000);
    ASSERT_TRUE(synth.ok()) << synth.status().message();
    EXPECT_EQ(synth.value(), 0) << "a level-2 document owes no label and no hype blocks";

    // A stale row owing hype, as an earlier audit would have left it.
    cortrix::spc::EnrichStateRow r;
    r.block_id = block_id;
    r.doc_id = doc_id;
    r.child_id = child_id;
    r.status = cortrix::spc::kEnrichStatusPendingRetry;
    r.failed_members = "f38";
    r.attempts = 3;
    r.next_retry_at = 0;
    r.updated_at = 1000;
    ASSERT_TRUE(cortrix::spc::UpsertEnrichState(db, r).ok());

    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks_l2.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker worker(*pool_, &chain, *embedder_, &mgr);
    async::TaskInfo t;
    t.task_id = 1;
    t.namespace_id = "test-ns";
    t.doc_id = doc_id;
    ASSERT_TRUE(worker.ProcessTask(t).ok());

    EXPECT_EQ(hype_calls.load(), hype_calls_after_ingest)
        << "settling a stale hype debt below level 3 calls no provider";
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM blocks WHERE block_type=16"), 0)
        << "no hype blocks for a level-2 document";
    EXPECT_TRUE(fake_index_->added_ids().empty());
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM contextual_vec_labels"), 0);
    auto after = LedgerOf(db, doc_id);
    ASSERT_EQ(after.size(), 1u);
    EXPECT_EQ(after[0].status, cortrix::spc::kEnrichStatusOk);
    EXPECT_EQ(after[0].attempts, 3) << "a settled row is not charged";
}

// A label write that keeps failing. The row keeps its debt (never reads `ok`),
// climbs past the cap without being given up on — the repair needs no provider —
// calls the provider zero times, and heals as soon as the failure is removed.
TEST_F(SPCPipelineR7Test, EnrichAudit_LabelInsertFailureKeepsDebtBeyondCapAndRecovers) {
    auto f35 = std::make_shared<CountingContextualEnricher>();
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());
    chain.Append(f35);
    chain.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, MakeHypeLlm(), nullptr));
    pipeline_->SetEnricherChain(&chain);
    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    pipeline_->SetEnricherChain(nullptr);
    sqlite3* db = facade_->store().db_handle();
    auto ledger = LedgerOf(db, doc_id);
    ASSERT_FALSE(ledger.empty());
    const uint64_t a = ledger[0].block_id;
    const std::string a_lit = std::to_string(static_cast<int64_t>(a));
    const uint64_t ctx_label = cortrix::spc::DeriveContextualVecLabel(ledger[0].child_id);
    const int calls_after_ingest = f35->calls.load();
    ASSERT_GT(calls_after_ingest, 0) << "positive control: ingest called the provider";
    auto exec = [&](const std::string& sql) {
        ASSERT_EQ(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr), SQLITE_OK)
            << sqlite3_errmsg(db);
    };
    auto row_a = [&]() {
        for (const auto& r : LedgerOf(db, doc_id)) if (r.block_id == a) return r;
        return LedgerRow{};
    };
    auto label_adds = [&]() {
        const auto& ids = fake_index_->added_ids();
        return static_cast<int>(std::count(ids.begin(), ids.end(), ctx_label));
    };
    const std::string label_sql = "SELECT COUNT(*) FROM contextual_vec_labels WHERE block_id=" + a_lit;
    const std::string on_backoff_sql =
        "SELECT COUNT(*) FROM enrich_state WHERE block_id=" + a_lit + " AND next_retry_at IS NOT NULL";

    // Every label insert fails from here on; the label is missing at the cap.
    exec("CREATE TRIGGER t_label_fail BEFORE INSERT ON contextual_vec_labels "
         "BEGIN SELECT RAISE(ABORT, 'synthetic label failure'); END;");
    exec("DELETE FROM contextual_vec_labels WHERE block_id=" + a_lit);
    SetLedger(db, a, cortrix::spc::kEnrichStatusOk, 8);
    const std::unordered_set<std::string> members{"f03", "f35", "f38"};
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks_label_fail.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker worker(*pool_, &chain, *embedder_, &mgr);
    async::TaskInfo t; t.task_id = 1; t.namespace_id = "test-ns"; t.doc_id = doc_id;

    int adds = label_adds();
    for (int lap = 1; lap <= 4; ++lap) {
        auto synth = cortrix::spc::SynthesizeEnrichAuditRows(db, members, 1000 + lap);
        ASSERT_TRUE(synth.ok()) << synth.status().message();
        EXPECT_EQ(synth.value(), lap == 1 ? 1 : 0) << "lap " << lap << ": re-owed once, then in flight";
        ASSERT_TRUE(worker.ProcessTask(t).ok()) << "lap " << lap;
        const LedgerRow r = row_a();
        EXPECT_EQ(r.status, cortrix::spc::kEnrichStatusPendingRetry) << "lap " << lap;
        EXPECT_EQ(r.attempts, 8 + lap) << "lap " << lap << ": every delivery is counted";
        EXPECT_NE(r.last_error.find("f35"), std::string::npos) << "lap " << lap << ": " << r.last_error;
        EXPECT_EQ(CountSql(label_sql.c_str()), 0) << "lap " << lap;
        EXPECT_EQ(f35->calls.load(), calls_after_ingest) << "lap " << lap << ": a label repair calls no provider";
        EXPECT_EQ(label_adds(), adds + 1) << "lap " << lap << ": the point is re-added in place";
        adds = label_adds();
        EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE status='failed_permanent'"), 0) << "lap " << lap;
        EXPECT_EQ(CountSql(on_backoff_sql.c_str()), 1) << "lap " << lap << ": on backoff, not hot";
    }
    // Failure removed: one delivery heals it, still without the provider.
    exec("DROP TRIGGER t_label_fail;");
    ASSERT_TRUE(worker.ProcessTask(t).ok());
    const LedgerRow healed = row_a();
    EXPECT_EQ(healed.status, cortrix::spc::kEnrichStatusOk);
    EXPECT_EQ(healed.attempts, 13);
    EXPECT_EQ(CountSql(label_sql.c_str()), 1);
    EXPECT_EQ(f35->calls.load(), calls_after_ingest);
}

// Contextual status says generated but no vector is stored: the label cannot be
// rebuilt without the provider, so this is ordinary provider debt — given up on
// at the cap by the audit, healed through the chain below it.
TEST_F(SPCPipelineR7Test, EnrichAudit_ContextColumnsWithoutVectorAreProviderDebt) {
    auto f35 = std::make_shared<CountingContextualEnricher>();
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());
    chain.Append(f35);
    chain.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, MakeHypeLlm(), nullptr));
    pipeline_->SetEnricherChain(&chain);
    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    pipeline_->SetEnricherChain(nullptr);
    sqlite3* db = facade_->store().db_handle();
    auto ledger = LedgerOf(db, doc_id);
    ASSERT_FALSE(ledger.empty());
    const uint64_t a = ledger[0].block_id;
    const std::string a_lit = std::to_string(static_cast<int64_t>(a));
    const int calls_after_ingest = f35->calls.load();
    ASSERT_GT(calls_after_ingest, 0);
    auto exec = [&](const std::string& sql) {
        ASSERT_EQ(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr), SQLITE_OK)
            << sqlite3_errmsg(db);
    };
    auto row_a = [&]() {
        for (const auto& r : LedgerOf(db, doc_id)) if (r.block_id == a) return r;
        return LedgerRow{};
    };
    const std::string label_sql = "SELECT COUNT(*) FROM contextual_vec_labels WHERE block_id=" + a_lit;
    const std::string blob_sql =
        "SELECT COUNT(*) FROM blocks WHERE block_id=" + a_lit + " AND contextualized_embedding IS NOT NULL";
    exec("UPDATE blocks SET contextualized_embedding=NULL WHERE block_id=" + a_lit);
    exec("DELETE FROM contextual_vec_labels WHERE block_id=" + a_lit);
    ASSERT_EQ(CountSql(blob_sql.c_str()), 0);
    const std::unordered_set<std::string> members{"f03", "f35", "f38"};

    // At the cap: provider debt is given up on, not exempted.
    SetLedger(db, a, cortrix::spc::kEnrichStatusOk, 8);
    auto synth = cortrix::spc::SynthesizeEnrichAuditRows(db, members, 1000);
    ASSERT_TRUE(synth.ok()) << synth.status().message();
    EXPECT_EQ(synth.value(), 1);
    EXPECT_EQ(row_a().status, cortrix::spc::kEnrichStatusFailedPermanent)
        << "no stored vector: the label needs the provider, so the cap applies";
    EXPECT_EQ(row_a().attempts, 8);

    // Below the cap: re-owed, then repaired through the provider (one call).
    SetLedger(db, a, cortrix::spc::kEnrichStatusOk, 3);
    synth = cortrix::spc::SynthesizeEnrichAuditRows(db, members, 1001);
    ASSERT_TRUE(synth.ok()) << synth.status().message();
    EXPECT_EQ(synth.value(), 1);
    EXPECT_EQ(row_a().status, cortrix::spc::kEnrichStatusPendingRetry);
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks_no_vector.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker worker(*pool_, &chain, *embedder_, &mgr);
    async::TaskInfo t; t.task_id = 1; t.namespace_id = "test-ns"; t.doc_id = doc_id;
    ASSERT_TRUE(worker.ProcessTask(t).ok());
    EXPECT_EQ(row_a().status, cortrix::spc::kEnrichStatusOk);
    EXPECT_EQ(row_a().attempts, 4);
    EXPECT_EQ(f35->calls.load(), calls_after_ingest + 1) << "the provider rebuilt the vector";
    EXPECT_EQ(CountSql(blob_sql.c_str()), 1);
    EXPECT_EQ(CountSql(label_sql.c_str()), 1);
}

// A row that was given up on while its contextual columns and stored vector are
// intact and only the label is missing: the repair costs no provider call, so the
// audit re-owes it. A given-up row whose debt needs the provider stays terminal.
TEST_F(SPCPipelineR7Test, EnrichAudit_GivenUpLabelOnlyRowIsReowed) {
    auto f35 = std::make_shared<CountingContextualEnricher>();
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());
    chain.Append(f35);
    chain.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, MakeHypeLlm(), nullptr));
    pipeline_->SetEnricherChain(&chain);
    // Two single-chunk documents: one label-only given-up row, one provider-debt
    // control (the fixture's document yields exactly one chunk).
    std::string doc_a = CreateDoc("/spc/doc-a.txt");
    auto task_a = MakeTask(txt_path_, "text/plain", doc_a);
    task_a->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task_a, *facade_), 0) << task_a->error_message;
    std::string doc_b = CreateDoc("/spc/doc-b.txt");
    auto task_b = MakeTask(txt_path_, "text/plain", doc_b);
    task_b->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task_b, *facade_), 0) << task_b->error_message;
    pipeline_->SetEnricherChain(nullptr);
    sqlite3* db = facade_->store().db_handle();
    auto ledger_a = LedgerOf(db, doc_a);
    auto ledger_b = LedgerOf(db, doc_b);
    ASSERT_FALSE(ledger_a.empty());
    ASSERT_FALSE(ledger_b.empty());
    const uint64_t a = ledger_a[0].block_id, b = ledger_b[0].block_id;
    const std::string a_lit = std::to_string(static_cast<int64_t>(a));
    const std::string b_lit = std::to_string(static_cast<int64_t>(b));
    const int calls_after_ingest = f35->calls.load();
    ASSERT_GT(calls_after_ingest, 0);
    auto exec = [&](const std::string& sql) {
        ASSERT_EQ(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr), SQLITE_OK)
            << sqlite3_errmsg(db);
    };
    auto row_in = [&](const std::string& doc, uint64_t id) {
        for (const auto& r : LedgerOf(db, doc)) if (r.block_id == id) return r;
        return LedgerRow{};
    };
    const std::unordered_set<std::string> members{"f03", "f35", "f38"};

    // Label-only and given up: re-owed with its count kept, healed without the provider.
    exec("DELETE FROM contextual_vec_labels WHERE block_id=" + a_lit);
    SetLedger(db, a, cortrix::spc::kEnrichStatusFailedPermanent, 8);
    auto synth = cortrix::spc::SynthesizeEnrichAuditRows(db, members, 1000);
    ASSERT_TRUE(synth.ok()) << synth.status().message();
    EXPECT_EQ(synth.value(), 1) << "a given-up row whose repair needs no provider is re-owed";
    EXPECT_EQ(row_in(doc_a, a).status, cortrix::spc::kEnrichStatusPendingRetry);
    EXPECT_EQ(row_in(doc_a, a).attempts, 8);
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks_given_up.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker worker(*pool_, &chain, *embedder_, &mgr);
    async::TaskInfo t; t.task_id = 1; t.namespace_id = "test-ns"; t.doc_id = doc_a;
    ASSERT_TRUE(worker.ProcessTask(t).ok());
    EXPECT_EQ(row_in(doc_a, a).status, cortrix::spc::kEnrichStatusOk);
    EXPECT_EQ(row_in(doc_a, a).attempts, 9);
    EXPECT_EQ(CountSql(("SELECT COUNT(*) FROM contextual_vec_labels WHERE block_id=" + a_lit).c_str()), 1);
    EXPECT_EQ(f35->calls.load(), calls_after_ingest);

    // Control: a given-up row owing provider work stays given up on.
    exec("UPDATE blocks SET enriched_score=NULL WHERE block_id=" + b_lit);
    SetLedger(db, b, cortrix::spc::kEnrichStatusFailedPermanent, 8);
    synth = cortrix::spc::SynthesizeEnrichAuditRows(db, members, 1001);
    ASSERT_TRUE(synth.ok()) << synth.status().message();
    EXPECT_EQ(synth.value(), 0) << "provider debt that was given up on is not resurrected";
    EXPECT_EQ(row_in(doc_b, b).status, cortrix::spc::kEnrichStatusFailedPermanent);
}

// A stored vector the index cannot take (wrong width) is not provider debt: the
// row keeps a named error, stays due with zero provider calls, and adds no point.
TEST_F(SPCPipelineR7Test, EnrichBackfill_StoredVectorOfWrongWidthIsNotProviderDebt) {
    auto f35 = std::make_shared<CountingContextualEnricher>();
    cortrix::spc::EnricherChain chain;
    chain.Append(std::make_shared<FakeSummaryEnricher>());
    chain.Append(f35);
    chain.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, MakeHypeLlm(), nullptr));
    pipeline_->SetEnricherChain(&chain);
    std::string doc_id = CreateDoc();
    auto task = MakeTask(txt_path_, "text/plain", doc_id);
    task->processing_level = 3;
    ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    pipeline_->SetEnricherChain(nullptr);
    sqlite3* db = facade_->store().db_handle();
    auto ledger = LedgerOf(db, doc_id);
    ASSERT_FALSE(ledger.empty());
    const uint64_t a = ledger[0].block_id;
    const std::string a_lit = std::to_string(static_cast<int64_t>(a));
    const uint64_t ctx_label = cortrix::spc::DeriveContextualVecLabel(ledger[0].child_id);
    const int calls_after_ingest = f35->calls.load();
    ASSERT_GT(calls_after_ingest, 0);
    auto exec = [&](const std::string& sql) {
        ASSERT_EQ(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr), SQLITE_OK)
            << sqlite3_errmsg(db);
    };
    auto row_a = [&]() {
        for (const auto& r : LedgerOf(db, doc_id)) if (r.block_id == a) return r;
        return LedgerRow{};
    };
    auto label_adds = [&]() {
        const auto& ids = fake_index_->added_ids();
        return static_cast<int>(std::count(ids.begin(), ids.end(), ctx_label));
    };
    const std::string label_sql = "SELECT COUNT(*) FROM contextual_vec_labels WHERE block_id=" + a_lit;
    // 64 floats where the index takes 128: well-formed, wrong width.
    exec("UPDATE blocks SET contextualized_embedding=zeroblob(64*4) WHERE block_id=" + a_lit);
    exec("DELETE FROM contextual_vec_labels WHERE block_id=" + a_lit);
    SetLedger(db, a, cortrix::spc::kEnrichStatusOk, 3);
    const std::unordered_set<std::string> members{"f03", "f35", "f38"};
    auto synth = cortrix::spc::SynthesizeEnrichAuditRows(db, members, 1000);
    ASSERT_TRUE(synth.ok()) << synth.status().message();
    EXPECT_EQ(synth.value(), 1);
    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks_wrong_width.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker worker(*pool_, &chain, *embedder_, &mgr);
    async::TaskInfo t; t.task_id = 1; t.namespace_id = "test-ns"; t.doc_id = doc_id;
    const int adds = label_adds();
    for (int lap = 1; lap <= 2; ++lap) {
        ASSERT_TRUE(worker.ProcessTask(t).ok()) << "lap " << lap;
        EXPECT_EQ(f35->calls.load(), calls_after_ingest) << "lap " << lap << ": not provider debt";
        const LedgerRow r = row_a();
        EXPECT_EQ(r.status, cortrix::spc::kEnrichStatusPendingRetry) << "lap " << lap;
        EXPECT_EQ(r.attempts, 3 + lap) << "lap " << lap;
        EXPECT_NE(r.last_error.find("VECTOR_DIM"), std::string::npos) << "lap " << lap << ": " << r.last_error;
        EXPECT_EQ(CountSql(label_sql.c_str()), 0) << "lap " << lap;
        EXPECT_EQ(label_adds(), adds) << "lap " << lap << ": no point of the wrong width is added";
    }
}

// Re-ingest gives every chunk a fresh identity; the previous rows become stale.
// Both generations must be counted per row, and the stale one must not be reset.
TEST_F(SPCPipelineR7Test, EnrichBackfill_ReingestBetweenDeliveriesCountsBothGenerations) {
    auto failing_llm = std::make_shared<llm::MockLlmClient>();
    llm::ChatCompletionResponse fail;
    fail.status = Status::Unavailable("LLM_TRANSPORT: synthetic burst");
    EXPECT_CALL(*failing_llm, Chat(_, _)).WillRepeatedly(Return(fail));
    cortrix::spc::EnricherChain broken;
    broken.Append(std::make_shared<FailingSummaryEnricher>());
    broken.Append(std::make_shared<FailingContextualEnricher>());
    broken.Append(std::make_shared<cortrix::spc::HyPEEnricher>(
        cortrix::spc::HyPEConfig{}, failing_llm, nullptr));
    pipeline_->SetEnricherChain(&broken);
    std::string doc_id = CreateDoc();
    {
        auto task = MakeTask(txt_path_, "text/plain", doc_id);
        task->processing_level = 3;
        ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;
    }
    sqlite3* db = facade_->store().db_handle();
    std::set<uint64_t> gen1;
    for (const auto& r : LedgerOf(db, doc_id)) gen1.insert(r.block_id);
    ASSERT_FALSE(gen1.empty());

    async::TaskManager mgr;
    ASSERT_TRUE(mgr.Init((tmp_root_ / "tasks_reingest.db").string()).ok());
    cortrix::spc::EnrichBackfillWorker worker(*pool_, &broken, *embedder_, &mgr);
    async::TaskInfo t; t.task_id = 1; t.namespace_id = "test-ns"; t.doc_id = doc_id;
    ASSERT_TRUE(worker.ProcessTask(t).ok());  // delivery 1: still failing → gen-1 at 1

    ASSERT_EQ(facade_->store().block_delete_by_doc(doc_id), 0);
    {
        auto task = MakeTask(txt_path_, "text/plain", doc_id);
        task->processing_level = 3;
        ASSERT_EQ(pipeline_->Process(*task, *facade_), 0) << task->error_message;  // re-ingest
    }
    pipeline_->SetEnricherChain(nullptr);
    ASSERT_TRUE(worker.ProcessTask(t).ok());  // delivery 2

    int gen1_rows = 0, gen2_rows = 0;
    for (const auto& r : LedgerOf(db, doc_id)) {
        if (gen1.count(r.block_id)) { ++gen1_rows; EXPECT_EQ(r.attempts, 2) << "stale gen-1 block " << r.block_id; }
        else                        { ++gen2_rows; EXPECT_EQ(r.attempts, 1) << "gen-2 block " << r.block_id; }
    }
    EXPECT_EQ(gen1_rows, static_cast<int>(gen1.size()));
    EXPECT_GT(gen2_rows, 0);
}

// The sweeper's path must never charge: under a task store that rejects every
// insert, nine sweeps leave every row uncounted and nothing terminal. This is a
// regression guard for the rejected "charge at the lease" shape and is expected
// to pass before and after the fix.
TEST_F(SPCPipelineR7Test, EnrichSweeper_TaskStoreFlapChargesNothing) {
    sqlite3* db = facade_->store().db_handle();
    for (int i = 0; i < 30; ++i) {
        cortrix::spc::EnrichStateRow r;
        r.block_id = 7000 + i; r.doc_id = "doc-flap-" + std::to_string(i / 3);
        r.child_id = "c" + std::to_string(7000 + i);
        r.status = cortrix::spc::kEnrichStatusPendingRetry; r.failed_members = "f03";
        r.next_retry_at = 1; r.updated_at = 1;
        ASSERT_TRUE(cortrix::spc::UpsertEnrichState(db, r).ok());
    }
    async::TaskManager mgr;
    const std::string tasks_path = (tmp_root_ / "tasks_flap.db").string();
    ASSERT_TRUE(mgr.Init(tasks_path).ok());
    sqlite3* probe = nullptr;
    ASSERT_EQ(sqlite3_open(tasks_path.c_str(), &probe), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(probe, "CREATE TRIGGER t_flap BEFORE INSERT ON tasks "
                                  "BEGIN SELECT RAISE(ABORT,'task store flapping'); END;",
                           nullptr, nullptr, nullptr), SQLITE_OK) << sqlite3_errmsg(probe);
    sqlite3_close(probe);
    cortrix::InMemoryGlobalConfig cfg;
    async::TaskScheduler sched(&mgr, &cfg);
    cortrix::spc::EnrichRetrySweeper sweeper(*pool_, &sched, nullptr, nullptr);
    for (int lap = 0; lap < 9; ++lap) {
        ASSERT_EQ(sqlite3_exec(db, "UPDATE enrich_state SET next_retry_at=1 WHERE status='pending_retry'",
                               nullptr, nullptr, nullptr), SQLITE_OK);
        EXPECT_EQ(sweeper.RunSweepNow("test-ns"), 0);
    }
    EXPECT_EQ(mgr.CountAll().value(), 0);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE doc_id LIKE 'doc-flap-%' AND attempts<>0"), 0);
    EXPECT_EQ(CountSql("SELECT COUNT(*) FROM enrich_state WHERE doc_id LIKE 'doc-flap-%' AND status<>'pending_retry'"), 0);
}

// The stored header's flags_ext records the cleaner's mark (bit2) next to the
// contextual bit (bit3). The byte depends on the mark and on the contextual member,
// never on the processing level; the level-2 rows catch a bit taken from the index
// gate, which also reads the level. One document per row (the fixture yields one
// chunk per document). Each row runs in its own lambda, so a failed precondition ends
// only that row, and checks its stored preconditions before the byte, so a fixture
// change cannot leave the byte unchecked or checked against the wrong expectation.
TEST_F(SPCPipelineR7Test, StoredHeaderFlagsRecordTheMarkAndTheContextualMember) {
    struct Row {
        const char* name;
        uint8_t level;
        bool marked;
        bool contextual;
        uint8_t expected;
    };
    const Row rows[] = {
        {"level 3, unmarked, no contextual member", 3, false, false, 0x00},
        {"level 3, marked, no contextual member", 3, true, false, 0x04},
        {"level 3, unmarked, contextual member", 3, false, true, 0x08},
        {"level 3, marked, contextual member", 3, true, true, 0x0C},
        {"level 2, unmarked, no contextual member", 2, false, false, 0x00},
        {"level 2, marked, no contextual member", 2, true, false, 0x04},
        {"level 2, unmarked, contextual member", 2, false, true, 0x08},
        {"level 2, marked, contextual member", 2, true, true, 0x0C},
    };
    for (const Row& r : rows) {
        SCOPED_TRACE(r.name);
        [&] {
            cortrix::spc::EnricherChain chain;
            chain.Append(std::make_shared<CountingContextualEnricher>());
            pipeline_->SetEnricherChain(r.contextual ? &chain : nullptr);
            // An explicit resolver on every row: clearing it would not restore the
            // default, so an unmarked row after a marked one would still be marked.
            const bool marked = r.marked;
            pipeline_->SetCleaningConfigResolver([marked](const std::string&) {
                cortrix::spc::CleaningConfig c;
                if (marked) c.max_chunk_chars = 1;
                return c;
            });
            const std::string doc_id = CreateDoc();
            auto task = MakeTask(txt_path_, "text/plain", doc_id);
            task->processing_level = r.level;
            const int rc = pipeline_->Process(*task, *facade_);
            pipeline_->SetEnricherChain(nullptr);  // before any assertion: chain is a local
            ASSERT_EQ(rc, 0) << task->error_message;

            int children = 0;
            for (const auto& b : BlocksOf(doc_id)) {
                if (b.child_id.empty()) continue;  // META and hype blocks carry 0 by design
                ++children;
                // Selected by child_id: a block_id of 2^63 or more is stored as a
                // negative INTEGER, so its unsigned decimal form would match no row.
                const std::string by_child =
                    std::string("SELECT COUNT(*) FROM blocks WHERE child_id = '") +
                    b.child_id + "'";
                ASSERT_EQ(CountSql(by_child.c_str()), 1) << "stored row found by child_id";
                // The stored row as the readers read it: the key, and the contextual columns.
                cortrix::spc::Block view;
                view.metadata_json = nlohmann::json::parse(b.metadata_json, nullptr, false);
                ASSERT_EQ(cortrix::spc::ShouldSkipIndex(view), r.marked) << "stored mark";
                const std::string has_vector_sql =
                    by_child + " AND " + cortrix::spc::kBlockHasStoredContextualVectorSql;
                ASSERT_EQ(CountSql(has_vector_sql.c_str()), r.contextual ? 1 : 0)
                    << "stored contextual columns";
                const cortrix_block_header_t* hdr = nullptr;
                ASSERT_TRUE(BlockParse(b.data.data(), b.data.size(), &hdr))
                    << "stored header parses";
                EXPECT_EQ(static_cast<int>(hdr->flags_ext), static_cast<int>(r.expected))
                    << "stored flags_ext";
            }
            ASSERT_EQ(children, 1) << "one chunk per fixture document";
        }();
    }
    pipeline_->SetCleaningConfigResolver(nullptr);
}


// --- #157: a version that reaches ready retires the older versions of its source ---

class SPCPipelineVersionsTest : public SPCPipelineR7Test {
protected:
    std::string CreateVersion(const std::string& type, const std::string& path,
                              DocStatus status, const std::string& created_at) {
        cortrix::CortrixDoc d;
        d.source_type = type;
        d.source_path = path;
        d.status = status;
        EXPECT_EQ(facade_->store().doc_create(d), 0);
        Exec("UPDATE documents SET created_at = '" + created_at + "' WHERE doc_id = '" +
             d.doc_id + "'");
        return d.doc_id;
    }

    void Exec(const std::string& sql) {
        char* err = nullptr;
        ASSERT_EQ(sqlite3_exec(facade_->store().db_handle(), sql.c_str(), nullptr, nullptr,
                               &err),
                  SQLITE_OK)
            << (err ? err : "");
        sqlite3_free(err);
    }

    DocStatus StatusOf(const std::string& doc_id) {
        cortrix::CortrixDoc d;
        EXPECT_EQ(facade_->store().doc_get(doc_id, d), 0);
        return d.status;
    }

    std::string Col(const std::string& doc_id, const std::string& column) {
        sqlite3_stmt* st = nullptr;
        const std::string sql = "SELECT " + column + " FROM documents WHERE doc_id = ?";
        EXPECT_EQ(sqlite3_prepare_v2(facade_->store().db_handle(), sql.c_str(), -1, &st,
                                     nullptr),
                  SQLITE_OK);
        sqlite3_bind_text(st, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT);
        std::string v = "<no row>";
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* t = sqlite3_column_text(st, 0);
            v = t ? reinterpret_cast<const char*>(t) : "<null>";
        }
        sqlite3_finalize(st);
        return v;
    }

    int Run(const std::string& doc_id) {
        auto task = MakeTask(txt_path_, "text/plain", doc_id);
        return pipeline_->Process(*task, *facade_);
    }

    bool FullTextFinds(const std::string& doc_id) {
        std::vector<cortrix::SearchResult> hits;
        // The fixture's parser returns the canned ALPHA/BETA paragraphs, not the file.
        EXPECT_EQ(facade_->store().search_fulltext("ALPHA", 50, hits), 0);
        for (const auto& h : hits) {
            if (h.doc_id == doc_id) return true;
        }
        return false;
    }

    // A task of the type its producer gives it: the upload worker, the importer and the
    // resume carry the row's type, and the async batch path carries "file".
    std::unique_ptr<SPCTask> TaskAs(const std::string& doc_id, const std::string& type) {
        auto task = MakeTask(txt_path_, "text/plain", doc_id);
        task->source_type = type;
        return task;
    }

    // Abort the statement that sets `doc_id` to `status`, as a failed write would.
    void AbortWhen(const std::string& name, const std::string& doc_id,
                   const std::string& status) {
        Exec("CREATE TRIGGER " + name + " BEFORE UPDATE OF status ON documents WHEN OLD.doc_id = '" +
             doc_id + "' AND NEW.status = '" + status +
             "' BEGIN SELECT RAISE(ABORT, 'forced'); END");
    }

    int LiveRows(const std::string& type, const std::string& path) {
        const std::string sql = "SELECT COUNT(*) FROM documents WHERE source_type = '" + type +
                                "' AND source_path = '" + path + "' AND status != 'deleted'";
        return CountSql(sql.c_str());
    }

    // As the worker runs a task: the processing write, the pipeline, and the error
    // write after a failed run.
    int RunAsWorker(SPCTask& task) {
        facade_->store().doc_update_status(task.doc_id, DocStatus::kProcessing);
        const int rc = pipeline_->Process(task, *facade_);
        if (rc != 0 && task.stage.load() == SPCStage::kError) {
            facade_->store().doc_update_status(task.doc_id, DocStatus::kError,
                                               task.error_message);
        }
        return rc;
    }

    static constexpr const char* kWithdrawn =
        "could not mark this version ready, so it was deleted and the earlier version is "
        "unchanged; add the document again";
    static constexpr const char* kUnpublished =
        "could not mark this version ready; any earlier version stays in place, and the "
        "next upload of this file, or its next change or event, replaces it";

    CortrixStoreSqlite& SqliteStore() {
        auto* s = dynamic_cast<CortrixStoreSqlite*>(&facade_->store());
        EXPECT_NE(s, nullptr);
        return *s;
    }
};

// Records the importer's submissions instead of queueing them.
class RecordingSPC : public SPCManager {
public:
    RecordingSPC() : SPCManager() {}
    Status Submit(std::shared_ptr<SPCTask> t) override {
        submitted_tasks.push_back(t);
        return Status::Ok();
    }
    int CancelQueuedVersions(const std::string&, const std::string&,
                             const std::string&) override {
        return 0;
    }
    void Start() override {}
    void Stop() override {}
    size_t QueueSize() const override { return 0; }
    SPCStage GetTaskStage(int64_t) const override { return SPCStage::kQueued; }

    std::vector<std::shared_ptr<SPCTask>> submitted_tasks;
};

TEST_F(SPCPipelineVersionsTest, ReadyVersionRetiresTheOlderOne) {
    const std::string v1 =
        CreateVersion("http_upload", "a.txt", DocStatus::kPending, "2026-10-01T00:00:00.000Z");
    ASSERT_EQ(Run(v1), 0);
    ASSERT_EQ(StatusOf(v1), DocStatus::kReady);
    ASSERT_TRUE(FullTextFinds(v1));  // positive control

    const std::string v2 =
        CreateVersion("http_upload", "a.txt", DocStatus::kPending, "2026-10-02T00:00:00.000Z");
    ASSERT_EQ(Run(v2), 0);
    EXPECT_EQ(StatusOf(v2), DocStatus::kReady);
    EXPECT_EQ(StatusOf(v1), DocStatus::kDeleted);
    EXPECT_NE(Col(v1, "deleted_at"), "<null>");
    EXPECT_EQ(Col(v1, "deleted_from_status"), "ready");
    EXPECT_FALSE(FullTextFinds(v1));
    EXPECT_TRUE(FullTextFinds(v2));
}

TEST_F(SPCPipelineVersionsTest, StrandedErrorVersionIsRetiredToo) {
    const std::string v1 =
        CreateVersion("watch_dir", "/w/a.txt", DocStatus::kError, "2026-10-01T00:00:00.000Z");
    const std::string v2 =
        CreateVersion("watch_dir", "/w/a.txt", DocStatus::kPending, "2026-10-02T00:00:00.000Z");
    ASSERT_EQ(Run(v2), 0);
    EXPECT_EQ(StatusOf(v1), DocStatus::kDeleted);
    EXPECT_EQ(Col(v1, "deleted_from_status"), "error");
}

TEST_F(SPCPipelineVersionsTest, NewerVersionIsUntouchedUntilItIsReadyItself) {
    const std::string v1 =
        CreateVersion("http_upload", "a.txt", DocStatus::kReady, "2026-10-01T00:00:00.000Z");
    const std::string v2 =
        CreateVersion("http_upload", "a.txt", DocStatus::kPending, "2026-10-02T00:00:00.000Z");
    const std::string v3 =
        CreateVersion("http_upload", "a.txt", DocStatus::kPending, "2026-10-03T00:00:00.000Z");
    ASSERT_EQ(Run(v2), 0);
    EXPECT_EQ(StatusOf(v1), DocStatus::kDeleted);
    EXPECT_EQ(StatusOf(v2), DocStatus::kReady);
    EXPECT_EQ(StatusOf(v3), DocStatus::kPending);
    ASSERT_EQ(Run(v3), 0);
    EXPECT_EQ(StatusOf(v2), DocStatus::kDeleted);
    EXPECT_EQ(StatusOf(v3), DocStatus::kReady);
}

TEST_F(SPCPipelineVersionsTest, VersionDeletedWhileProcessingStaysDeletedAndTheTaskFails) {
    const std::string v1 =
        CreateVersion("http_upload", "a.txt", DocStatus::kReady, "2026-10-01T00:00:00.000Z");
    const std::string v2 =
        CreateVersion("http_upload", "a.txt", DocStatus::kProcessing, "2026-10-02T00:00:00.000Z");
    ASSERT_EQ(facade_->store().doc_soft_delete(v2, 1000), 0);  // deleted mid-flight

    auto task = MakeTask(txt_path_, "text/plain", v2);
    EXPECT_EQ(pipeline_->Process(*task, *facade_), -1);
    EXPECT_EQ(task->stage.load(), SPCStage::kError);
    EXPECT_EQ(task->error_code, "CX_ERR_DOC_DELETED");
    EXPECT_EQ(StatusOf(v2), DocStatus::kDeleted);
    EXPECT_EQ(StatusOf(v1), DocStatus::kReady);  // nothing was retired
}

TEST_F(SPCPipelineVersionsTest, EmptyDocumentExitRetiresToo) {
    const std::string v1 =
        CreateVersion("http_upload", "a.txt", DocStatus::kReady, "2026-10-01T00:00:00.000Z");
    const std::string v2 =
        CreateVersion("http_upload", "a.txt", DocStatus::kPending, "2026-10-02T00:00:00.000Z");
    cortrix::spc::ParsedDoc empty;  // no pages: one of the empty-document exits
    auto task = MakeTask("a.txt", "text/plain", v2);
    ASSERT_EQ(pipeline_->ProcessParsed(empty, *task, *facade_), 0);
    EXPECT_EQ(StatusOf(v2), DocStatus::kReady);
    EXPECT_EQ(BlocksOf(v2).size(), 0u);
    EXPECT_EQ(StatusOf(v1), DocStatus::kDeleted);
}

TEST_F(SPCPipelineVersionsTest, OtherSourceTypesKeepEveryRowLive) {
    const std::string f1 =
        CreateVersion("file", "same.txt", DocStatus::kReady, "2026-10-01T00:00:00.000Z");
    const std::string f2 =
        CreateVersion("file", "same.txt", DocStatus::kPending, "2026-10-02T00:00:00.000Z");
    ASSERT_EQ(Run(f2), 0);
    EXPECT_EQ(StatusOf(f1), DocStatus::kReady);
    EXPECT_EQ(StatusOf(f2), DocStatus::kReady);

    const std::string s1 = CreateVersion("memory_session", "session-1", DocStatus::kReady,
                                         "2026-10-01T00:00:00.000Z");
    const std::string s2 = CreateVersion("memory_session", "session-1", DocStatus::kPending,
                                         "2026-10-02T00:00:00.000Z");
    auto turn = MakeTask("session-1", "text/plain", s2);
    turn->source_type = "memory_session";
    turn->content_hash = "a question\n---\nan answer";
    ASSERT_EQ(pipeline_->Process(*turn, *facade_), 0);
    EXPECT_EQ(StatusOf(s1), DocStatus::kReady);
    EXPECT_EQ(StatusOf(s2), DocStatus::kReady);
}

// --- a version that cannot be marked ready -------------------------------------------

TEST_F(SPCPipelineVersionsTest, FailedPublicationWithdrawsTheNewVersion) {
    const std::string v1 =
        CreateVersion("http_upload", "a.txt", DocStatus::kPending, "2026-10-01T00:00:00.000Z");
    auto first = TaskAs(v1, "http_upload");
    ASSERT_EQ(pipeline_->Process(*first, *facade_), 0);
    ASSERT_EQ(StatusOf(v1), DocStatus::kReady);
    ASSERT_TRUE(FullTextFinds(v1));  // positive control

    const std::string v2 =
        CreateVersion("http_upload", "a.txt", DocStatus::kProcessing, "2026-10-02T00:00:00.000Z");
    AbortWhen("abort_retire", v1, "deleted");
    auto task = TaskAs(v2, "http_upload");
    EXPECT_EQ(pipeline_->Process(*task, *facade_), -1);
    EXPECT_EQ(task->stage.load(), SPCStage::kError);
    EXPECT_EQ(task->error_message, kWithdrawn);
    EXPECT_EQ(StatusOf(v2), DocStatus::kDeleted);
    EXPECT_EQ(Col(v2, "deleted_from_status"), "processing");
    EXPECT_EQ(Col(v2, "error_message"), kWithdrawn);
    EXPECT_FALSE(BlocksOf(v2).empty());  // its chunks were stored ...
    EXPECT_FALSE(FullTextFinds(v2));     // ... and are not served
    EXPECT_EQ(StatusOf(v1), DocStatus::kReady);
    EXPECT_TRUE(FullTextFinds(v1));
    EXPECT_EQ(LiveRows("http_upload", "a.txt"), 1);
}

TEST_F(SPCPipelineVersionsTest, AFailedFirstVersionReportsTheFailure) {
    // A first upload: no earlier version to protect, so nothing is withdrawn, but the
    // task reports that the version was not marked ready. It is the only version, so
    // it is still served.
    const std::string first =
        CreateVersion("http_upload", "first.txt", DocStatus::kProcessing,
                      "2026-10-01T00:00:00.000Z");
    AbortWhen("abort_first_ready", first, "ready");
    auto upload = TaskAs(first, "http_upload");
    EXPECT_EQ(pipeline_->Process(*upload, *facade_), -1);
    EXPECT_EQ(upload->stage.load(), SPCStage::kError);
    EXPECT_EQ(upload->error_message, kUnpublished);
    EXPECT_TRUE(upload->error_code.empty());
    EXPECT_EQ(StatusOf(first), DocStatus::kProcessing);
    EXPECT_TRUE(FullTextFinds(first));

    // A file row beside an older live file row of the same path keeps today's outcome.

    // A file row beside an older live file row of the same path.
    const std::string f1 =
        CreateVersion("file", "same.txt", DocStatus::kReady, "2026-10-01T00:00:00.000Z");
    const std::string f2 =
        CreateVersion("file", "same.txt", DocStatus::kProcessing, "2026-10-02T00:00:00.000Z");
    AbortWhen("abort_file_ready", f2, "ready");
    auto file = TaskAs(f2, "file");
    EXPECT_EQ(pipeline_->Process(*file, *facade_), 0);
    EXPECT_EQ(file->stage.load(), SPCStage::kDone);
    EXPECT_EQ(StatusOf(f2), DocStatus::kProcessing);
    EXPECT_EQ(StatusOf(f1), DocStatus::kReady);
}

TEST_F(SPCPipelineVersionsTest, ABatchTaskNeverWithdrawsAnUploadedVersion) {
    // The async batch path's task carries "file" even when it reuses the id of an
    // uploaded row; the task's type decides.
    const std::string v1 =
        CreateVersion("http_upload", "a.txt", DocStatus::kReady, "2026-10-01T00:00:00.000Z");
    const std::string v2 =
        CreateVersion("http_upload", "a.txt", DocStatus::kProcessing, "2026-10-02T00:00:00.000Z");
    AbortWhen("abort_retire", v1, "deleted");
    auto task = TaskAs(v2, "file");
    EXPECT_EQ(pipeline_->Process(*task, *facade_), 0);
    EXPECT_EQ(task->stage.load(), SPCStage::kDone);
    EXPECT_EQ(StatusOf(v2), DocStatus::kProcessing);
    EXPECT_EQ(StatusOf(v1), DocStatus::kReady);
}

// A task of a type that has no version to withdraw tries a failed ready write again.
// An L0 task's first store call is the publication, which the store's fault seam
// fails without touching the database.
TEST_F(SPCPipelineVersionsTest, AFileTaskTriesAFailedReadyWriteAgain) {
    auto l0 = [&](const std::string& doc_id) {
        auto task = TaskAs(doc_id, "file");
        task->processing_level = 0;
        return task;
    };

    // The write passes on the second try: the task is done and the row is ready.
    const std::string busy_once = CreateVersion("file", "busy-once.txt", DocStatus::kProcessing,
                                                "2026-10-01T00:00:00.000Z");
    auto t1 = l0(busy_once);
    SqliteStore().SetFailNextOps(1);
    EXPECT_EQ(pipeline_->Process(*t1, *facade_), 0);
    EXPECT_EQ(t1->stage.load(), SPCStage::kDone);
    EXPECT_EQ(StatusOf(busy_once), DocStatus::kReady);

    // It passes on the fourth and last try as well.
    const std::string busy_thrice = CreateVersion("file", "busy-thrice.txt",
                                                  DocStatus::kProcessing,
                                                  "2026-10-01T00:00:00.000Z");
    auto t2 = l0(busy_thrice);
    SqliteStore().SetFailNextOps(3);
    EXPECT_EQ(pipeline_->Process(*t2, *facade_), 0);
    EXPECT_EQ(t2->stage.load(), SPCStage::kDone);
    EXPECT_EQ(StatusOf(busy_thrice), DocStatus::kReady);

    // A row deleted meanwhile is reported as deleted by the try that reaches the store.
    const std::string deleted = CreateVersion("file", "deleted.txt", DocStatus::kProcessing,
                                              "2026-10-01T00:00:00.000Z");
    ASSERT_EQ(facade_->store().doc_soft_delete(deleted, 1000), 0);
    auto t3 = l0(deleted);
    SqliteStore().SetFailNextOps(1);
    EXPECT_EQ(pipeline_->Process(*t3, *facade_), -1);
    EXPECT_EQ(t3->error_code, "CX_ERR_DOC_DELETED");
}

// When every try fails, the task keeps the outcome it had before the retries: it is
// done, its row is left in processing, and its chunks stay stored and served.
TEST_F(SPCPipelineVersionsTest, AFileTaskWhoseReadyWriteKeepsFailingIsStillDone) {
    // Four tries, no more and no fewer: of five armed faults the tries use four, so
    // exactly one is left to fail the next read.
    const std::string busy = CreateVersion("file", "busy.txt", DocStatus::kProcessing,
                                           "2026-10-01T00:00:00.000Z");
    auto skipped = TaskAs(busy, "file");
    skipped->processing_level = 0;
    SqliteStore().SetFailNextOps(5);
    EXPECT_EQ(pipeline_->Process(*skipped, *facade_), 0);
    EXPECT_EQ(skipped->stage.load(), SPCStage::kDone);
    cortrix::CortrixDoc unread;
    EXPECT_EQ(facade_->store().doc_get(busy, unread), -1);
    EXPECT_EQ(StatusOf(busy), DocStatus::kProcessing);

    // The same through the whole pipeline, with the write aborted on every try.
    const std::string kept = CreateVersion("file", "kept.txt", DocStatus::kProcessing,
                                           "2026-10-01T00:00:00.000Z");
    AbortWhen("abort_kept_ready", kept, "ready");
    auto task = TaskAs(kept, "file");
    EXPECT_EQ(pipeline_->Process(*task, *facade_), 0);
    EXPECT_EQ(task->stage.load(), SPCStage::kDone);
    EXPECT_EQ(StatusOf(kept), DocStatus::kProcessing);
    EXPECT_FALSE(BlocksOf(kept).empty());
    EXPECT_TRUE(FullTextFinds(kept));
}

// The publication and the withdraw both fail. The task reports the failure, so
// nothing reads the version as done, and the version is not served beside the one it
// was to replace.
TEST_F(SPCPipelineVersionsTest, AFailedWithdrawFailsTheTaskAndHidesTheVersion) {
    const std::string v1 =
        CreateVersion("http_upload", "a.txt", DocStatus::kPending, "2026-10-01T00:00:00.000Z");
    auto first = TaskAs(v1, "http_upload");
    ASSERT_EQ(pipeline_->Process(*first, *facade_), 0);
    ASSERT_TRUE(FullTextFinds(v1));  // positive control

    const std::string v2 =
        CreateVersion("http_upload", "a.txt", DocStatus::kProcessing, "2026-10-02T00:00:00.000Z");
    AbortWhen("abort_retire", v1, "deleted");
    AbortWhen("abort_withdraw", v2, "deleted");
    auto task = TaskAs(v2, "http_upload");
    EXPECT_EQ(pipeline_->Process(*task, *facade_), -1);
    EXPECT_EQ(task->stage.load(), SPCStage::kError);
    EXPECT_EQ(task->error_message, kUnpublished);
    EXPECT_EQ(StatusOf(v2), DocStatus::kProcessing);  // no worker runs here to write error
    EXPECT_FALSE(BlocksOf(v2).empty());  // its chunks were stored ...
    EXPECT_FALSE(FullTextFinds(v2));     // ... and are not served
    EXPECT_EQ(StatusOf(v1), DocStatus::kReady);
    EXPECT_TRUE(FullTextFinds(v1));
}

// When the version was not withdrawn, the row is read again: a deleted row reports
// the deletion, a row another task published is done, and anything else, a failed
// read included, reports the failure. An L0 task's first store call is the
// publication, which the store's fault seam fails without touching the database.
TEST_F(SPCPipelineVersionsTest, AFailedPublicationReadsTheRowAgain) {
    auto l0 = [&](const std::string& doc_id) {
        auto task = TaskAs(doc_id, "http_upload");
        task->processing_level = 0;
        return task;
    };

    const std::string deleted = CreateVersion("http_upload", "deleted.txt",
                                              DocStatus::kProcessing, "2026-10-01T00:00:00.000Z");
    ASSERT_EQ(facade_->store().doc_soft_delete(deleted, 1000), 0);
    auto t1 = l0(deleted);
    SqliteStore().SetFailNextOps(1);
    EXPECT_EQ(pipeline_->Process(*t1, *facade_), -1);
    EXPECT_EQ(t1->error_code, "CX_ERR_DOC_DELETED");

    const std::string published = CreateVersion("http_upload", "ready.txt", DocStatus::kReady,
                                                "2026-10-01T00:00:00.000Z");
    auto t2 = l0(published);
    SqliteStore().SetFailNextOps(1);
    EXPECT_EQ(pipeline_->Process(*t2, *facade_), 0);
    EXPECT_EQ(t2->stage.load(), SPCStage::kDone);

    // The publication, the withdraw and the read all fail.
    const std::string unread = CreateVersion("http_upload", "unread.txt",
                                             DocStatus::kProcessing, "2026-10-01T00:00:00.000Z");
    auto t3 = l0(unread);
    SqliteStore().SetFailNextOps(3);
    EXPECT_EQ(pipeline_->Process(*t3, *facade_), -1);
    EXPECT_EQ(t3->stage.load(), SPCStage::kError);
    EXPECT_EQ(t3->error_message, kUnpublished);

    // The row is gone, so the read finds nothing: not a success either.
    const std::string gone = CreateVersion("http_upload", "gone.txt", DocStatus::kProcessing,
                                           "2026-10-01T00:00:00.000Z");
    ASSERT_EQ(facade_->store().doc_delete(gone), 0);
    auto t4 = l0(gone);
    SqliteStore().SetFailNextOps(1);
    EXPECT_EQ(pipeline_->Process(*t4, *facade_), -1);
    EXPECT_EQ(t4->stage.load(), SPCStage::kError);
    EXPECT_EQ(t4->error_message, kUnpublished);
}

// A watched file whose new version was withdrawn comes back as a new version on its
// next event, not by reprocessing the withdrawn row in place.
TEST_F(SPCPipelineVersionsTest, AWithdrawnWatchedVersionIsNotReprocessedInPlace) {
    const std::filesystem::path watch = tmp_root_ / "watch";
    std::filesystem::create_directories(watch);
    WatchDirConfig cfg;
    cfg.data_dir = watch.string();
    cfg.namespace_name = "test-ns";
    cfg.watch_enabled = true;
    cfg.allowed_extensions = {};  // every extension
    RecordingSPC spc;
    DirectoryImporter importer(cfg, *pool_, spc);
    ASSERT_TRUE(importer.Start().ok());

    const std::filesystem::path file = watch / "a.txt";
    { std::ofstream(file) << "content A"; }
    FileEvent event;
    event.type = FileEventType::kCreated;
    event.path = std::filesystem::canonical(file).string();
    importer.HandleFileEvents({event});
    ASSERT_EQ(spc.submitted_tasks.size(), 1u);
    const std::string v1 = spc.submitted_tasks[0]->doc_id;
    ASSERT_EQ(RunAsWorker(*spc.submitted_tasks[0]), 0);
    ASSERT_EQ(StatusOf(v1), DocStatus::kReady);

    { std::ofstream(file) << "content B"; }
    event.type = FileEventType::kModified;
    importer.HandleFileEvents({event});
    ASSERT_EQ(spc.submitted_tasks.size(), 2u);
    const std::string v2 = spc.submitted_tasks[1]->doc_id;
    ASSERT_NE(v2, v1);
    AbortWhen("abort_retire", v1, "deleted");
    EXPECT_EQ(RunAsWorker(*spc.submitted_tasks[1]), -1);
    EXPECT_EQ(StatusOf(v2), DocStatus::kDeleted);
    Exec("DROP TRIGGER abort_retire");

    // The same content again, as the file's next event brings it.
    importer.HandleFileEvents({event});
    ASSERT_EQ(spc.submitted_tasks.size(), 3u) << "the event submitted nothing";
    const std::string v3 = spc.submitted_tasks[2]->doc_id;
    EXPECT_NE(v3, v2) << "the withdrawn row was reprocessed in place";
    EXPECT_NE(v3, v1);
    EXPECT_EQ(Col(v3, "content_hash"), Col(v2, "content_hash"));
    EXPECT_EQ(StatusOf(v3), DocStatus::kPending);
    EXPECT_EQ(StatusOf(v1), DocStatus::kReady);
}

// A watched file's new version can be neither published nor withdrawn. Its error
// write may land (the row is then error) or fail too (it stays processing); either
// way it holds a stored attempt and is hidden. Once the fault clears, the file's next
// event makes a new version instead of processing that row in place, and the new
// version publishes and retires both.
TEST_F(SPCPipelineVersionsTest, AWatchedVersionThatFailedBothWritesIsReplacedOnTheNextEvent) {
    const std::filesystem::path watch = tmp_root_ / "watch";
    std::filesystem::create_directories(watch);
    WatchDirConfig cfg;
    cfg.data_dir = watch.string();
    cfg.namespace_name = "test-ns";
    cfg.watch_enabled = true;
    cfg.allowed_extensions = {};  // every extension
    RecordingSPC spc;
    DirectoryImporter importer(cfg, *pool_, spc);
    ASSERT_TRUE(importer.Start().ok());

    for (const bool error_write_fails : {false, true}) {
        SCOPED_TRACE(error_write_fails ? "the error write fails too" : "the error write lands");
        const std::filesystem::path file = watch / (error_write_fails ? "stuck.txt" : "failed.txt");
        { std::ofstream(file) << "content A"; }
        FileEvent event;
        event.type = FileEventType::kCreated;
        event.path = std::filesystem::canonical(file).string();
        importer.HandleFileEvents({event});
        ASSERT_FALSE(spc.submitted_tasks.empty());
        const auto first = spc.submitted_tasks.back();
        const std::string v1 = first->doc_id;
        ASSERT_EQ(RunAsWorker(*first), 0);
        ASSERT_EQ(StatusOf(v1), DocStatus::kReady);

        { std::ofstream(file) << "content B"; }
        event.type = FileEventType::kModified;
        importer.HandleFileEvents({event});
        const auto second = spc.submitted_tasks.back();
        const std::string v2 = second->doc_id;
        ASSERT_NE(v2, v1);
        AbortWhen("abort_retire", v1, "deleted");
        AbortWhen("abort_withdraw", v2, "deleted");
        if (error_write_fails) AbortWhen("abort_error", v2, "error");
        EXPECT_EQ(RunAsWorker(*second), -1);
        EXPECT_EQ(second->error_message, kUnpublished);
        EXPECT_EQ(StatusOf(v2), error_write_fails ? DocStatus::kProcessing : DocStatus::kError);
        EXPECT_FALSE(BlocksOf(v2).empty());
        EXPECT_FALSE(FullTextFinds(v2));
        EXPECT_TRUE(FullTextFinds(v1));
        Exec("DROP TRIGGER abort_retire");
        Exec("DROP TRIGGER abort_withdraw");
        if (error_write_fails) Exec("DROP TRIGGER abort_error");

        // The fault has cleared; the same content arrives again.
        const std::size_t before = spc.submitted_tasks.size();
        importer.HandleFileEvents({event});
        ASSERT_EQ(spc.submitted_tasks.size(), before + 1) << "the event submitted nothing";
        const auto third = spc.submitted_tasks.back();
        EXPECT_NE(third->doc_id, v2) << "the failed row was processed in place";
        ASSERT_EQ(RunAsWorker(*third), 0);
        EXPECT_EQ(StatusOf(third->doc_id), DocStatus::kReady);
        EXPECT_EQ(StatusOf(v1), DocStatus::kDeleted);
        EXPECT_EQ(StatusOf(v2), DocStatus::kDeleted);
        EXPECT_EQ(LiveRows("watch_dir", event.path), 1);
    }
}

}  // namespace
}  // namespace cortrix
