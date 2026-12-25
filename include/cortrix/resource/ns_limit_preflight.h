#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "cortrix/common/status.h"

namespace cortrix::catalog {
class INSRouter;
}

namespace cortrix::resource {

// F05 namespace-count limit: configuration range, resource model and the startup
// checks derived from it. Every admitted namespace stays resident, so the limit
// bounds the open files and the memory the process takes on. The checks run
// before any model is loaded so a bad setting is reported at once.

/// Allowed range and default of namespace.max_namespaces_per_instance.
constexpr int64_t kMinNamespaceLimit = 1;
constexpr int64_t kMaxNamespaceLimit = 1024;
constexpr int64_t kDefaultNamespaceLimit = 64;

/// Environment variable that overrides the configured limit.
constexpr const char* kNamespaceLimitEnvVar = "CORTRIX_NAMESPACE_MAX_NAMESPACES_PER_INSTANCE";

/// File descriptors needed = kFdsPerNamespace * limit + kFdBaseline. A namespace
/// that has ingested documents since startup holds 11 descriptors (6 before
/// that); queries and memory reads and writes do not add to it. kFdBaseline
/// covers what does not grow with the namespace count: the process's own files,
/// requests in flight and the workers that run cross-namespace queries.
constexpr uint64_t kFdsPerNamespace = 11;
constexpr uint64_t kFdBaseline = 256;

/// Memory estimate = kMemoryBaseBytes + kMemoryPerNamespaceBytes * limit.
constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr uint64_t kGiB = 1024ull * kMiB;
constexpr uint64_t kMemoryBaseBytes = 19 * kGiB / 10;  // 1.9 GiB
constexpr uint64_t kMemoryPerNamespaceBytes = 45 * kMiB;

/// Recommended limit per memory size (an estimate, not a measurement).
struct MemoryRecommendation {
    uint64_t memory_bytes;
    size_t recommended_limit;
};
constexpr MemoryRecommendation kMemoryRecommendations[] = {
    {4 * kGiB, 20},
    {8 * kGiB, 64},
    {16 * kGiB, 128},
    {32 * kGiB, 256},
};

// ── file descriptors ─────────────────────────────────────────────────────────

constexpr uint64_t kFdUnlimited = UINT64_MAX;

struct FdLimits {
    uint64_t soft = 0;
    uint64_t hard = 0;  ///< kFdUnlimited when the hard limit is unlimited
};

/// 11 * limit + 256.
uint64_t RequiredFileDescriptors(size_t limit);

/// Largest limit that fits in `fd_limit` descriptors; 0 if none does.
size_t MaxNamespacesForFileDescriptors(uint64_t fd_limit);

/// The soft limits to try, in order: the hard limit first, even when the soft
/// limit already covers `needed`; then, when the soft limit is below `needed`
/// and the hard limit is unlimited or the first attempt fails, the needed number
/// itself. Empty when there is nothing to raise.
std::vector<uint64_t> FdRaiseCandidates(const FdLimits& limits, uint64_t needed);

struct FdCheck {
    bool ok = true;
    uint64_t current = 0;
    uint64_t required = 0;
    size_t max_namespaces = 0;
    std::string error;  ///< set when !ok; names the three numbers
};

/// Pure comparison of the descriptors available against what `limit` needs.
FdCheck CheckFileDescriptors(uint64_t current, size_t limit);

/// Reads RLIMIT_NOFILE. nullopt where the concept does not apply (Windows).
std::optional<FdLimits> ReadFileDescriptorLimits();

/// Raises the soft RLIMIT_NOFILE as described at FdRaiseCandidates and returns
/// the limits afterwards. nullopt on Windows.
std::optional<FdLimits> RaiseFileDescriptorLimit(uint64_t needed);

// ── memory ───────────────────────────────────────────────────────────────────

/// 1.9 GiB + 45 MiB * limit.
uint64_t EstimateMemoryBytes(size_t limit);

/// Recommended limit for `available_bytes`. The table rows apply from 90% of
/// their size (a "8 GB" machine reports a little under 8 GiB); below the first
/// row the estimate formula is used; above the last row the last value.
size_t RecommendedNamespaceLimit(uint64_t available_bytes);

struct MemoryCheck {
    bool warn = false;
    uint64_t estimated = 0;
    uint64_t available = 0;
    size_t recommended = 0;
    std::string message;  ///< set when warn
};

/// Pure comparison; `available_bytes` 0 means unknown (no warning).
MemoryCheck CheckMemoryEstimate(size_t limit, uint64_t available_bytes);

/// Parses the content of a cgroup memory limit file: nullopt for "max", an
/// unparsable value or a number so large it means "no limit" (cgroup v1).
std::optional<uint64_t> ParseCgroupMemoryLimit(const std::string& content);

/// Container memory limit from the cgroup files under `root` (v2 memory.max,
/// then v1 memory.limit_in_bytes). nullopt when absent or unlimited.
std::optional<uint64_t> ReadCgroupMemoryLimit(const std::string& root = "/");

/// Physical memory; 0 when unknown.
uint64_t PhysicalMemoryBytes();

/// The smaller of the cgroup limit and physical memory; 0 when unknown.
uint64_t AvailableMemoryBytes();

// ── startup ──────────────────────────────────────────────────────────────────

struct NamespaceLimitPreflight {
    bool ok = true;
    std::string error;                 ///< set when !ok
    std::vector<std::string> info;     ///< what was done (e.g. the raised limit)
    std::vector<std::string> warnings;
};

/// Raises the descriptor limit, checks it against `limit` and estimates memory.
/// Refuses (ok == false) only when the descriptors are not enough.
NamespaceLimitPreflight RunNamespaceLimitPreflight(size_t limit);

/// Error for a catalog that holds more namespaces than the limit allows.
std::string CatalogOverLimitMessage(size_t in_catalog, size_t limit);

/// Warning for a legacy namespace key that is still set in the configuration.
std::string IgnoredNamespaceKeyWarning(const std::string& key);

/// Refuses startup (non-ok Status) when the catalog holds more non-deleted
/// namespaces than `limit`. Namespaces that fail to load later still count.
Status CheckCatalogWithinLimit(cortrix::catalog::INSRouter& router, size_t limit);

}  // namespace cortrix::resource
