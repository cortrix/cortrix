// The title a document-level query hit carries (metadata["doc_title"]): the real
// title of the document row, else the full-text index value, else the file name
// without its extension. One value for the metadata and for a hit that has no
// summary to show, whatever key the caller's own metadata uses.
//
// Deterministic: a real namespace pool and store over a temp dir, an injected index
// returning fixed hits, the stub embedder, no model, no network.

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "cortrix/query/live_single_unit_executor.h"
#include "cortrix/query/query_context.h"
#include "cortrix/query/rrf_fusion.h"
#include "cortrix/retrieval/sparse_index_registry.h"
#include "cortrix/spc/onnx_embedder.h"
#include "cortrix/store/cortrix_store.h"
#include "fake_doc_discovery_deps.h"

namespace cortrix::query {
namespace {

using cortrix::doc_summary::test::DiscoveryPoolHarness;

constexpr const char* kNs = "doc-title-ns";

class DocTitleQueryTest : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = std::filesystem::temp_directory_path() /
                (std::string("cortrix_doc_title_query_") +
                 ::testing::UnitTest::GetInstance()->current_test_info()->name());
        std::filesystem::remove_all(root_);
        harness_ = std::make_unique<DiscoveryPoolHarness>(root_);
        ASSERT_TRUE(harness_->Admit(kNs).ok());
        ASSERT_TRUE(embedder_.Init().ok());
    }

    void TearDown() override {
        harness_.reset();
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }

    // The document row's title, path and caller metadata, set after seeding.
    void SetRow(const std::string& doc_id, const std::string& title,
                const std::string& source_path, const std::string& metadata_json = "") {
        harness_->WithStore(kNs, [&](CortrixStore& store) {
            sqlite3_stmt* st = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(store.db_handle(),
                "UPDATE documents SET title = ?, source_path = ?, metadata_json = ? WHERE doc_id = ?",
                -1, &st, nullptr), SQLITE_OK);
            sqlite3_bind_text(st, 1, title.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 2, source_path.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 3, metadata_json.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 4, doc_id.c_str(), -1, SQLITE_TRANSIENT);
            ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
            sqlite3_finalize(st);
        });
    }

    // A summary hit on `doc_id`.
    void SeedSummaryHit(const std::string& doc_id) {
        const uint64_t id =
            harness_->SeedDocSummaryBlock(kNs, doc_id, "summary of " + doc_id, "{}");
        harness_->fake_index()->set_search_result({{id, 0.10f}});
    }

    retrieval::NamespaceQueryResult Run(const std::string& granularity, bool fts5_fallback,
                                        const std::string& query = "summary") {
        QueryContext ctx;
        ctx.query = query;
        ctx.top_k = 5;
        ctx.rerank = false;
        ctx.granularity = granularity;
        LiveSingleUnitExecutor exec(harness_->ipool(), embedder_, fusion_,
                                    /*reranker=*/nullptr, &sparse_,
                                    /*candidate_multiplier=*/3, /*max_candidates=*/50,
                                    fts5_fallback);
        return exec.ExecuteForNamespace(ctx, kNs);
    }

    static const retrieval::RankedChunk* Find(const retrieval::NamespaceQueryResult& r,
                                              const std::string& doc_id) {
        for (const auto& c : r.chunks) {
            if (std::string(c.child_id) == doc_id) return &c;
        }
        return nullptr;
    }

    std::filesystem::path root_;
    std::unique_ptr<DiscoveryPoolHarness> harness_;
    OnnxEmbedder embedder_{/*model_path=*/""};
    RRFFusion fusion_;
    retrieval::SparseIndexRegistry sparse_{""};
};

TEST_F(DocTitleQueryTest, SummaryHitCarriesTheRowsRealTitle) {
    SeedSummaryHit("doc-a");
    SetRow("doc-a", "Row Title", "/data/a.pdf");
    const auto r = Run("doc", false);
    const auto* hit = Find(r, "doc-a");
    ASSERT_NE(hit, nullptr);
    EXPECT_EQ(hit->metadata.at("doc_title"), "Row Title");
}

TEST_F(DocTitleQueryTest, ATitleThatIsTheFilenameFallsBackToTheFilenameWithoutExtension) {
    SeedSummaryHit("doc-b");
    SetRow("doc-b", "b.pdf", "/data/b.pdf");
    const auto result_hit = Run("doc", false);
    const auto* hit = Find(result_hit, "doc-b");
    ASSERT_NE(hit, nullptr);
    EXPECT_EQ(hit->metadata.at("doc_title"), "b");
}

TEST_F(DocTitleQueryTest, EmptyTitleFallsBackToTheLastSegmentWithoutExtension) {
    SeedSummaryHit("doc-c");
    SetRow("doc-c", "", "dir/sub/report.final.pdf");
    const auto result_hit = Run("doc", false);
    const auto* hit = Find(result_hit, "doc-c");
    ASSERT_NE(hit, nullptr);
    EXPECT_EQ(hit->metadata.at("doc_title"), "report.final");
}

TEST_F(DocTitleQueryTest, ACallerMetadataKeyNamedDocTitleDoesNotSurvive) {
    SeedSummaryHit("doc-d");
    SetRow("doc-d", "Row Title", "/data/d.pdf", R"({"doc_title":"Spoofed"})");
    const auto result_hit = Run("doc", false);
    const auto* hit = Find(result_hit, "doc-d");
    ASSERT_NE(hit, nullptr);
    EXPECT_EQ(hit->metadata.at("doc_title"), "Row Title");

    SeedSummaryHit("doc-e");
    SetRow("doc-e", "", "/data/e.pdf", R"({"doc_title":"Spoofed"})");
    const auto result_hit_e = Run("doc", false);
    const auto* hit_e = Find(result_hit_e, "doc-e");
    ASSERT_NE(hit_e, nullptr);
    EXPECT_EQ(hit_e->metadata.at("doc_title"), "e");
}

TEST_F(DocTitleQueryTest, ADocumentWithNothingToNameItDropsTheCallersKey) {
    SeedSummaryHit("doc-f");
    SetRow("doc-f", "", "", R"({"doc_title":"Spoofed"})");
    const auto result_hit = Run("doc", false);
    const auto* hit = Find(result_hit, "doc-f");
    ASSERT_NE(hit, nullptr);
    EXPECT_EQ(hit->metadata.count("doc_title"), 0u);
}

// An index hit with no summary shows the same resolved title as its metadata.
TEST_F(DocTitleQueryTest, IndexHitUsesTheRowTitleThenTheIndexTitle) {
    harness_->CreateFts5Table(kNs, "doc-g", "g.txt", "quarterly indexed title", "", "");
    harness_->CreateFts5Table(kNs, "doc-h", "h.txt", "quarterly other indexed", "", "");
    SetRow("doc-g", "Row Title G", "/data/g.txt");
    SetRow("doc-h", "h.txt", "/data/h.txt");  // only the file name: not a real title
    harness_->fake_index()->set_search_result({});

    const auto r = Run("doc", /*fts5_fallback=*/true, "quarterly");
    const auto* g = Find(r, "doc-g");
    const auto* h = Find(r, "doc-h");
    ASSERT_NE(g, nullptr);
    ASSERT_NE(h, nullptr);
    EXPECT_EQ(g->metadata.at("doc_title"), "Row Title G");
    EXPECT_EQ(g->chunk_text, "Row Title G");
    EXPECT_EQ(h->metadata.at("doc_title"), "quarterly other indexed");
    EXPECT_EQ(h->chunk_text, "quarterly other indexed");
}

// A document stored before uploads rejected non-UTF-8 titles can still hold one. The
// index hit carries it with invalid bytes replaced, so the result serializes with the
// strict dump the query response uses.
TEST_F(DocTitleQueryTest, ANonUtf8RowTitleIsReplacedSoTheIndexHitSerializes) {
    harness_->CreateFts5Table(kNs, "doc-u", "u.txt", "quarterly indexed title", "", "");
    SetRow("doc-u", std::string("Bad \xff Title"), "/data/u.txt");
    harness_->fake_index()->set_search_result({});

    const auto r = Run("doc", /*fts5_fallback=*/true, "quarterly");
    const auto* u = Find(r, "doc-u");
    ASSERT_NE(u, nullptr);
    EXPECT_EQ(u->metadata.at("doc_title"), "Bad \xEF\xBF\xBD Title");
    EXPECT_EQ(u->chunk_text, "Bad \xEF\xBF\xBD Title");

    nlohmann::json j;
    j["chunk_text"] = u->chunk_text;
    j["metadata"] = u->metadata;
    EXPECT_NO_THROW((void)j.dump());
}

// The default granularity runs the chunk and the document paths and fuses them.
TEST_F(DocTitleQueryTest, DefaultHybridGranularityCarriesTheSameTitle) {
    SeedSummaryHit("doc-i");
    SetRow("doc-i", "", "/data/hybrid_name.md", R"({"doc_title":"Spoofed"})");
    const auto result_hit = Run("auto", false);
    const auto* hit = Find(result_hit, "doc-i");
    ASSERT_NE(hit, nullptr);
    EXPECT_EQ(hit->metadata.at("doc_title"), "hybrid_name");
}

}  // namespace
}  // namespace cortrix::query
