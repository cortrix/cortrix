#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "cortrix/common/result.h"
#include "cortrix/doc_summary/doc_summary_types.h"  // DocDiscoveryHit

// httplib + RequestContext are only needed by the thin HTTP wrapper; forward-declare
// to keep the pure ExecuteDocDiscovery / RecallDocSummaryHnsw core free of the server
// build (the route registration itself lives in bootstrap, not here).
namespace httplib { struct Request; struct Response; }

// Opaque SQLite handle (forward-declared C type) — see CortrixStore::db_handle().
struct sqlite3;

namespace cortrix {
class OnnxEmbedder;
class CortrixStore;
struct RequestContext;
class ApiKeyAuth;
namespace store { class IIndex; }
namespace resource { class INamespacePool; }
}  // namespace cortrix

namespace cortrix::doc_summary {

// Resolved F41 config (defined in doc_summary_generator.h; SoT keys/defaults in
// doc_summary_config.h). The endpoint takes it by const-ref only, so a forward
// declaration keeps this header light — callers that pass an instance include the
// generator header; discover_handler.cpp includes it for the member access.
struct DocSummaryConfig;

/// block_ids of the document-summary blocks (block_type == kBlockDocSummary) in the
/// per-NS store behind `db`, one per document, in no particular order. A summary of a
/// hidden document (store::HiddenDocPredicate: soft-deleted, or a version of a file
/// that another version should answer for) is left out by the query itself. A null
/// `db` returns an empty list; a prepare or step failure returns an error.
Result<std::vector<uint64_t>> LoadDocSummaryBlockIds(sqlite3* db);

/// doc-summary recall, the main path of document discovery. Embeds `query`, then ranks
/// the document-summary blocks EXACTLY among themselves: their ids come from `store`
/// (LoadDocSummaryBlockIds, hidden documents excluded) and `index.SearchAmong` returns
/// the `top_k` nearest of them, so a library of any size and any share of summaries
/// yields min(top_k, documents) hits. (The summaries share the P-HNSW with the chunk
/// path — F41AsyncWorker AddPoints'd them — but are not searched through its graph.)
/// Each hit is resolved from `store` and kept only if it is a block_type==kBlockDocSummary(17)
/// row whose metadata_json.status == "generated" (a failed/pending doc has no such block, so it
/// is naturally absent → the §7.1 FTS5 fallback covers it). The 4 structured fields
/// (summary_text=content_text + keywords/topics/one_liner from metadata_json) fill the
/// DocDiscoveryHit; via_path = "llm_summary". `score` is the HNSW L2→similarity score
/// (1/(1+distance)), used only for ordering (RRF rank). Results are sorted DESC and
/// truncated to `top_k`. A NS with no doc_summary blocks returns an empty list (not an
/// error). With `exact` false, or a store with no SQL handle (test fakes), it instead
/// over-fetches the nearest `top_k * 4` blocks from `index.Search` and keeps the
/// summaries among them. This is the shared core consumed BOTH by ExecuteDocDiscovery
/// (the endpoint) and by LiveSingleUnitExecutor's granularity=doc/auto/both paths (one
/// recall implementation).
std::vector<DocDiscoveryHit> RecallDocSummaryHnsw(store::IIndex& index,
                                                  cortrix::CortrixStore& store,
                                                  cortrix::OnnxEmbedder& embedder,
                                                  const std::string& query, int top_k,
                                                  bool exact = true);

/// Shared doc-discovery core used by BOTH the HTTP discover endpoint and query
/// granularity=doc/both. It runs:
///   1) doc_summary embedding HNSW recall ("llm_summary");
///   2) optional doc-level FTS5 fallback over F08 fields ("fts5_fallback");
///   3) FuseDocDiscovery RRF over doc_id.
/// The core is intentionally below the NamespaceFacade boundary so callers that
/// already acquired a per-NS facade can reuse the exact same candidate-generation
/// logic without reacquiring the namespace.
struct DocDiscoveryCoreOptions {
    int top_k = 10;
    bool fts5_fallback_enabled = true;
    /// Rank the document summaries exactly among themselves (RecallDocSummaryHnsw
    /// `exact`). The discover endpoint and granularity=doc set it; granularity=auto/both
    /// clear it, so the summary candidates that a default query fuses with its chunk
    /// results stay what they were (the previous over-fetch from the shared index).
    bool exact_summary_rank = true;
};

struct DocDiscoveryCoreResult {
    std::vector<DocDiscoveryHit> hits;
    bool hnsw_ran = false;
    bool hnsw_failed = false;
    bool fts5_ran = false;
    bool fts5_failed = false;
    int summary_hit_count = 0;
    int fts5_hit_count = 0;
    std::vector<std::string> warnings;
};

DocDiscoveryCoreResult RunDocDiscoveryCore(store::IIndex& index,
                                           cortrix::CortrixStore& store,
                                           cortrix::OnnxEmbedder& embedder,
                                           const std::string& query,
                                           const DocDiscoveryCoreOptions& options);

/// Pure doc-discovery executor (F41 §6.1 / §8.2 — test-friendly, no httplib). Acquires
/// the NS facade from `pool`, runs the two hybrid recall paths and RRF-fuses them:
///   Step 1 (main):     RecallDocSummaryHnsw (doc_summary embedding HNSW) → "llm_summary"
///   Step 2 (fallback): a per-NS doc-level FTS5 index over the F08 fields → "fts5_fallback"
///                      (config.fts5_fallback_enabled gate; a query-time FTS5 failure is a
///                      graceful degrade — increments cortrix_fts5_fallback_failed_total and
///                      returns the main-path results only, never throws, F41-8/§8.2).
///   Step 3:            FuseDocDiscovery (RRF, dedup by doc_id) → top_k.
/// Returns the §6.1 response body { results:[...], meta:{succeeded,failed,coverage_ratio,
/// warnings} }. `explain` adds the C-class meta.fallback_triggered signal. A NS that
/// cannot be acquired yields coverage_ratio 0 + the NS in meta.failed (partial-success
/// shape, never an exception).
nlohmann::json ExecuteDocDiscovery(cortrix::resource::INamespacePool& pool,
                                   cortrix::OnnxEmbedder& embedder,
                                   const std::string& ns, const std::string& query,
                                   int top_k, bool explain,
                                   const DocSummaryConfig& config);

/// Thin httplib wrapper around ExecuteDocDiscovery for GET /api/v1/documents/discover
/// (F41 §6.1). Reads ?query (required) / ?top_k (default 10, clamped 1..100) / ?ns or
/// ?namespace (required) / ?explain (truthy "true"/"1"); writes the JSON body (200) or
/// the Agent-friendly InvalidArgument/NotFound error envelope. Does NOT register itself
/// on a server — bootstrap mounts it (BEFORE the GET /documents/{id} catch-all so the
/// literal "discover" segment is not swallowed). The caller passes the resolved
/// DocSummaryConfig (bootstrap resolves it once from IGlobalConfig).
void HandleDocumentsDiscover(const httplib::Request& req, httplib::Response& res,
                             const cortrix::RequestContext& rctx,
                             cortrix::resource::INamespacePool& pool,
                             cortrix::OnnxEmbedder& embedder,
                             const DocSummaryConfig& config);

}  // namespace cortrix::doc_summary
