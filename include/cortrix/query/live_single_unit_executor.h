#pragma once
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "cortrix/doc_summary/doc_summary_types.h"  // DocDiscoveryHit (ResolveDocEvidence)
#include "cortrix/query/i_scatter_executor.h"
#include "cortrix/query/query_context.h"
#include "cortrix/query/rrf_fusion.h"
#include "cortrix/reranker.h"
#include "cortrix/resource/namespace_pool.h"
#include "cortrix/retrieval/cross_ns_types.h"
#include "cortrix/retrieval/sparse_index_registry.h"

namespace cortrix {
class OnnxEmbedder;
class CortrixStore;
struct CortrixBlock;
}  // namespace cortrix

namespace cortrix::query {

/// Resolve a derived retrieval vote back to the complete source child row.
///
/// HyPE and contextualized-vector hits carry a source child ID rather than the
/// source block ID. The returned block must retain document and metadata fields
/// so the public query response can reconstruct caller-supplied source identity.
bool ResolveSourceChildBlock(CortrixStore& store, const std::string& child_id,
                             CortrixBlock* out);

/// Parse a block's raw metadata_json and flatten its top-level fields into a
/// RankedChunk.metadata map (string→string). Each top-level key becomes a map
/// entry: string values are kept verbatim; non-string values are serialized with
/// json::dump() so the original scalar/array survives as text. This makes the
/// document's identity fields (e.g. beir_corpus_id) addressable as TOP-LEVEL
/// result-metadata keys — the cross-NS runner matches qrels on those keys, so
/// stuffing the whole blob under a single "metadata_json" key hid the identity
/// (the FiQA result-identity bug). Invalid / non-object JSON is ignored (no throw,
/// existing entries untouched), mirroring post_filter.cpp's try-catch tolerance.
void FlattenMetadataIntoMap(const std::string& metadata_json,
                            std::map<std::string, std::string>& out);

/// addendum §3.8 W2 (F38 §8.1 split): classify one vector-route ANN hit for the
/// five-path RRF. A normal child block votes dense under its own child_id; a
/// hype_question block (block_type=16) votes hype under its SOURCE child
/// (metadata_json.source_child_id — the F38-4 expansion; the question text never
/// impersonates a chunk). kDropped = missing identity (legacy row / bad metadata).
/// Contextual dual-vector hits are NOT classified here — they have no blocks row
/// (the caller resolves them through contextual_vec_labels).
enum class VectorHitPath { kDense, kHype, kDropped };
VectorHitPath ClassifyVectorHit(int block_type, const std::string& block_child_id,
                                const std::string& metadata_json,
                                std::string* out_child_id);

/// Resolve what a doc-discovery hit can actually show as `content`, and say which it
/// is (SPEC §1 v1.3 evidence_kind).
///
/// Extracted as a pure function because this five-level fallback is the whole reason
/// evidence_kind exists, and it is otherwise only reachable through a live
/// doc-summary index: without this seam the branch that returns an internal document
/// id as "content" could not be tested at all.
///
/// Precedence, highest first: the generated summary; the hit's title; a title carried
/// on the document metadata; the document's filename; the internal document id. Only
/// the first is a description of the document — the other four are labels that carry
/// no body evidence, so they all report "document_label". The caller's question is
/// "can I cite this?", and for those four the answer is no.
struct DocEvidence {
    std::string content;
    std::string evidence_kind;
};
DocEvidence ResolveDocEvidence(const cortrix::doc_summary::DocDiscoveryHit& hit,
                               const std::map<std::string, std::string>& metadata);

/// Hybrid RRF for granularity=auto/both. The fusion identity is the owning doc_id
/// (metadata.doc_id / source_doc_id), not child_id, so a doc-summary candidate and
/// its best chunk candidate reinforce each other instead of remaining disjoint. If a
/// document has both chunk and doc-summary evidence, the chunk is kept as the
/// user-facing representative and the doc evidence is preserved in metadata. Each
/// path counts a document once, at its best rank, so a document's score is its best
/// chunk contribution plus its best doc-path contribution, however many chunks it has.

std::vector<retrieval::RankedChunk> FuseHybridChunksByDocId(
    std::vector<retrieval::RankedChunk> chunk_chunks,
    std::vector<retrieval::RankedChunk> doc_chunks,
    int top_k);

/// LiveSingleUnitExecutor — the D3.5 IScatterExecutor that runs F04's per-NS
/// pipeline against the live MVP retrieval stack (Q2 wiring).
///
/// Why a purpose-built executor rather than the stock SingleUnitExecutor: F02's
/// reranker reverse-looks-up chunk_text from a ChunkStore that is bound at
/// construction, but Cortrix has one store PER namespace (the per-request
/// NamespaceFacade). A single global reranker therefore cannot serve every NS's
/// store. This executor solves that by keeping the reranker's stateless ONNX
/// scoring (ScoreBatch — thread-safe, store-independent) shared, while binding the
/// chunk-text lookup to the current NS's store per call. The fusion ordering
/// mirrors F02 OnnxReranker::Rerank exactly (RerankerScoreFusion 0.7/0.3), so the
/// single-NS result matches the frozen reranker contract.
///
/// Per ExecuteForNamespace(ns): Acquire facade → Vector+BM25 → RRF (block_id) →
/// resolve child_id/chunk_text/metadata from the NS store → rerank (shared
/// ScoreBatch + RerankerScoreFusion) when ctx.rerank, else RRF order → truncate to
/// top_k → NamespaceQueryResult. Failures are folded in-band as a per-namespace
/// row, never thrown: a namespace the pool cannot hand out is CX_ERR_NS_NOT_FOUND
/// when the existence check (set_namespace_exists_check) says it does not exist,
/// and CX_ERR_INDEX_CORRUPT otherwise; a store fault is CX_ERR_INDEX_CORRUPT.
class LiveSingleUnitExecutor : public IScatterExecutor {
public:
    /// @param pool      the F05 namespace pool (NOT owned).
    /// @param embedder  shared F03 OnnxEmbedder for the vector route (NOT owned).
    /// @param fusion    shared inner-RRF for vector+bm25 (NOT owned).
    /// @param reranker  shared F02 reranker; its ScoreBatch is used per NS. May be
    ///                 null only if every query sets rerank=false.
    /// @param sparse_registry  F40 per-NS SPLADE index owner (NOT owned). When non-
    ///                 null the executor runs chunk-level 5-path RRF (dense + sparse
    ///                 + FTS5; contextualized/hype fed empty until F35/F38 wire in);
    ///                 when null it runs the dense+FTS5 (2-route) RRF only. A NS with
    ///                 no indexed sparse vectors yields an empty sparse list → the
    ///                 fusion degrades to the other paths (F40 §7.2 L2 fallback).
    /// @param candidate_multiplier / max_candidates  over-fetch sizing (F02 §top_N).
    /// @param doc_fts5_fallback_enabled  whether the doc path runs F41 doc-level
    ///                 FTS5 fallback in addition to doc-summary HNSW.
    LiveSingleUnitExecutor(cortrix::resource::INamespacePool& pool,
                           cortrix::OnnxEmbedder& embedder,
                           RRFFusion& fusion,
                           reranker::IReranker* reranker,
                           cortrix::retrieval::SparseIndexRegistry* sparse_registry = nullptr,
                           int candidate_multiplier = 3,
                           int max_candidates = 50,
                           bool doc_fts5_fallback_enabled = true);

    /// Per-NS entry. Dispatches on ctx.granularity (F41 §6.2 / §8.1):
    ///   "auto" | "both" → ExecuteHybridRetrieval (chunk + doc-summary fallback);
    ///   "chunk" (and any unknown value) → ExecuteChunkRetrieval (explicit baseline);
    ///   "doc"  → ExecuteDocRetrieval (F41 doc-discovery core: doc_summary HNSW +
    ///             optional doc-level FTS5 fallback);
    /// The cross-NS gather/dedupe (ScatterGather) is granularity-agnostic and untouched.
    retrieval::NamespaceQueryResult ExecuteForNamespace(
        const QueryContext& ctx,
        const std::string& namespace_id,
        float oversample = 1.0f) override;

    /// candidate_k = min(top_k × multiplier × ceil(oversample), max_candidates),
    /// clamped to >= top_k and >= 1 (mirrors SingleUnitExecutor::CandidateK).
    int CandidateK(int top_k, float oversample) const;

    /// Optional check that tells a namespace that does not exist from one that
    /// exists but could not be acquired from the pool. It is called only after
    /// Acquire() fails, never on the success path. Returning false reports the row
    /// as CX_ERR_NS_NOT_FOUND; returning true, or no check at all, keeps
    /// CX_ERR_INDEX_CORRUPT with index_state "unavailable". A check that cannot
    /// tell (for example, its own lookup failed) must return true: false is a
    /// claim that the name is wrong.
    ///
    /// Install it only when the caller may learn which namespaces exist. With auth
    /// enabled it stays unset: authorization has already rejected every namespace
    /// the caller cannot read, missing ones included (403 CX_ERR_NS_UNAUTHORIZED).
    /// Set it before the executor serves queries; it is not synchronized. The check
    /// runs on executor worker threads, so it must be safe to call concurrently.
    void set_namespace_exists_check(std::function<bool(const std::string&)> check);

private:
    /// The per-namespace row for a failed pool Acquire(). The one place both the
    /// chunk and the doc path build it, so the two cannot disagree.
    void FillAcquireFailure(const std::string& namespace_id,
                            retrieval::NamespaceQueryResult& out) const;

    /// The existing chunk-level per-NS pipeline (Vector+BM25[+sparse] → multi-path RRF →
    /// rerank → top_k). The granularity=chunk path calls it as the explicit baseline.
    retrieval::NamespaceQueryResult ExecuteChunkRetrieval(
        const QueryContext& ctx, const std::string& namespace_id, float oversample);

    /// granularity=doc (§8.1 doc branch ≅ GET /documents/discover): run the shared
    /// F41 doc-discovery core (doc_summary HNSW + doc-level FTS5 fallback + doc_id
    /// RRF), surfaced as doc-level RankedChunks (child_id = doc_id). No rerank (doc
    /// summaries / doc pseudos are not chunk passages). A NS with no doc candidates
    /// returns an empty success result (not an error). `exact_summary_rank` is passed to
    /// the core (DocDiscoveryCoreOptions); the hybrid path clears it.
    retrieval::NamespaceQueryResult ExecuteDocRetrieval(
        const QueryContext& ctx, const std::string& namespace_id,
        bool exact_summary_rank = true);

    /// granularity=auto/both (§8.1 hybrid branch): run the chunk path AND the doc path,
    /// then fuse the two ranked lists with doc_id-keyed RRF before top_k. If a doc has
    /// both chunk and doc evidence, keep the chunk as the representative result while
    /// preserving doc-path evidence in metadata.
    retrieval::NamespaceQueryResult ExecuteHybridRetrieval(
        const QueryContext& ctx, const std::string& namespace_id, float oversample);

    cortrix::resource::INamespacePool& pool_;
    cortrix::OnnxEmbedder& embedder_;
    // Retained for ctor/DI compatibility; the per-NS recall now uses the chunk-level
    // multi-path RRF (FuseFivePathRrf) over child_id keys rather than the block_id
    // RRFFusion::Merge, so this reference is currently unused.
    [[maybe_unused]] RRFFusion& fusion_;
    reranker::IReranker* reranker_;
    cortrix::retrieval::SparseIndexRegistry* sparse_registry_;
    int candidate_multiplier_;
    int max_candidates_;
    bool doc_fts5_fallback_enabled_;
    std::function<bool(const std::string&)> namespace_exists_;  ///< empty = not installed
};

}  // namespace cortrix::query
