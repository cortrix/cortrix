#include "cortrix/query/cross_ns_response.h"

#include <map>
#include <utility>

namespace cortrix::query {

namespace {

// One client-facing result item (§2.5 schema). child_id/parent_id are ULID strings
// (V5 decision #6A — never an int block_id, JS-precision-safe). content_hash is the
// "sha256:..." string. metadata is a flat string→string object.
nlohmann::json ResultItemToJson(const retrieval::ResultItem& it) {
    nlohmann::json j;
    j["child_id"] = it.child_id;
    j["parent_id"] = it.parent_id;
    j["content"] = it.content;
    j["parent_content"] = it.parent_content;
    j["score"] = it.score;
    j["rerank_score"] = it.rerank_score;
    j["namespace"] = it.namespace_id;
    j["content_hash"] = it.content_hash;
    j["metadata"] = it.metadata;  // std::map<string,string> → JSON object
    // SPEC §1 v1.3. Always present: a caller that cannot tell a passage from a
    // document label is the problem this field exists to fix, so it must not be
    // conditional on anything the caller has to remember to ask for.
    j["evidence_kind"] = it.evidence_kind;
    if (it.score_signals.HasAny()) {
        nlohmann::json signals = nlohmann::json::object();
        if (it.score_signals.enriched_score.has_value()) {
            signals["enriched_score"] = *it.score_signals.enriched_score;
        }
        if (it.score_signals.semantic_score.has_value()) {
            signals["semantic_score"] = *it.score_signals.semantic_score;
        }
        j["score_signals"] = std::move(signals);
    }
    return j;
}

}  // namespace

NamespaceFailure ToNamespaceFailure(const retrieval::NamespaceQueryResult& result) {
    NamespaceFailure f;
    f.namespace_id = result.namespace_id;
    f.error_code = result.error_code;
    f.retryable = result.retryable;
    f.category = result.error_category;
    if (result.retryable && result.retry_after_ms > 0) f.retry_after_ms = result.retry_after_ms;
    f.message = result.error_code;
    f.structured_data = result.structured_data;  // GEN-Agent #5 (e.g. index_state)
    return f;
}

nlohmann::json NamespaceFailureToJson(const NamespaceFailure& f) {
    nlohmann::json j;
    j["namespace"] = f.namespace_id;
    j["error_code"] = f.error_code;
    j["retryable"] = f.retryable;
    j["category"] = f.category;
    j["retry_after_ms"] = f.retry_after_ms.has_value()
                              ? nlohmann::json(*f.retry_after_ms)
                              : nlohmann::json(nullptr);
    j["message"] = f.message;
    // The requested name is also the catalog identifier. Add both keys and
    // include any error-specific details from the producer.
    nlohmann::json sd = nlohmann::json::object();
    sd["ns_id"] = f.namespace_id;
    sd["namespace"] = f.namespace_id;
    if (f.structured_data.is_object()) {
        for (auto it = f.structured_data.begin(); it != f.structured_data.end(); ++it) {
            sd[it.key()] = it.value();
        }
    }
    j["structured_data"] = std::move(sd);
    return j;
}

namespace {

// One meta.deduplicated_chunks[] entry (§2.5 / §3.3 B-simplified).
nlohmann::json DedupToJson(const DeduplicatedChunkInfo& d) {
    nlohmann::json j;
    j["content_hash"] = d.content_hash;
    j["primary_namespace"] = d.primary_namespace;
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& src : d.namespaces) {
        arr.push_back({{"namespace", src.namespace_id},
                       {"score", src.score},
                       {"rerank_score", src.rerank_score}});
    }
    j["namespaces"] = std::move(arr);
    return j;
}

}  // namespace

namespace {

// The three keys that describe where an expanded span sits in its document. They are
// only meaningful next to the text itself, so they are dropped wherever the text is:
// leaving them behind advertises an expansion that is not in the payload.
void DropExpansionMetadata(retrieval::ResultItem& item) {
    item.metadata.erase("parent_token_count");
    item.metadata.erase("parent_byte_start");
    item.metadata.erase("parent_byte_end");
}

}  // namespace

void EnforceParentExpansionBudget(CrossNsResponse& resp, int expand_top_k, int max_bytes) {
    const std::size_t depth = expand_top_k > 0 ? static_cast<std::size_t>(expand_top_k) : 0u;
    std::size_t kept = 0;
    long long used_bytes = 0;
    bool budget_spent = false;

    for (retrieval::ResultItem& item : resp.results) {
        if (item.parent_content.empty()) {
            DropExpansionMetadata(item);  // nothing to describe
            continue;
        }
        // Depth counts EXPANDED results, not result positions. A result with no
        // parent to look up cannot be expanded, so letting it consume a slot would
        // silently shrink the window the caller asked for — and would disagree with
        // the selection in parent_expansion.h, which skips those results too.
        const long long cost = static_cast<long long>(item.parent_content.size());
        const bool over_depth = kept >= depth;
        const bool over_bytes =
            max_bytes > 0 && used_bytes + cost > static_cast<long long>(max_bytes);
        if (budget_spent || over_depth || over_bytes) {
            // Prefix semantics: once the byte budget is reached, nothing below keeps
            // its text either. Admitting a smaller, lower-ranked parent instead would
            // leave a higher-ranked result without what a lower one has.
            if (over_bytes) budget_spent = true;
            item.parent_content.clear();
            DropExpansionMetadata(item);
            continue;
        }
        used_bytes += cost;
        ++kept;
    }
}

void FinalizeDocumentCoverage(CrossNsResponse& resp) {
    resp.meta.document_coverage.clear();
    std::map<DocKey, std::size_t> index_by_doc;
    for (const auto& item : resp.results) {
        auto doc_it = item.metadata.find("doc_id");
        if (doc_it == item.metadata.end() || doc_it->second.empty()) continue;
        // Grouping key and denominator key are the SAME DocKey. Using doc_id for one
        // and (namespace, doc_id) for the other is how a result ends up counted
        // against another namespace's document.
        const DocKey key{item.namespace_id, doc_it->second};

        auto found = index_by_doc.find(key);
        if (found == index_by_doc.end()) {
            DocumentCoverageInfo info;
            info.namespace_id = item.namespace_id;
            auto path_it = item.metadata.find("source_path");
            if (path_it != item.metadata.end()) info.source_path = path_it->second;
            auto total_it = resp.meta.doc_child_block_totals.find(key);
            if (total_it != resp.meta.doc_child_block_totals.end()) {
                info.total_child_blocks = total_it->second;
                info.total_known = true;  // including a genuine zero
            }
            index_by_doc.emplace(key, resp.meta.document_coverage.size());
            found = index_by_doc.find(key);
            resp.meta.document_coverage.push_back(std::move(info));
        }
        // Only chunk evidence counts: a doc-route hit is not a piece of the document's
        // text, so a document selected that way correctly reads "0 of N".
        if (item.evidence_kind == "chunk") {
            resp.meta.document_coverage[found->second].returned_child_blocks += 1;
        }
    }
}

// explain.document_coverage[] — a B-class diagnostic, so the route attaches it under
// `explain` rather than meta.
nlohmann::json DocumentCoverageArrayToJson(const std::vector<DocumentCoverageInfo>& coverage) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& d : coverage) {
        nlohmann::json j;
        j["namespace"] = d.namespace_id;
        j["source_path"] = d.source_path;
        j["returned_child_blocks"] = d.returned_child_blocks;
        // A successful count of 0 is a real answer (an empty document), so it must
        // serialize as 0. null means one thing only: the count was unavailable.
        j["total_child_blocks"] =
            d.total_known ? nlohmann::json(d.total_child_blocks) : nlohmann::json(nullptr);
        arr.push_back(std::move(j));
    }
    return arr;
}

nlohmann::json CrossNsMeta::ToJson() const {
    nlohmann::json j;
    j["namespaces_queried"] = namespaces_queried;
    j["namespaces_succeeded"] = namespaces_succeeded;

    nlohmann::json failed = nlohmann::json::array();
    for (const auto& f : namespaces_failed) failed.push_back(NamespaceFailureToJson(f));
    j["namespaces_failed"] = std::move(failed);

    j["coverage_ratio"] = coverage_ratio;
    j["latency_ms"] = latency_ms;

    nlohmann::json dedup = nlohmann::json::array();
    for (const auto& d : deduplicated_chunks) dedup.push_back(DedupToJson(d));
    j["deduplicated_chunks"] = std::move(dedup);

    j["deduplicated_chunks_count"] = deduplicated_chunks_count;
    j["warnings"] = warnings;
    // document_coverage is deliberately NOT here. It is a B-class diagnostic
    // (AGENT_FRIENDLY principle 2), and meta is the fixed set of 8 A/C-class fields
    // (F04 §2.5); the route emits it under `explain` instead. Keeping it out leaves
    // the 8-field meta contract — and the guard test that pins it — untouched.
    return j;
}

nlohmann::json CrossNsResponse::ToJson() const {
    nlohmann::json j;
    nlohmann::json results_arr = nlohmann::json::array();
    for (const auto& it : results) results_arr.push_back(ResultItemToJson(it));
    j["results"] = std::move(results_arr);
    j["meta"] = meta.ToJson();
    if (error.has_value()) {
        j["error"] = agent_friendly::ToJson(*error);
    }
    return j;
}

}  // namespace cortrix::query
