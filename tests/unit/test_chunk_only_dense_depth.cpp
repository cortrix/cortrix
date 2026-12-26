#include <gtest/gtest.h>
#include <algorithm>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include "cortrix/common/block_types.h"
#include "cortrix/id/hash.h"
#include "cortrix/query/live_single_unit_executor.h"
#include "cortrix/query/query_context.h"
#include "cortrix/query/rrf_fusion.h"
#include "cortrix/spc/contextual_store.h"
#include "cortrix/spc/onnx_embedder.h"
#include "fake_doc_discovery_deps.h"

namespace cortrix::query {
namespace {
using cortrix::doc_summary::test::DiscoveryPoolHarness;
using Hits = std::vector<std::pair<uint64_t, float>>;
constexpr const char* kNs = "chunk-depth-ns";
class ChunkOnlyDenseDepth : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = std::filesystem::temp_directory_path() /
                (std::string("cortrix_chunk_depth_") +
                 ::testing::UnitTest::GetInstance()->current_test_info()->name());
        std::filesystem::remove_all(root_);
        harness_ = std::make_unique<DiscoveryPoolHarness>(root_);
        ASSERT_TRUE(harness_->Admit(kNs).ok());
        ASSERT_TRUE(embedder_.Init().ok());
        harness_->fake_index()->set_respect_k(true);
    }
    void TearDown() override {
        harness_.reset();
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }
    // A chunk row as the executor resolves it: block_id is the child_id's hash.
    uint64_t SeedChunk(const std::string& doc_id, const std::string& child_id,
                       const std::string& text, bool create_doc = true) {
        const uint64_t block_id = id::HashChildIdToBlockId(child_id);
        harness_->WithStore(kNs, [&](CortrixStore& store) {
            if (create_doc) {
                CortrixDoc doc;
                doc.doc_id = doc_id;
                doc.source_type = "test";
                store.doc_create(doc);  // a later chunk of the same document: harmless
            }
            CortrixBlock b;
            b.block_id = block_id;
            b.doc_id = doc_id;
            b.child_id = child_id;
            b.block_type = static_cast<int>(kBlockFile);
            b.content_text = text;
            b.metadata_json = "{}";
            b.data = {0x01};  // blocks.data is NOT NULL
            ASSERT_EQ(store.block_insert(b), 0);
        });
        return block_id;
    }

    // A hype question block that votes for `source_child_id`.
    void SeedHypeVote(const std::string& doc_id, const std::string& source_child_id,
                      uint64_t block_id) {
        harness_->WithStore(kNs, [&](CortrixStore& store) {
            CortrixBlock b;
            b.block_id = block_id;
            b.doc_id = doc_id;
            b.block_type = static_cast<int>(kBlockHypeQuestion);
            b.content_text = "a question about the chunk";
            b.metadata_json = nlohmann::json{{"source_child_id", source_child_id}}.dump();
            b.data = {0x01};
            ASSERT_EQ(store.block_insert(b), 0);
        });
    }

    // A contextual point's label row; the index then returns the label, which has
    // no blocks row of its own.
    uint64_t SeedContextualLabel(const std::string& child_id, uint64_t chunk_block_id) {
        const uint64_t label = cortrix::spc::DeriveContextualVecLabel(child_id);
        harness_->WithStore(kNs, [&](CortrixStore& store) {
            cortrix::spc::ContextualVecLabelRow row;
            row.label = label;
            row.block_id = chunk_block_id;
            row.child_id = child_id;
            ASSERT_TRUE(cortrix::spc::WriteContextualVecLabel(store.db_handle(), row).ok());
        });
        return label;
    }

    void SeedCrowded(bool chunks_first = false) {
        Hits chunks, enriched;
        for (int i = 0; i < 20; ++i) {
            const std::string child = "c" + std::string(i < 10 ? "0" : "") + std::to_string(i);
            const auto id = SeedChunk("doc", child, "chunk text");
            chunks.emplace_back(id, 1.0f);
            for (int j = 0; j < 3; ++j) {
                const uint64_t hype = 1000 + i * 3 + j;
                SeedHypeVote("doc", child, hype);
                enriched.emplace_back(hype, 0.1f);
            }
            enriched.emplace_back(SeedContextualLabel(child, id), 0.2f);
        }
        Hits hits = chunks_first ? chunks : enriched;
        const auto& tail = chunks_first ? enriched : chunks;
        hits.insert(hits.end(), tail.begin(), tail.end());
        harness_->fake_index()->set_search_result(std::move(hits));
    }
    retrieval::NamespaceQueryResult Run(const std::string& route = "simple") {
        QueryContext ctx;
        ctx.query = "chunk query";
        ctx.top_k = 5;
        ctx.granularity = "chunk";
        ctx.rerank = false;
        ctx.enable_vector = true;
        ctx.enable_bm25 = false;
        ctx.enable_sparse = false;
        ctx.routing_path = route;
        LiveSingleUnitExecutor exec(harness_->ipool(), embedder_, fusion_, nullptr, nullptr,
                                    /*candidate_multiplier=*/3, /*max_candidates=*/50);
        return exec.ExecuteForNamespace(ctx, kNs);
    }
    void CheckCrowded(const std::string& route) {
        SeedCrowded();
        auto result = Run(route);
        ASSERT_EQ(result.chunks.size(), 5u);
        for (const auto& chunk : result.chunks) {
            EXPECT_GE(std::string(chunk.child_id), "c00");
            EXPECT_LE(std::string(chunk.child_id), "c19");
        }
    }
    void AppendChunks(Hits& hits, const std::string& doc_id, int count, bool create_doc = true) {
        for (int i = 0; i < count; ++i) {
            const auto child_id = doc_id + "-chunk-" + std::to_string(i);
            hits.emplace_back(SeedChunk(doc_id, child_id, "chunk text", create_doc && i == 0),
                              static_cast<float>(hits.size() + 1));
        }
    }
    void SeedSoftDeletedChunks(int hidden_count, int live_count) {
        Hits hits;
        AppendChunks(hits, "doc-old", hidden_count);
        AppendChunks(hits, "doc", live_count);
        harness_->WithStore(kNs, [](CortrixStore& store) {
            ASSERT_EQ(store.doc_soft_delete("doc-old", /*now_ms=*/1), 0);
        });
        harness_->fake_index()->set_search_result(std::move(hits));
    }
    void CheckSoftDeletedChunks(const std::string& route) {
        SeedSoftDeletedChunks(60, 20);
        const auto result = Run(route);
        EXPECT_EQ(harness_->fake_index()->search_ks(), std::vector<int>({45, 90}));
        ASSERT_EQ(result.chunks.size(), 5u);
        for (int i = 0; i < 5; ++i) {
            EXPECT_EQ(std::string(result.chunks[i].child_id), "doc-chunk-" + std::to_string(i));
        }
    }
    std::filesystem::path root_;
    std::unique_ptr<DiscoveryPoolHarness> harness_;
    OnnxEmbedder embedder_{""};
    RRFFusion fusion_;
};

TEST_F(ChunkOnlyDenseDepth, SimpleRouteKeepsChunkHitsWhenEnrichedPointsCrowdThePool) {
    CheckCrowded("simple");
}
TEST_F(ChunkOnlyDenseDepth, ChatRouteKeepsChunkHitsWhenEnrichedPointsCrowdThePool) {
    CheckCrowded("chat");
}
TEST_F(ChunkOnlyDenseDepth, SoftDeletedChunksDoNotCrowdOutLiveOnesOnSimple) {
    CheckSoftDeletedChunks("simple");
}
TEST_F(ChunkOnlyDenseDepth, SoftDeletedChunksDoNotCrowdOutLiveOnesOnChat) {
    CheckSoftDeletedChunks("chat");
}
TEST_F(ChunkOnlyDenseDepth, ReplacedVersionDoesNotCrowdOutTheLiveOne) {
    auto create_version = [&](const std::string& doc_id, DocStatus status, const char* created_at) {
        harness_->WithStore(kNs, [&](CortrixStore& store) {
            CortrixDoc doc;
            doc.doc_id = doc_id;
            doc.source_type = "http_upload";
            doc.source_path = "a.md";
            doc.status = status;
            ASSERT_EQ(store.doc_create(doc), 0);
            const std::string sql = std::string("UPDATE documents SET created_at = '") +
                                    created_at + "' WHERE doc_id = '" + doc_id + "'";
            ASSERT_EQ(sqlite3_exec(store.db_handle(), sql.c_str(), nullptr, nullptr, nullptr),
                      SQLITE_OK);
        });
    };
    create_version("doc-v1", DocStatus::kReady, "2026-10-01T00:00:00.000Z");
    create_version("doc-v2", DocStatus::kProcessing, "2026-10-02T00:00:00.000Z");
    Hits hits;
    AppendChunks(hits, "doc-v1", 60, /*create_doc=*/false);
    AppendChunks(hits, "doc-v2", 20, /*create_doc=*/false);
    harness_->WithStore(kNs, [](CortrixStore& store) {
        int64_t retired = 0;
        ASSERT_EQ(store.doc_publish_version("doc-v2", /*now_ms=*/1, &retired), 0);
        ASSERT_EQ(retired, 1);
    });
    harness_->fake_index()->set_search_result(std::move(hits));

    const auto result = Run();
    EXPECT_EQ(harness_->fake_index()->search_ks(), std::vector<int>({45, 90}));
    ASSERT_EQ(result.chunks.size(), 5u);
    for (const auto& chunk : result.chunks) {
        EXPECT_EQ(chunk.metadata.at("doc_id"), "doc-v2");
    }
}
TEST_F(ChunkOnlyDenseDepth, HiddenChunksDoNotWidenWhenEnoughAreVisible) {
    SeedSoftDeletedChunks(20, 30);
    EXPECT_EQ(Run().chunks.size(), 5u);
    EXPECT_EQ(harness_->fake_index()->search_ks(), std::vector<int>({45}));
}
TEST_F(ChunkOnlyDenseDepth, OnlyHiddenChunksStopAtTheCap) {
    SeedSoftDeletedChunks(2000, 0);
    const auto result = Run();
    EXPECT_TRUE(result.chunks.empty());
    EXPECT_TRUE(result.error_code.empty());
    EXPECT_EQ(harness_->fake_index()->search_ks(), std::vector<int>({45, 90, 180, 360, 720}));
}
TEST_F(ChunkOnlyDenseDepth, FirstPassAlreadyEnough) {
    SeedCrowded(/*chunks_first=*/true);
    auto result = Run();
    ASSERT_EQ(result.chunks.size(), 5u);
    for (int i = 0; i < 5; ++i) EXPECT_EQ(std::string(result.chunks[i].child_id), "c0" + std::to_string(i));
    EXPECT_EQ(harness_->fake_index()->search_ks(), std::vector<int>({45}));
}
TEST_F(ChunkOnlyDenseDepth, StopsWhenIndexExhausted) {
    Hits hits, chunks;
    for (int i = 0; i < 3; ++i) chunks.emplace_back(SeedChunk("doc", "c0" + std::to_string(i), "text"), 1.0f);
    for (int i = 0; i < 50; ++i) {
        SeedHypeVote("doc", "c00", 1000 + i);
        hits.emplace_back(1000 + i, 0.1f);
    }
    hits.insert(hits.end(), chunks.begin(), chunks.end());
    harness_->fake_index()->set_search_result(hits);
    auto result = Run();
    EXPECT_EQ(result.chunks.size(), 3u);
    EXPECT_EQ(harness_->fake_index()->search_ks(), std::vector<int>({45, 90}));
}
TEST_F(ChunkOnlyDenseDepth, StopsAtTheCap) {
    SeedChunk("doc", "source", "text");
    Hits hits;
    for (int i = 0; i < 2000; ++i) {
        SeedHypeVote("doc", "source", 1000 + i);
        hits.emplace_back(1000 + i, 0.1f);
    }
    harness_->fake_index()->set_search_result(hits);
    auto result = Run();
    EXPECT_TRUE(result.chunks.empty());
    EXPECT_TRUE(result.error_code.empty());
    EXPECT_EQ(harness_->fake_index()->search_ks(), std::vector<int>({45, 90, 180, 360, 720}));
}
TEST_F(ChunkOnlyDenseDepth, ComplexRouteUnchanged) {
    SeedCrowded();
    EXPECT_EQ(Run("complex").chunks.size(), 5u);
    EXPECT_EQ(harness_->fake_index()->search_ks(), std::vector<int>({135}));
    // A separate control has no direct chunk hits: both auxiliary vote paths survive.
    harness_->fake_index()->set_search_result({{1000, 0.1f}, {spc::DeriveContextualVecLabel("c01"), 0.2f}});
    harness_->fake_index()->clear_search_ks();
    auto result = Run("complex");
    ASSERT_EQ(result.chunks.size(), 2u);
    EXPECT_EQ(std::string(result.chunks[0].child_id), "c00");
    EXPECT_EQ(std::string(result.chunks[1].child_id), "c01");
    EXPECT_EQ(harness_->fake_index()->search_ks(), std::vector<int>({135}));
}
}  // namespace
}  // namespace cortrix::query
