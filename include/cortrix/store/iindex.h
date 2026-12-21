#pragma once
#include <cstddef>
#include <algorithm>
#include <cstdint>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cortrix/common/status.h"

// TraceContext is defined by the observability scaffolding (D2-pre-6,
// OBSERVABILITY_SPEC §5.3, cortrix/observability/trace_context.h). It is only
// referenced by pointer here, so a forward declaration keeps IIndex decoupled
// from the observability build.
namespace cortrix::observability {
struct TraceContext;
}

namespace cortrix::store {

/// Snapshot of index runtime state (IIndex::GetStats). Backends fill what they
/// track; unsupported counters stay at their defaults.
struct IndexStats {
    uint64_t vector_count = 0;          ///< live vectors (excludes MarkDelete'd)
    uint64_t deleted_count = 0;         ///< logically deleted, not yet reclaimed
    std::size_t memory_footprint_bytes = 0;
    int dim = 0;
};

/// Vector index contract (evolved from the MVP CortrixVectorIndex to F01's rich
/// API). Implemented by F01 P-HNSW (and Phase 2 BruteForce / QuantizedHnsw);
/// consumed via IIndexFactory by F12 catalog and F05 NamespacePool.
///
/// Error model: write/lifecycle ops return Status; Search returns its hits
/// directly; MarkDelete is idempotent (missing block_id returns Ok, per F25 Q6
/// + V5 #9). Every mutating/search op accepts an optional TraceContext for the
/// observability span chain (OBS_SPEC §5.3).
class IIndex {
public:
    virtual ~IIndex() = default;

    // --- Writes ---
    virtual Status AddPoint(const float* vec, uint64_t block_id,
                            const observability::TraceContext* ctx = nullptr) = 0;
    virtual Status AddPoints(const std::vector<std::pair<const float*, uint64_t>>& points,
                             const observability::TraceContext* ctx = nullptr) = 0;
    /// Idempotent: a missing block_id returns Ok so rollback replays are safe.
    virtual Status MarkDelete(uint64_t block_id,
                              const observability::TraceContext* ctx = nullptr) = 0;

    // --- Search ---
    virtual std::vector<std::pair<uint64_t, float>> Search(
        const float* query, int top_k, int ef_search = -1,
        const observability::TraceContext* ctx = nullptr) = 0;

    /// Nearest neighbours of `query` among ONLY the vectors whose block_id is in
    /// `block_ids`: at most `top_k` pairs {block_id, distance}, closest first, with the
    /// same distance as Search (squared L2), so values are comparable across the two.
    /// Ids that are not in the index, or are marked deleted, are skipped. Empty
    /// `block_ids`, a null `query` or top_k <= 0 return an empty list. `block_ids` is
    /// expected to hold distinct ids.
    ///
    /// Use it when the wanted set is a small, known fraction of the index (for example
    /// the one document-summary block per document): an index that can read its own
    /// vectors answers it by an exact scan of just those vectors, so the answer is
    /// complete and the cost grows with |block_ids|, not with the index size.
    ///
    /// The default below is only a fallback for implementations with no access to
    /// their vectors (test doubles): it over-fetches from Search and keeps the hits in
    /// `block_ids`, so it can return fewer than top_k when the wanted ids are rare in
    /// the index. Implementations that can do better (PHnsw) override it.
    virtual std::vector<std::pair<uint64_t, float>> SearchAmong(
        const float* query, const std::vector<uint64_t>& block_ids, int top_k,
        const observability::TraceContext* ctx = nullptr) {
        std::vector<std::pair<uint64_t, float>> out;
        if (query == nullptr || top_k <= 0 || block_ids.empty()) return out;
        const std::unordered_set<uint64_t> wanted(block_ids.begin(), block_ids.end());
        const long long over = static_cast<long long>(top_k) * 4;
        const int fetch = static_cast<int>(std::min<long long>(over, 1 << 30));
        for (const auto& hit : Search(query, fetch, /*ef_search=*/-1, ctx)) {
            if (wanted.count(hit.first) > 0) out.push_back(hit);
            if (static_cast<int>(out.size()) >= top_k) break;
        }
        return out;
    }

    /// Membership check used by F25 Recover three-way consistency.
    virtual bool Exists(uint64_t block_id) = 0;

    // --- Persistence / lifecycle ---
    virtual Status Snapshot() = 0;
    virtual Status Recover() = 0;
    virtual Status Shutdown() = 0;
    virtual IndexStats GetStats() = 0;

    /// Resident memory estimate (bytes) for F05 admission control.
    virtual std::size_t GetMemoryFootprintBytes() const = 0;
};

}  // namespace cortrix::store
