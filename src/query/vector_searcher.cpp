#include <cstdint>
#include "cortrix/query/vector_searcher.h"
#include "cortrix/spc/onnx_embedder.h"
#include <chrono>
#include <algorithm>

namespace cortrix {

VectorSearcher::VectorSearcher(store::IIndex& vec_index, OnnxEmbedder& embedder)
    : vec_index_(vec_index), embedder_(embedder) {}

RouteResult VectorSearcher::Search(const std::string& query_text, int top_k, int64_t timeout_us) {
    RouteResult result;
    result.route_name = "vector";

    auto start = std::chrono::steady_clock::now();

    // Step 1: Embed query text
    EmbeddingResult embed_result;
    Status embed_status = embedder_.Embed(query_text, &embed_result);
    if (!embed_status.ok()) {
        result.status = RouteStatus::kError;
        result.error_message = "embedding failed: " + embed_status.message();
        auto elapsed = std::chrono::steady_clock::now() - start;
        result.latency_us = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
        return result;
    }

    // Step 2: Check timeout after embedding
    auto elapsed_after_embed = std::chrono::steady_clock::now() - start;
    int64_t elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(elapsed_after_embed).count();
    if (elapsed_us > timeout_us) {
        result.status = RouteStatus::kTimeout;
        result.error_message = "timeout after embedding";
        result.latency_us = elapsed_us;
        return result;
    }

    // Step 3: Search vector index (oversample by 3x for post-filter). F01 IIndex
    // returns its hits directly (no rc; empty = no match), per iindex.h.
    int search_k = top_k * 3;
    auto hits = vec_index_.Search(embed_result.vector.data(), search_k);

    // Step 4: Convert (block_id, distance) hits -> RouteResultItem
    result.items.reserve(hits.size());
    for (const auto& [block_id, distance] : hits) {
        RouteResultItem item;
        item.block_id = block_id;
        item.doc_id.clear();  // IIndex hits don't carry doc_id; PostFilter resolves it
        item.chunk_index = 0;
        item.raw_score = 1.0f / (1.0f + distance);  // L2 distance -> similarity
        result.items.push_back(item);
    }

    result.status = RouteStatus::kSuccess;
    auto elapsed = std::chrono::steady_clock::now() - start;
    result.latency_us = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
    return result;
}

RouteResult VectorSearcher::SearchWidening(
    const std::string& query_text, int top_k, int64_t timeout_us,
    const std::function<bool(uint64_t block_id)>& accept, int want, int max_search_k) {
    RouteResult result;
    result.route_name = "vector";
    const auto start = std::chrono::steady_clock::now();
    auto elapsed_us = [&] {
        return std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::steady_clock::now() - start).count();
    };
    EmbeddingResult embedding;
    const Status status = embedder_.Embed(query_text, &embedding);
    if (!status.ok()) {
        result.status = RouteStatus::kError;
        result.error_message = "embedding failed: " + status.message();
        result.latency_us = elapsed_us();
        return result;
    }
    if (elapsed_us() > timeout_us) {
        result.status = RouteStatus::kTimeout;
        result.error_message = "timeout after embedding";
        result.latency_us = elapsed_us();
        return result;
    }

    int search_k = top_k * 3;
    std::vector<std::pair<uint64_t, float>> hits;
    for (;;) {
        hits = vec_index_.Search(embedding.vector.data(), search_k);
        int accepted = 0;
        for (const auto& hit : hits) {
            if (accept(hit.first)) ++accepted;
        }
        if (accepted >= want || hits.size() < static_cast<size_t>(search_k) ||
            search_k >= max_search_k || elapsed_us() > timeout_us) break;
        search_k += std::min(search_k, max_search_k - search_k);
    }
    result.items.reserve(hits.size());
    for (const auto& [block_id, distance] : hits) {
        RouteResultItem item;
        item.block_id = block_id;
        item.doc_id.clear();
        item.chunk_index = 0;
        item.raw_score = 1.0f / (1.0f + distance);
        result.items.push_back(item);
    }
    result.status = RouteStatus::kSuccess;
    result.latency_us = elapsed_us();
    return result;
}

}  // namespace cortrix
