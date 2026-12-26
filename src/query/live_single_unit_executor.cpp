#include <cstdint>
#include "cortrix/query/live_single_unit_executor.h"
#include "cortrix/common/doc_title.h"  // RealDocTitle / PathStem
#include "cortrix/common/utf8_utils.h"  // SanitizeUtf8

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <utility>
#include <vector>

#include "cortrix/common/types.h"  // json alias (metadata_json flatten)
#include "cortrix/common/block_types.h"  // kBlockHypeQuestion (vector-hit split, §3.8 W2)
#include "cortrix/common/json_depth.h"  // metadata depth guard (DoS: deep-JSON dump)
#include "cortrix/doc_summary/discover_handler.h"  // RecallDocSummaryHnsw (granularity=doc/both)
#include "cortrix/doc_summary/doc_summary_types.h"  // DocDiscoveryHit
#include "cortrix/id/hash.h"
#include "cortrix/logging/logging.h"
#include "cortrix/query/bm25_searcher.h"
#include "cortrix/query/cross_ns_error.h"
#include "cortrix/query/namespace_timeout.h"
#include "cortrix/query/vector_searcher.h"
#include "cortrix/reranker/score_fusion.h"
#include "cortrix/resource/namespace_facade.h"
#include "cortrix/retrieval/sparse_codec.h"
#include "cortrix/retrieval/sparse_retriever.h"
#include "cortrix/retrieval/sparse_rrf.h"
#include "cortrix/spc/contextual_store.h"  // GetContextualVecLabel (F35-9 B dual-vector, §3.8 W2)
#include "cortrix/spc/onnx_embedder.h"
#include "cortrix/store/cortrix_store.h"
#include "cortrix/store/doc_status_lookup.h"
#include "cortrix/store/sqlite_chunk_store.h"

#include <unordered_map>
#include <unordered_set>

namespace cortrix::query {

using retrieval::NamespaceQueryResult;
using retrieval::RankedChunk;

bool ResolveSourceChildBlock(CortrixStore& store, const std::string& child_id,
                             CortrixBlock* out) {
    if (out == nullptr || child_id.empty()) return false;

    CortrixBlock source;
    const uint64_t source_block_id = id::HashChildIdToBlockId(child_id);
    if (store.block_get(source_block_id, source) == 0 && source.child_id == child_id) {
        *out = std::move(source);
        return true;
    }

    // Older or externally populated stores might not use the deterministic
    // child-to-block key. Preserve the existing reverse-index fallback so these
    // rows remain queryable, even though legacy rows cannot recover fields the
    // compact index never stored.
    cortrix::store::SqliteChunkStore reverse_store(store.db_handle());
    auto record = reverse_store.Get(child_id);
    if (!record.ok()) return false;
    *out = CortrixBlock{};
    out->child_id = record.value().child_id;
    out->parent_id = record.value().parent_id;
    out->chunk_index = record.value().chunk_index;
    out->content_text = record.value().content;
    out->score_signals = record.value().score_signals;
    return true;
}

namespace {

// Route-level deadline for the live two-route fan-out (the F04 per-NS timeout is
// enforced one level up by the ScatterGather join).
constexpr int64_t kRouteTimeoutUs = 5'000'000;  // 5s
constexpr int kHybridRrfK = 60;

struct HybridCandidate {
    RankedChunk chunk;
    std::string doc_id;
    float fused_score = 0.0f;
    float best_contribution = -1.0f;
    float best_chunk_contribution = -1.0f;
    float best_doc_contribution = -1.0f;
    float best_chunk_score = 0.0f;
    float best_doc_score = 0.0f;
    float best_chunk_rerank_score = 0.0f;
    float best_doc_rerank_score = 0.0f;
    bool has_chunk = false;
    bool has_doc = false;
    std::vector<std::string> paths;
    std::map<std::string, std::string> doc_evidence_metadata;
};

std::string MetadataValue(const RankedChunk& rc, const std::string& key) {
    auto it = rc.metadata.find(key);
    return it == rc.metadata.end() ? std::string() : it->second;
}

std::string HybridDocId(const RankedChunk& rc) {
    std::string doc_id = MetadataValue(rc, "doc_id");
    if (!doc_id.empty()) return doc_id;
    doc_id = MetadataValue(rc, "source_doc_id");
    if (!doc_id.empty()) return doc_id;
    doc_id = MetadataValue(rc, "hybrid_doc_id");
    if (!doc_id.empty()) return doc_id;
    // Compatibility fallback: a doc-path RankedChunk uses child_id=doc_id, while a
    // legacy chunk-path result may have no doc metadata. Falling back preserves the
    // candidate, but production chunk results now set doc_id explicitly below.
    return rc.child_id;
}

std::string HybridPath(const RankedChunk& rc, const std::string& fallback) {
    if (fallback == "chunk") return "chunk";
    const std::string via = MetadataValue(rc, "via_path");
    if (!via.empty()) return via;
    return fallback;
}

bool IsDocEvidencePath(const std::string& path) {
    return path != "chunk";
}

bool ContainsPath(const std::vector<std::string>& paths, const std::string& path) {
    return std::find(paths.begin(), paths.end(), path) != paths.end();
}

void AppendUniquePath(std::vector<std::string>& paths, const std::string& path) {
    if (!ContainsPath(paths, path)) paths.push_back(path);
}

std::string JoinPaths(const std::vector<std::string>& paths) {
    std::string out;
    for (std::size_t i = 0; i < paths.size(); ++i) {
        if (i > 0) out += ",";
        out += paths[i];
    }
    return out;
}

bool ShouldOverlayDocEvidence(const std::string& key) {
    return key == "doc_discovery_match_score" ||
           key == "doc_summary_match_score" ||
           key == "doc_fts5_match_score" ||
           key == "one_liner" ||
           key == "doc_title" ||
           key == "filename" ||
           key == "doc_discovery_via_path";
}

void CaptureDocEvidenceMetadata(HybridCandidate& cand, const RankedChunk& rc) {
    for (const auto& kv : rc.metadata) {
        if (kv.first == "via_path") continue;
        auto it = cand.doc_evidence_metadata.find(kv.first);
        if (it == cand.doc_evidence_metadata.end() || ShouldOverlayDocEvidence(kv.first)) {
            cand.doc_evidence_metadata[kv.first] = kv.second;
        }
    }
}

void ApplyDocEvidenceMetadata(HybridCandidate& cand) {
    for (const auto& kv : cand.doc_evidence_metadata) {
        auto it = cand.chunk.metadata.find(kv.first);
        if (it == cand.chunk.metadata.end() || ShouldOverlayDocEvidence(kv.first)) {
            cand.chunk.metadata[kv.first] = kv.second;
        }
    }
}

// Fill the per-document child-block denominator for the documents a per-NS result
// actually returned. One COUNT per DISTINCT document, mirroring the
// one-doc_get-per-document cache in the chunk path.
//
// It has to happen here rather than at the cross-NS gather: coverage is only
// meaningful over the FINAL result set, but the gather has no store handle, so the
// denominator is carried up on NamespaceQueryResult and the numerator is counted
// there. A store that cannot count leaves the document out, and the response then
// emits a null total rather than a misleading zero.
void FillDocChildBlockTotals(CortrixStore& store, const std::vector<RankedChunk>& chunks,
                             std::map<std::string, int64_t>& out) {
    for (const auto& rc : chunks) {
        auto it = rc.metadata.find("doc_id");
        if (it == rc.metadata.end() || it->second.empty()) continue;
        if (out.find(it->second) != out.end()) continue;  // one COUNT per document
        int64_t total = 0;
        if (store.child_block_count_by_doc(it->second, &total) == 0) {
            out[it->second] = total;
        }
    }
}

}  // namespace

DocEvidence ResolveDocEvidence(const cortrix::doc_summary::DocDiscoveryHit& hit,
                               const std::map<std::string, std::string>& metadata) {
    if (!hit.summary_text.empty()) return {hit.summary_text, "document_summary"};
    if (!hit.doc_title.empty()) return {hit.doc_title, "document_label"};
    auto title = metadata.find("doc_title");
    if (title != metadata.end()) return {title->second, "document_label"};
    auto path = metadata.find("source_path");
    if (path != metadata.end()) return {path->second, "document_label"};
    // Last resort: an internal id. Returning it as content is itself questionable —
    // it is useless to a reader and to a model — but changing that behavior is a
    // separate decision; here we only make it identifiable.
    return {hit.doc_id, "document_label"};
}

std::vector<RankedChunk> FuseHybridChunksByDocId(std::vector<RankedChunk> chunk_chunks,
                                                 std::vector<RankedChunk> doc_chunks,
                                                 int top_k) {
    std::vector<HybridCandidate> candidates;
    candidates.reserve(chunk_chunks.size() + doc_chunks.size());
    std::unordered_map<std::string, std::size_t> by_doc;

    auto add_path = [&](std::vector<RankedChunk>& source, const std::string& path) {
        for (std::size_t rank = 0; rank < source.size(); ++rank) {
            RankedChunk rc = std::move(source[rank]);
            const std::string doc_id = HybridDocId(rc);
            if (doc_id.empty()) continue;

            const std::string source_path = HybridPath(rc, path);
            const bool is_doc_path = IsDocEvidencePath(source_path);
            const float source_score = rc.score;
            const float source_rerank_score = rc.rerank_score;
            const float contribution =
                1.0f / (static_cast<float>(kHybridRrfK) + static_cast<float>(rank));

            if (!is_doc_path || rc.metadata.find("via_path") == rc.metadata.end()) {
                rc.metadata["via_path"] = source_path;
            }
            if (rc.metadata.find("doc_id") == rc.metadata.end()) rc.metadata["doc_id"] = doc_id;
            if (rc.metadata.find("source_doc_id") == rc.metadata.end()) {
                rc.metadata["source_doc_id"] = doc_id;
            }
            rc.metadata["hybrid_doc_id"] = doc_id;
            rc.metadata["hybrid_source_path"] = source_path;
            rc.metadata["hybrid_source_score"] = std::to_string(source_score);
            rc.metadata["hybrid_source_rerank_score"] = std::to_string(source_rerank_score);

            auto it = by_doc.find(doc_id);
            if (it == by_doc.end()) {
                HybridCandidate cand;
                cand.doc_id = doc_id;
                cand.chunk = std::move(rc);
                cand.fused_score = contribution;
                cand.best_contribution = contribution;
                AppendUniquePath(cand.paths, source_path);
                if (is_doc_path) {
                    cand.has_doc = true;
                    cand.best_doc_contribution = contribution;
                    cand.best_doc_score = source_score;
                    cand.best_doc_rerank_score = source_rerank_score;
                    CaptureDocEvidenceMetadata(cand, cand.chunk);
                } else {
                    cand.has_chunk = true;
                    cand.best_chunk_contribution = contribution;
                    cand.best_chunk_score = source_score;
                    cand.best_chunk_rerank_score = source_rerank_score;
                }
                by_doc.emplace(cand.doc_id, candidates.size());
                candidates.push_back(std::move(cand));
                continue;
            }

            // A repeat of a known document only updates its best evidence per path;
            // the fused score is computed from those bests after both paths are read.
            HybridCandidate& cand = candidates[it->second];
            AppendUniquePath(cand.paths, source_path);

            if (is_doc_path) {
                cand.has_doc = true;
                CaptureDocEvidenceMetadata(cand, rc);
                if (contribution > cand.best_doc_contribution) {
                    cand.best_doc_contribution = contribution;
                    cand.best_doc_score = source_score;
                    cand.best_doc_rerank_score = source_rerank_score;
                }
                // Keep a doc pseudo-result only when no chunk representative exists.
                if (!cand.has_chunk && contribution > cand.best_contribution) {
                    rc.metadata["hybrid_source_path"] = source_path;
                    cand.chunk = std::move(rc);
                    cand.best_contribution = contribution;
                }
                continue;
            }

            cand.has_chunk = true;
            if (contribution > cand.best_chunk_contribution) {
                cand.best_chunk_contribution = contribution;
                cand.best_chunk_score = source_score;
                cand.best_chunk_rerank_score = source_rerank_score;
            }
            // User-facing hybrid result should be the best chunk if one exists; doc
            // evidence remains attached via metadata. This avoids returning an LLM
            // pseudo-document when an actual passage for the same doc is available.
            if (contribution > cand.best_contribution ||
                IsDocEvidencePath(MetadataValue(cand.chunk, "via_path"))) {
                rc.metadata["hybrid_source_path"] = source_path;
                cand.chunk = std::move(rc);
                cand.best_contribution = contribution;
                ApplyDocEvidenceMetadata(cand);
            }
        }
    };

    add_path(chunk_chunks, "chunk");
    add_path(doc_chunks, "doc");

    // RRF over doc_id: each path counts a document once, at its best rank (MaxP on
    // the chunk path), and the two paths add up. Summing every chunk instead would
    // let a document's chunk count decide its rank, so a long, loosely related
    // document would outrank the passage the reranker put first.
    for (HybridCandidate& cand : candidates) {
        cand.fused_score = (cand.has_chunk ? cand.best_chunk_contribution : 0.0f) +
                           (cand.has_doc ? cand.best_doc_contribution : 0.0f);
    }

    // Ties go to the stronger best chunk, then to the first seen.
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const HybridCandidate& a, const HybridCandidate& b) {
                         if (a.fused_score != b.fused_score) return a.fused_score > b.fused_score;
                         if (a.has_chunk != b.has_chunk) return a.has_chunk;
                         return a.has_chunk && a.best_chunk_score > b.best_chunk_score;
                     });

    const int k = top_k < 1 ? 1 : top_k;
    std::vector<RankedChunk> fused;
    fused.reserve(std::min<std::size_t>(candidates.size(), static_cast<std::size_t>(k)));
    for (HybridCandidate& cand : candidates) {
        ApplyDocEvidenceMetadata(cand);
        cand.chunk.score = cand.fused_score;
        cand.chunk.metadata["doc_id"] = cand.doc_id;
        cand.chunk.metadata["source_doc_id"] = cand.doc_id;
        cand.chunk.metadata["hybrid_doc_id"] = cand.doc_id;
        cand.chunk.metadata["hybrid_rrf_score"] = std::to_string(cand.fused_score);
        cand.chunk.metadata["hybrid_paths"] = JoinPaths(cand.paths);
        cand.chunk.metadata["hybrid_has_chunk"] = cand.has_chunk ? "true" : "false";
        cand.chunk.metadata["hybrid_has_doc"] = cand.has_doc ? "true" : "false";
        if (cand.has_chunk) {
            cand.chunk.metadata["hybrid_chunk_score"] = std::to_string(cand.best_chunk_score);
            cand.chunk.metadata["hybrid_chunk_rerank_score"] =
                std::to_string(cand.best_chunk_rerank_score);
        }
        if (cand.has_doc) {
            cand.chunk.metadata["hybrid_doc_score"] = std::to_string(cand.best_doc_score);
            cand.chunk.metadata["hybrid_doc_rerank_score"] =
                std::to_string(cand.best_doc_rerank_score);
        }
        if (cand.has_chunk && cand.has_doc) {
            cand.chunk.metadata["via_path"] = "hybrid";
        } else if (cand.has_chunk) {
            cand.chunk.metadata["via_path"] = "chunk";
        } else if (!cand.paths.empty()) {
            cand.chunk.metadata["via_path"] = cand.paths.front();
        }
        fused.push_back(std::move(cand.chunk));
        if (static_cast<int>(fused.size()) >= k) break;
    }
    return fused;
}

void FlattenMetadataIntoMap(const std::string& metadata_json,
                            std::map<std::string, std::string>& out) {
    if (metadata_json.empty()) return;
    try {
        json parsed = json::parse(metadata_json);
        if (!parsed.is_object()) return;  // only object-shaped metadata flattens
        // Defense-in-depth: ingest now rejects over-deep metadata (json_depth.h), but
        // data stored before that guard -- or via any path that bypassed it -- could
        // still be deep enough to overflow the stack inside the it.value().dump()
        // below (a stack overflow is a SIGSEGV the catch cannot stop). Skip flattening
        // such a value rather than crash the query worker.
        if (JsonExceedsMaxDepth(parsed)) return;
        for (auto it = parsed.begin(); it != parsed.end(); ++it) {
            // Keep string values verbatim (so beir_corpus_id stays its raw id, not a
            // quoted "\"id\""); serialize any non-string scalar/array/object via dump()
            // so it survives as text in the string→string result map.
            out[it.key()] = it.value().is_string()
                                ? it.value().get<std::string>()
                                : it.value().dump();
        }
    } catch (...) {
        // Invalid metadata JSON: ignore, leave the map as-is (post_filter.cpp parity).
    }
}

VectorHitPath ClassifyVectorHit(int block_type, const std::string& block_child_id,
                                const std::string& metadata_json,
                                std::string* out_child_id) {
    if (block_type == static_cast<int>(cortrix::kBlockHypeQuestion)) {
        // F38-4 expansion: a hype hit is a vote FOR its source chunk. No valid
        // source_child_id (legacy row / corrupt metadata) → dropped, never surfaced
        // as its own result (the question text must not impersonate a chunk).
        json j = json::parse(metadata_json, nullptr, /*allow_exceptions=*/false);
        if (!j.is_discarded() && j.is_object()) {
            auto it = j.find("source_child_id");
            if (it != j.end() && it->is_string()) {
                std::string src = it->get<std::string>();
                if (!src.empty()) {
                    *out_child_id = std::move(src);
                    return VectorHitPath::kHype;
                }
            }
        }
        return VectorHitPath::kDropped;
    }
    if (block_child_id.empty()) return VectorHitPath::kDropped;
    *out_child_id = block_child_id;
    return VectorHitPath::kDense;
}

LiveSingleUnitExecutor::LiveSingleUnitExecutor(cortrix::resource::INamespacePool& pool,
                                               cortrix::OnnxEmbedder& embedder,
                                               RRFFusion& fusion,
                                               reranker::IReranker* reranker,
                                               cortrix::retrieval::SparseIndexRegistry* sparse_registry,
                                               int candidate_multiplier,
                                               int max_candidates,
                                               bool doc_fts5_fallback_enabled)
    : pool_(pool),
      embedder_(embedder),
      fusion_(fusion),
      reranker_(reranker),
      sparse_registry_(sparse_registry),
      candidate_multiplier_(candidate_multiplier < 1 ? 1 : candidate_multiplier),
      max_candidates_(max_candidates < 1 ? 1 : max_candidates),
      doc_fts5_fallback_enabled_(doc_fts5_fallback_enabled) {}

void LiveSingleUnitExecutor::set_namespace_exists_check(
    std::function<bool(const std::string&)> check) {
    namespace_exists_ = std::move(check);
}

void LiveSingleUnitExecutor::FillAcquireFailure(const std::string& namespace_id,
                                                NamespaceQueryResult& out) const {
    // The pool refuses both a namespace that was never created and one that exists
    // but did not load, so only the existence check can tell them apart. It runs
    // here, after the failure, so a namespace that is acquired never pays for it.
    if (namespace_exists_ && !namespace_exists_(namespace_id)) {
        const auto& info = GetCrossNsErrorInfo(CrossNsErrorCode::kNsNotFound);
        out.error_code = info.cx_code;
        out.error_category = agent_friendly::ToString(info.category);
        out.retryable = info.retryable;
        // Serialization adds "ns_id" and "namespace" from the requested name.
        out.structured_data = nlohmann::json::object();
        return;
    }
    // The namespace exists, or no check is installed (auth enabled: authorization
    // already rejected namespaces that do not exist). "unavailable" does not say
    // why it could not be acquired.
    const auto& info = GetCrossNsErrorInfo(CrossNsErrorCode::kIndexCorrupt);
    out.error_code = info.cx_code;
    out.error_category = agent_friendly::ToString(info.category);
    out.retryable = info.retryable;
    out.structured_data = {{"index_state", "unavailable"}};
}

int LiveSingleUnitExecutor::CandidateK(int top_k, float oversample) const {
    int k = top_k < 1 ? 1 : top_k;
    int os = oversample > 1.0f ? static_cast<int>(std::ceil(oversample)) : 1;
    long long cand = static_cast<long long>(k) * candidate_multiplier_ * os;
    if (cand > max_candidates_) cand = max_candidates_;
    if (cand < k) cand = k;
    return static_cast<int>(cand);
}

NamespaceQueryResult LiveSingleUnitExecutor::ExecuteForNamespace(
    const QueryContext& ctx, const std::string& namespace_id, float oversample) {
    if (ctx.granularity == "doc") {
        return ExecuteDocRetrieval(ctx, namespace_id);
    }
    if (ctx.granularity == "auto" || ctx.granularity == "both") {
        return ExecuteHybridRetrieval(ctx, namespace_id, oversample);
    }
    return ExecuteChunkRetrieval(ctx, namespace_id, oversample);
}

NamespaceQueryResult LiveSingleUnitExecutor::ExecuteChunkRetrieval(
    const QueryContext& ctx, const std::string& namespace_id, float oversample) {
    using clock = std::chrono::steady_clock;
    const auto t0 = clock::now();

    NamespaceQueryResult out;
    out.namespace_id = namespace_id;

    auto finish_latency = [&]() {
        out.latency_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0)
                .count());
    };

    // A reranker is required unless the request opts out (RRF fallback) — same
    // contract as SingleUnitExecutor (a rerank=true query with no reranker is a
    // per-NS misconfiguration → CX_ERR_INDEX_CORRUPT).
    if (ctx.rerank && reranker_ == nullptr) {
        const auto& info = GetCrossNsErrorInfo(CrossNsErrorCode::kIndexCorrupt);
        out.error_code = info.cx_code;
        out.error_category = agent_friendly::ToString(info.category);
        out.retryable = info.retryable;
        out.structured_data = {{"index_state", "reranker_unconfigured"}};  // GEN-Agent #5
        finish_latency();
        return out;
    }

    // Cooperative stop: once the request's deadline has passed, the namespace returns
    // its timeout row at the next stage boundary instead of starting that stage. A
    // stage that has already started runs to its end.
    auto past_deadline = [&ctx]() {
        return ctx.deadline && clock::now() >= *ctx.deadline;
    };

    try {
        // 1. Acquire the NS façade (F05 Pool.Acquire, RAII-released at scope exit).
        if (past_deadline()) return MakeNamespaceTimeoutRow(namespace_id, t0);
        cortrix::resource::NamespaceFacade facade(pool_, namespace_id);
        Status acq = facade.Acquire();
        if (!acq.ok()) {
            // Missing (when the existence check says so) or present but not
            // loaded; see FillAcquireFailure and cross_ns_error.h anti-enumeration.
            FillAcquireFailure(namespace_id, out);
            finish_latency();
            return out;
        }

        const int candidate_k = CandidateK(ctx.top_k, oversample);
        CortrixStore& store = facade.store();

        // 2. Run the enabled per-NS recall routes. By default vector + BM25 are on
        //    and F40 sparse joins when a sparse registry is wired; search_config can
        //    disable individual routes for diagnostic ablations such as dense-only.
        //    The retrieval-link boundary keys on child_id (ULID), so each route's
        //    block_id hits are mapped to child_id by reading the per-NS store; a
        //    legacy non-child row (empty child_id) is dropped. Blocks are cached here
        //    so the final RankedChunk assembly reuses them (one block_get per
        //    distinct child).
        // F38 §8 routing contract: simple/chat are chunk-only (no hype / contextual
        // votes); complex (default) consumes the mixed ANN pool.
        const bool chunk_only_route =
            ctx.routing_path == "simple" || ctx.routing_path == "chat";

        RouteResult vector_result;
        vector_result.route_name = "vector";
        vector_result.status = RouteStatus::kSkipped;
        if (past_deadline()) return MakeNamespaceTimeoutRow(namespace_id, t0);
        // SearchWidening passes and the hit loop share this memo so each block is
        // read once per query on chunk-only routes.
        std::unordered_map<uint64_t, std::pair<CortrixBlock, std::string>> chunk_only_dense;
        std::unordered_set<uint64_t> chunk_only_rejected;
        if (ctx.enable_vector) {
            VectorSearcher vec_searcher(facade.vec_index(), embedder_);
            // Simple/chat widen until candidate_k visible chunk hits are found, the index
            // is exhausted, candidate_k*3*16 points are fetched, or time runs out.
            // Complex keeps the mixed ANN pool, including auxiliary votes.
            if (chunk_only_route) {
                std::unordered_set<std::string> checked_doc_ids;
                std::unordered_set<std::string> hidden_doc_ids;
                auto count_accepted = [&](const std::vector<std::pair<uint64_t, float>>& hits) {
                    std::vector<std::string> new_doc_ids;
                    for (const auto& hit : hits) {
                        const uint64_t block_id = hit.first;
                        if (chunk_only_dense.count(block_id) ||
                            chunk_only_rejected.count(block_id)) {
                            continue;
                        }
                        CortrixBlock block;
                        std::string child;
                        if (store.block_get(block_id, block) == 0 &&
                            ClassifyVectorHit(block.block_type, block.child_id,
                                              block.metadata_json, &child) == VectorHitPath::kDense) {
                            if (!block.doc_id.empty() &&
                                checked_doc_ids.insert(block.doc_id).second) {
                                new_doc_ids.push_back(block.doc_id);
                            }
                            chunk_only_dense.emplace(
                                block_id, std::make_pair(std::move(block), std::move(child)));
                        } else {
                            chunk_only_rejected.insert(block_id);
                        }
                    }
                    if (!new_doc_ids.empty()) {
                        auto hidden = cortrix::store::LoadHiddenDocIds(store.db_handle(), new_doc_ids);
                        // Treat a failed batch as visible. The pre-fusion filter checks again.
                        if (hidden.ok()) hidden_doc_ids.merge(hidden.value());
                    }
                    return static_cast<int>(std::count_if(
                        hits.begin(), hits.end(), [&](const auto& hit) {
                            const auto dense = chunk_only_dense.find(hit.first);
                            return dense != chunk_only_dense.end() &&
                                   !hidden_doc_ids.count(dense->second.first.doc_id);
                        }));
                };
                vector_result = vec_searcher.SearchWidening(
                    ctx.query, candidate_k, kRouteTimeoutUs, count_accepted,
                    /*want=*/candidate_k, /*max_search_k=*/candidate_k * 3 * 16);
            } else {
                vector_result = vec_searcher.Search(ctx.query, candidate_k * 3, kRouteTimeoutUs);
            }
        }

        RouteResult bm25_result;
        bm25_result.route_name = "bm25";
        bm25_result.status = RouteStatus::kSkipped;
        if (past_deadline()) return MakeNamespaceTimeoutRow(namespace_id, t0);
        if (ctx.enable_bm25) {
            BM25Searcher bm25_searcher(facade.store());
            bm25_result = bm25_searcher.Search(ctx.query, candidate_k, kRouteTimeoutUs);
        }

        // child_id → resolved chunk (text + optional metadata) cache, built as the
        // routes are converted. Dense/FTS5 resolve the full block (metadata_json);
        // a sparse-only child resolves text via the ChunkStore reverse-lookup.
        struct ChunkRow {
            std::string content_text;
            std::string metadata_json;
            std::string doc_id;  // owning document, for doc-level metadata round-trip
            ScoreSignals score_signals;
            // F34 child→parent link. Carried through because the source CortrixBlock
            // has both and dropping them here is what left RankedChunk.parent_text
            // permanently empty and ResultItem.parent_id permanently defaulted.
            std::string parent_id;       // FK → parents.parent_id ("" = not a child)
            int64_t parent_offset = -1;  // byte offset of this child inside parent_text (-1 = NULL)
        };
        std::unordered_map<std::string, ChunkRow> by_child;
        // doc_id → owning-document fields cache. The friendly source_path (the original
        // filename) and any caller-supplied metadata live on the doc ROW, not the content
        // block (the block only carries the internal materialize name). Both are surfaced
        // into result metadata below so query results / chat citations show the real file
        // name instead of an internal id. One doc_get per distinct doc in the result set.
        struct DocFields {
            std::string metadata_json;
            std::string source_path;
            std::string created_at;
        };
        std::unordered_map<std::string, DocFields> doc_meta_cache;
        auto doc_fields = [&](const std::string& doc_id) -> const DocFields& {
            static const DocFields kEmpty;
            if (doc_id.empty()) return kEmpty;
            auto it = doc_meta_cache.find(doc_id);
            if (it != doc_meta_cache.end()) return it->second;
            CortrixDoc doc;
            DocFields df;
            if (store.doc_get(doc_id, doc) == 0) {
                df.metadata_json = doc.metadata_json;
                df.source_path = doc.source_path;
                df.created_at = doc.created_at;
            }
            return doc_meta_cache.emplace(doc_id, std::move(df)).first->second;
        };

        // Convert a block_id-keyed RouteResult into a child_id-keyed ranked list
        // (RrfPath input), caching each resolved block. raw_score order is preserved
        // (the searchers already sort), so RRF rank = list position.
        auto to_child_hits = [&](const RouteResult& rr) {
            std::vector<retrieval::SparseHit> hits;
            if (!rr.ok()) return hits;
            hits.reserve(rr.items.size());
            for (const auto& it : rr.items) {
                CortrixBlock block;
                if (store.block_get(it.block_id, block) != 0) continue;
                if (block.child_id.empty()) continue;
                retrieval::SparseHit h;
                h.child_id = block.child_id;
                h.score = it.raw_score;
                by_child.emplace(block.child_id, ChunkRow{block.content_text, block.metadata_json,
                                                          block.doc_id, block.score_signals,
                                                          block.parent_id, block.parent_offset});
                hits.push_back(std::move(h));
            }
            return hits;
        };

        // Resolve derived retrieval votes through the complete source block so
        // document identity and caller metadata survive response assembly.
        auto resolve_child_row = [&](const std::string& child_id) -> bool {
            if (by_child.find(child_id) != by_child.end()) return true;
            CortrixBlock source;
            if (!ResolveSourceChildBlock(store, child_id, &source)) return false;
            by_child.emplace(
                child_id, ChunkRow{source.content_text, source.metadata_json, source.doc_id,
                                   source.score_signals, source.parent_id, source.parent_offset});
            return true;
        };

        retrieval::FivePathInput rrf_in;
        // [addendum §3.8 W2] Vector-route split (F38 §8.1 / F35-9 B): the ANN pool
        // mixes chunk points, hype-question points (block_type=16 → vote for their
        // source child) and contextual dual-vector points (no blocks row → resolved
        // through contextual_vec_labels). Each hit lands in its five-path slot;
        // simple/chat keep the chunk-only contract.
        if (vector_result.ok()) {
            std::unordered_set<std::string> dense_seen;
            std::unordered_set<std::string> hype_seen;  // ≤3 questions/chunk → dedupe votes
            rrf_in.dense.reserve(vector_result.items.size());
            for (const auto& it : vector_result.items) {
                if (chunk_only_route) {
                    const auto cached = chunk_only_dense.find(it.block_id);
                    if (cached != chunk_only_dense.end()) {
                        const auto& block = cached->second.first;
                        const auto& hit_child = cached->second.second;
                        if (!dense_seen.insert(hit_child).second) continue;
                        retrieval::SparseHit h;
                        h.child_id = hit_child;
                        h.score = it.raw_score;
                        by_child.emplace(hit_child,
                                         ChunkRow{block.content_text, block.metadata_json,
                                                  block.doc_id, block.score_signals,
                                                  block.parent_id, block.parent_offset});
                        rrf_in.dense.push_back(std::move(h));
                        continue;
                    }
                    if (chunk_only_rejected.count(it.block_id)) continue;
                }
                CortrixBlock block;
                if (store.block_get(it.block_id, block) == 0) {
                    std::string hit_child;
                    switch (ClassifyVectorHit(block.block_type, block.child_id,
                                              block.metadata_json, &hit_child)) {
                        case VectorHitPath::kDense: {
                            if (!dense_seen.insert(hit_child).second) break;
                            retrieval::SparseHit h;
                            h.child_id = hit_child;
                            h.score = it.raw_score;
                            by_child.emplace(hit_child,
                                             ChunkRow{block.content_text, block.metadata_json,
                                                      block.doc_id, block.score_signals,
                                                      block.parent_id, block.parent_offset});
                            rrf_in.dense.push_back(std::move(h));
                            break;
                        }
                        case VectorHitPath::kHype: {
                            if (chunk_only_route) break;
                            if (!hype_seen.insert(hit_child).second) break;
                            if (!resolve_child_row(hit_child)) break;
                            retrieval::SparseHit h;
                            h.child_id = hit_child;
                            h.score = it.raw_score;
                            rrf_in.hype.push_back(std::move(h));
                            break;
                        }
                        case VectorHitPath::kDropped:
                            break;
                    }
                    continue;
                }
                // No blocks row → possibly a contextual dual-vector label (F35-9 B).
                if (chunk_only_route) continue;
                if (sqlite3* label_db = store.db_handle()) {
                    auto lr = cortrix::spc::GetContextualVecLabel(label_db, it.block_id);
                    if (lr.ok() && resolve_child_row(lr.value().child_id)) {
                        retrieval::SparseHit h;
                        h.child_id = lr.value().child_id;
                        h.score = it.raw_score;
                        rrf_in.contextualized.push_back(std::move(h));
                    }
                }
            }
        }
        rrf_in.fts5 = to_child_hits(bm25_result);

        // F40 sparse path (§6.3): embed the query's sparse vector and search the
        // per-NS SPLADE inverted index. A NS with no indexed sparse vectors (or a
        // missing registry / index open failure) yields an empty list → the fusion
        // degrades to dense+FTS5 (F40 §7.2 L2 fallback), no error.
        if (past_deadline()) return MakeNamespaceTimeoutRow(namespace_id, t0);
        if (ctx.enable_sparse && sparse_registry_ != nullptr) {
            retrieval::ISparseRetriever* sparse = sparse_registry_->GetOrOpen(namespace_id);
            if (sparse != nullptr && sparse->IsAvailable()) {
                EmbedWithSparseResult sp;
                if (embedder_.EmbedWithSparse(ctx.query, &sp).ok() && !sp.sparse.empty()) {
                    retrieval::SparseVector qvec;
                    qvec.terms = sp.sparse;
                    std::vector<retrieval::SparseHit> sparse_hits =
                        sparse->Search(qvec, namespace_id, candidate_k);
                    // Resolve text for sparse-only children (no dense/fts5 hit) via the
                    // shared ChunkStore reverse-lookup (same contract as hype/ctx votes).
                    for (const auto& h : sparse_hits) {
                        if (!resolve_child_row(h.child_id)) continue;  // unresolvable → drop
                        rrf_in.sparse.push_back(h);
                    }
                }
            }
        }

        // A hidden document (soft-deleted, or a version of a file that another version
        // of it should answer for; store::HiddenDocPredicate) is invisible on every
        // route; BM25 already excludes it in SQL. Its entries leave all five lists
        // BEFORE fusion, so the survivors are ranked as though the hidden entries had
        // never been retrieved. An entry whose row carries no doc_id (the legacy
        // reverse lookup) is kept. A lookup error leaves the lists as they were before
        // this filter existed, and is logged.
        if (past_deadline()) return MakeNamespaceTimeoutRow(namespace_id, t0);
        {
            std::vector<std::string> hit_doc_ids;
            for (const auto* list : {&rrf_in.dense, &rrf_in.fts5, &rrf_in.sparse,
                                     &rrf_in.contextualized, &rrf_in.hype}) {
                for (const auto& h : *list) {
                    auto it = by_child.find(h.child_id);
                    if (it != by_child.end() && !it->second.doc_id.empty()) {
                        hit_doc_ids.push_back(it->second.doc_id);
                    }
                }
            }
            auto hidden_docs =
                cortrix::store::LoadHiddenDocIds(store.db_handle(), hit_doc_ids);
            if (!hidden_docs.ok()) {
                CORTRIX_LOG_WARN("query", "hidden-document filter skipped for ns={}: {}",
                                 namespace_id, hidden_docs.status().message());
            } else if (!hidden_docs.value().empty()) {
                const auto& gone = hidden_docs.value();
                auto drop = [&](std::vector<retrieval::SparseHit>& list) {
                    list.erase(std::remove_if(list.begin(), list.end(),
                                              [&](const retrieval::SparseHit& h) {
                                                  auto it = by_child.find(h.child_id);
                                                  return it != by_child.end() &&
                                                         gone.count(it->second.doc_id) > 0;
                                              }),
                               list.end());
                };
                drop(rrf_in.dense);
                drop(rrf_in.fts5);
                drop(rrf_in.sparse);
                drop(rrf_in.contextualized);
                drop(rrf_in.hype);
            }
        }

        // The request's filter (tags, date_range) is a property of the document, so it
        // is applied the same way and at the same point as the hidden-document filter:
        // non-matching entries leave all five lists BEFORE fusion, and the survivors are
        // ranked as though the others had never been retrieved. An entry with no doc_id
        // cannot be checked and is dropped while a filter is active.
        if (ctx.filter_spec.active()) {
            auto keep = [&](const retrieval::SparseHit& h) {
                auto it = by_child.find(h.child_id);
                if (it == by_child.end() || it->second.doc_id.empty()) return false;
                const DocFields& df = doc_fields(it->second.doc_id);
                return DocumentMatchesFilter(ctx.filter_spec, df.created_at, df.metadata_json);
            };
            for (auto* list : {&rrf_in.dense, &rrf_in.fts5, &rrf_in.sparse,
                               &rrf_in.contextualized, &rrf_in.hype}) {
                list->erase(std::remove_if(list->begin(), list->end(),
                                           [&](const retrieval::SparseHit& h) { return !keep(h); }),
                            list->end());
            }
        }

        // chunk-level multi-path RRF (F40 §9.1) — all five paths live: dense +
        // fts5 + sparse + contextualized (F35-9 B) + hype (F38 §8.1), wired by the
        // vector-route split above (addendum §3.8 W2).
        std::vector<retrieval::RrfFusedHit> fused =
            retrieval::FuseFivePathRrf(rrf_in, candidate_k);

        // [addendum §3.8 W2 · Agent-friendly principle 2] Under ?explain, each result
        // carries an `rrf_paths` field (which of the five chunk-level paths ranked
        // it) so a caller can SEE whether the ingest-LLM paths (contextualized /
        // hype_question) actually voted, not just infer it (assembled per-chunk
        // below). A caller aggregates path hit-rates from the per-result fields.

        // 3. Assemble RankedChunks from the fused child_ids using the block cache.
        std::vector<RankedChunk> ranked;
        ranked.reserve(fused.size());
        for (const auto& fh : fused) {
            auto cit = by_child.find(fh.child_id);
            if (cit == by_child.end()) continue;
            const ChunkRow& row = cit->second;
            RankedChunk rc;
            rc.child_id = fh.child_id;
            rc.chunk_text = row.content_text;
            // SPEC §1 v1.3: this path always resolves a real child block, so the
            // content is a genuine passage.
            rc.evidence_kind = "chunk";
            // F34 child→parent link (SPEC §1 v1.2). parent_text itself is filled
            // after the top_k cut, and only for the opted-in bounded window — see
            // the bounded-expansion step below.
            rc.parent_id = row.parent_id;
            rc.score = fh.rrf_score;        // pre-rerank (multi-path RRF) score
            rc.rerank_score = fh.rrf_score;  // overwritten below when reranking
            rc.score_signals = row.score_signals;
            // [§3.8 W2] Which of the five chunk-level paths ranked THIS candidate
            // (explain only). Comma-joined in label order; lets the caller confirm
            // an ingest-LLM path (contextualized/hype_question) contributed.
            if (ctx.explain && !fh.contributing_paths.empty()) {
                std::string paths;
                for (const auto& p : fh.contributing_paths) {
                    if (!paths.empty()) paths += ",";
                    paths += retrieval::ToString(p);
                }
                rc.metadata["rrf_paths"] = paths;
            }
            // Flatten metadata into TOP-LEVEL result-metadata keys (e.g. beir_corpus_id),
            // not a single opaque "metadata_json" blob — the cross-NS runner matches qrels
            // on those top-level keys (FiQA identity). Doc-level metadata (caller-supplied
            // on the row) is the base; block-level metadata overlays it (block wins on
            // collision), matching post_filter's doc→block precedence.
            const DocFields& df = doc_fields(row.doc_id);
            FlattenMetadataIntoMap(df.metadata_json, rc.metadata);
            FlattenMetadataIntoMap(row.metadata_json, rc.metadata);
            // Surface the friendly document source_path (original filename) as the
            // authoritative source name — the block only carries the internal materialize
            // name, so this overrides it so callers (search UI, chat citations) show the
            // real file name.
            if (!df.source_path.empty()) rc.metadata["source_path"] = df.source_path;
            if (!row.doc_id.empty()) {
                rc.metadata["doc_id"] = row.doc_id;
                rc.metadata["source_doc_id"] = row.doc_id;
            }
            ranked.push_back(std::move(rc));
        }

        // 4. Rerank (shared ScoreBatch + F02 RerankerScoreFusion ordering) when the
        //    request asks for it; otherwise keep the RRF order (RRF fallback path).
        if (past_deadline()) return MakeNamespaceTimeoutRow(namespace_id, t0);
        if (ctx.rerank && !ranked.empty()) {
            std::vector<const char*> passages;
            passages.reserve(ranked.size());
            for (const auto& rc : ranked) passages.push_back(rc.chunk_text.c_str());
            std::vector<float> scores =
                reranker_->ScoreBatch(ctx.query.c_str(), passages);
            for (std::size_t i = 0; i < ranked.size() && i < scores.size(); ++i) {
                ranked[i].rerank_score = scores[i];
            }
            // Fused ordering score = rerank*0.7 + rrf*0.3 (F02 §4.2-ter), local
            // sort-use only (not written into RankedChunk).
            const reranker::RerankerScoreFusion fusion;
            std::vector<std::pair<float, std::size_t>> order;
            order.reserve(ranked.size());
            for (std::size_t i = 0; i < ranked.size(); ++i) {
                const float f = fusion.ComputeRerankRrfScore(
                    ranked[i].rerank_score, ranked[i].score, ranked[i], ctx.query);
                ranked[i].score = f;
                order.emplace_back(f, i);
            }
            std::stable_sort(order.begin(), order.end(),
                             [](const auto& a, const auto& b) { return a.first > b.first; });
            std::vector<RankedChunk> sorted;
            sorted.reserve(ranked.size());
            for (const auto& [f, idx] : order) {
                (void)f;
                sorted.push_back(std::move(ranked[idx]));
            }
            ranked = std::move(sorted);
        } else {
            std::stable_sort(ranked.begin(), ranked.end(),
                             [](const RankedChunk& a, const RankedChunk& b) {
                                 return a.rerank_score > b.rerank_score;
                             });
        }

        // 5. Truncate to the caller's top_k (over-fetch was reranker recall only).
        const int top_k = ctx.top_k < 1 ? 1 : ctx.top_k;
        if (static_cast<int>(ranked.size()) > top_k) {
            ranked.resize(static_cast<std::size_t>(top_k));
        }

        // 6. Bounded parent expansion (SPEC §2 v1.2) — AFTER the cut, so a lookup is
        //    only spent on hits that are actually being returned. Opt-in: with
        //    include_parent off (the default) no parent text is fetched. Under
        //    granularity=auto/both the hybrid fuse
        //    runs after this and may drop some expanded hits; that redundancy is
        //    bounded by top_k and is accepted for V1.0 (moving the expansion past the
        //    fuse needs the facade re-acquired there — tracked as D-base work).
        //
        //    SUPERSEDED: the expansion is no longer done here at all. This layer only
        //    knows its own namespace's order, and three later stages re-order or drop
        //    results — RAG-fusion re-ordering, the LLM listwise rerank plus its trim
        //    to the requested top_k, and CRAG's halving on an ambiguous verdict.
        //    Expanding here attaches parent text to a hit that may end up ranked lower
        //    or dropped, while the hit the caller sees first carries none; the later
        //    budget pass can only clear text, never fetch it. Resolution now happens
        //    against the final response in query_wiring — see query/parent_expansion.h.
        //    What this layer owes that step is `parent_id` on every chunk, set above.

        // 7. Document-coverage denominator for the documents being returned.
        FillDocChildBlockTotals(store, ranked, out.doc_child_block_totals);

        out.chunks = std::move(ranked);
        out.error_code.clear();  // success
        finish_latency();
        return out;
    } catch (const std::exception&) {
        const auto& info = GetCrossNsErrorInfo(CrossNsErrorCode::kIndexCorrupt);
        out.chunks.clear();
        out.error_code = info.cx_code;
        out.error_category = agent_friendly::ToString(info.category);
        out.retryable = info.retryable;
        out.structured_data = {{"index_state", "query_failed"}};  // GEN-Agent #5
        finish_latency();
        return out;
    }
}

NamespaceQueryResult LiveSingleUnitExecutor::ExecuteDocRetrieval(
    const QueryContext& ctx, const std::string& namespace_id, bool exact_summary_rank) {
    using clock = std::chrono::steady_clock;
    const auto t0 = clock::now();

    NamespaceQueryResult out;
    out.namespace_id = namespace_id;
    auto finish_latency = [&]() {
        out.latency_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0)
                .count());
    };
    // Cooperative stop, as on the chunk path.
    auto past_deadline = [&ctx]() {
        return ctx.deadline && clock::now() >= *ctx.deadline;
    };

    try {
        // Acquire the NS façade (RAII-released at scope exit). A namespace that cannot
        // be acquired folds in-band exactly as on the chunk path, never thrown.
        if (past_deadline()) return MakeNamespaceTimeoutRow(namespace_id, t0);
        cortrix::resource::NamespaceFacade facade(pool_, namespace_id);
        if (!facade.Acquire().ok()) {
            FillAcquireFailure(namespace_id, out);
            finish_latency();
            return out;
        }

        const int top_k = ctx.top_k < 1 ? 1 : ctx.top_k;

        cortrix::doc_summary::DocDiscoveryCoreOptions core_opts;
        // With a filter, over-fetch so documents removed by it leave room for others.
        const bool filtered = ctx.filter_spec.active();
        core_opts.top_k = filtered ? std::min(top_k * 4, 100) : top_k;
        core_opts.fts5_fallback_enabled = doc_fts5_fallback_enabled_;
        core_opts.exact_summary_rank = exact_summary_rank;
        if (past_deadline()) return MakeNamespaceTimeoutRow(namespace_id, t0);
        cortrix::doc_summary::DocDiscoveryCoreResult core =
            cortrix::doc_summary::RunDocDiscoveryCore(
                facade.vec_index(), facade.store(), embedder_, ctx.query, core_opts);

        // Convert each doc-discovery hit into a doc-level RankedChunk. child_id = doc_id
        // (doc-level identity for this path). llm_summary hits carry summary_text;
        // fts5_fallback hits may only carry document metadata, so they become a
        // doc-level pseudo-result with the best available title/filename text.
        out.chunks.reserve(core.hits.size());
        for (const auto& h : core.hits) {
            if (static_cast<int>(out.chunks.size()) >= top_k) break;
            if (filtered) {
                CortrixDoc fdoc;
                if (facade.store().doc_get(h.doc_id, fdoc) != 0 ||
                    !DocumentMatchesFilter(ctx.filter_spec, fdoc.created_at, fdoc.metadata_json)) {
                    continue;
                }
            }
            RankedChunk rc;
            rc.child_id = h.doc_id;             // doc-level identity for this path
            rc.score = h.match_score;           // doc-discovery RRF score
            rc.rerank_score = h.match_score;    // no rerank on the doc path → mirror score
            rc.metadata["via_path"] = h.via_path;
            rc.metadata["doc_discovery_via_path"] = h.via_path;
            rc.metadata["doc_id"] = h.doc_id;
            rc.metadata["source_doc_id"] = h.doc_id;
            rc.metadata["doc_discovery_match_score"] = std::to_string(h.match_score);
            if (h.via_path == "llm_summary") {
                rc.metadata["doc_summary_match_score"] = std::to_string(h.match_score);
            } else if (h.via_path == "fts5_fallback") {
                rc.metadata["doc_fts5_match_score"] = std::to_string(h.match_score);
            }
            if (!h.one_liner.empty()) rc.metadata["one_liner"] = h.one_liner;

            // One title per hit: the document's real title, else the index value, else
            // the file name without its extension (as the index derives it). Assigned
            // after the caller's metadata is flattened, so a caller key named doc_title
            // cannot survive; if the row cannot be read the index value stands.
            CortrixDoc doc;
            std::string row_title;
            std::string row_path;
            if (facade.store().doc_get(h.doc_id, doc) == 0) {
                FlattenMetadataIntoMap(doc.metadata_json, rc.metadata);
                if (!doc.source_path.empty()) rc.metadata["source_path"] = doc.source_path;
                row_title = RealDocTitle(doc.title, doc.source_path);
                row_path = doc.source_path;
            }
            if (!h.filename.empty() && rc.metadata.find("source_path") == rc.metadata.end()) {
                rc.metadata["source_path"] = h.filename;
            }
            if (row_path.empty()) row_path = h.filename;
            std::string resolved_title = !row_title.empty() ? row_title : h.doc_title;
            if (resolved_title.empty()) resolved_title = PathStem(row_path);
            // A document stored before uploads rejected non-UTF-8 titles can still hold
            // one. Invalid bytes are replaced here, or that one hit would make the whole
            // response fail to serialize.
            resolved_title = common::SanitizeUtf8(resolved_title);
            if (resolved_title.empty()) {
                rc.metadata.erase("doc_title");
            } else {
                rc.metadata["doc_title"] = resolved_title;
            }

            // SPEC §1 v1.3: one place decides both what to show and what to call
            // it, so the two can never disagree. A hit without a summary shows the
            // same resolved title the metadata carries.
            cortrix::doc_summary::DocDiscoveryHit shown = h;
            shown.doc_title = resolved_title;
            DocEvidence evidence = ResolveDocEvidence(shown, rc.metadata);
            rc.chunk_text = std::move(evidence.content);
            rc.evidence_kind = std::move(evidence.evidence_kind);
            // Re-assert internal provenance after flattening caller-supplied document
            // metadata so a user metadata key named doc_id/source_doc_id/via_path cannot
            // break query-time candidate identity.
            rc.metadata["via_path"] = h.via_path;
            rc.metadata["doc_discovery_via_path"] = h.via_path;
            rc.metadata["doc_id"] = h.doc_id;
            rc.metadata["source_doc_id"] = h.doc_id;
            rc.metadata["doc_discovery_match_score"] = std::to_string(h.match_score);
            if (h.via_path == "llm_summary") {
                rc.metadata["doc_summary_match_score"] = std::to_string(h.match_score);
            } else if (h.via_path == "fts5_fallback") {
                rc.metadata["doc_fts5_match_score"] = std::to_string(h.match_score);
            }
            out.chunks.push_back(std::move(rc));
        }

        // Document-coverage denominator. A doc-path hit is NOT a child block, so its
        // numerator stays 0 and the response reads "0 of N" — which is the honest
        // signal: the document was selected but none of its text came back.
        FillDocChildBlockTotals(facade.store(), out.chunks, out.doc_child_block_totals);

        out.error_code.clear();  // success (an empty doc-summary set is still success)
        finish_latency();
        return out;
    } catch (const std::exception&) {
        const auto& info = GetCrossNsErrorInfo(CrossNsErrorCode::kIndexCorrupt);
        out.chunks.clear();
        out.error_code = info.cx_code;
        out.error_category = agent_friendly::ToString(info.category);
        out.retryable = info.retryable;
        out.structured_data = {{"index_state", "query_failed"}};  // GEN-Agent #5
        finish_latency();
        return out;
    }
}

NamespaceQueryResult LiveSingleUnitExecutor::ExecuteHybridRetrieval(
    const QueryContext& ctx, const std::string& namespace_id, float oversample) {
    // §8.1 hybrid branch: run BOTH paths and fuse their ranked lists with RRF before
    // the per-NS top_k cap. This keeps doc-summary candidates from being suppressed by
    // a chunk-first concatenation while avoiding raw-score comparisons across different
    // scoring scales. A per-path NS failure (error_code set) is surfaced if BOTH fail; if
    // only one fails we still return the other's results (partial success).
    using clock = std::chrono::steady_clock;
    const auto t0 = clock::now();
    NamespaceQueryResult chunk_part = ExecuteChunkRetrieval(ctx, namespace_id, oversample);
    // The doc branch keeps the over-fetch from the shared index here. Ranking the
    // summaries exactly (as granularity=doc does) would put a summary candidate in the
    // fused list for nearly every document, which changes what a default query returns
    // and how large its response is; that is a separate change.
    NamespaceQueryResult doc_part =
        ExecuteDocRetrieval(ctx, namespace_id, /*exact_summary_rank=*/false);
    auto elapsed_ms = [&]() {
        return static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0)
                .count());
    };

    NamespaceQueryResult out;
    out.namespace_id = namespace_id;
    out.latency_ms = elapsed_ms();

    const bool chunk_ok = chunk_part.error_code.empty();
    const bool doc_ok = doc_part.error_code.empty();
    if (!chunk_ok && !doc_ok) {
        // Both failed → surface the chunk path's error (the primary path).
        out.error_code = chunk_part.error_code;
        out.error_category = chunk_part.error_category;
        out.retryable = chunk_part.retryable;
        out.retry_after_ms = chunk_part.retry_after_ms;
        out.structured_data = std::move(chunk_part.structured_data);
        return out;
    }

    if (!chunk_ok) {
        out.chunks = std::move(doc_part.chunks);
        out.doc_child_block_totals = std::move(doc_part.doc_child_block_totals);
        out.error_code.clear();
        out.latency_ms = elapsed_ms();
        return out;
    }
    if (!doc_ok) {
        out.chunks = std::move(chunk_part.chunks);
        out.doc_child_block_totals = std::move(chunk_part.doc_child_block_totals);
        out.error_code.clear();
        out.latency_ms = elapsed_ms();
        return out;
    }

    // Union the two branches' denominators before the fuse picks representatives:
    // both branches counted the same documents the same way, so a merge cannot
    // disagree, and the fuse only drops items, never introduces a new document.
    out.doc_child_block_totals = std::move(chunk_part.doc_child_block_totals);
    for (auto& kv : doc_part.doc_child_block_totals) {
        out.doc_child_block_totals.emplace(kv.first, kv.second);
    }

    out.chunks = FuseHybridChunksByDocId(std::move(chunk_part.chunks),
                                         std::move(doc_part.chunks),
                                         ctx.top_k);
    out.error_code.clear();  // success (at least one path succeeded)
    out.latency_ms = elapsed_ms();
    return out;
}

}  // namespace cortrix::query
