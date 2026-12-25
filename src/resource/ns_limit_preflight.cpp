#include "cortrix/resource/ns_limit_preflight.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <utility>

#include "cortrix/catalog/catalog_types.h"
#include "cortrix/catalog/i_ns_router.h"

#if !defined(_WIN32)
#include <sys/resource.h>
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/types.h>
#endif

namespace cortrix::resource {

namespace {

std::string Gib(uint64_t bytes) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f GiB", static_cast<double>(bytes) / static_cast<double>(kGiB));
    return buf;
}

}  // namespace

// ── file descriptors ─────────────────────────────────────────────────────────

uint64_t RequiredFileDescriptors(size_t limit) {
    return kFdsPerNamespace * static_cast<uint64_t>(limit) + kFdBaseline;
}

size_t MaxNamespacesForFileDescriptors(uint64_t fd_limit) {
    if (fd_limit <= kFdBaseline) return 0;
    return static_cast<size_t>((fd_limit - kFdBaseline) / kFdsPerNamespace);
}

std::vector<uint64_t> FdRaiseCandidates(const FdLimits& limits, uint64_t needed) {
    std::vector<uint64_t> out;
    if (limits.soft == kFdUnlimited) return out;
    // The hard limit first, whether or not the soft limit already covers the
    // need: requests in flight take descriptors beyond the per-namespace figure.
    if (limits.hard != kFdUnlimited && limits.hard > limits.soft) out.push_back(limits.hard);
    // There is no number to raise to when the hard limit is unlimited, and a
    // raise to the hard limit can fail (above what the platform allows per
    // process). The needed number is the fallback.
    if (limits.soft < needed && (limits.hard == kFdUnlimited || limits.hard > needed)) {
        out.push_back(needed);
    }
    return out;
}

FdCheck CheckFileDescriptors(uint64_t current, size_t limit) {
    FdCheck check;
    check.current = current;
    check.required = RequiredFileDescriptors(limit);
    check.max_namespaces = MaxNamespacesForFileDescriptors(current);
    if (current >= check.required) return check;
    check.ok = false;
    std::ostringstream msg;
    msg << "The open-file limit is too low for namespace.max_namespaces_per_instance=" << limit
        << ". Current limit: " << current << " file descriptors. Needed: " << check.required
        << " (" << kFdsPerNamespace << " per namespace x " << limit << " + " << kFdBaseline
        << "). With the current limit at most " << check.max_namespaces
        << " namespaces can be configured. Raise the open-file limit (for example ulimit -n "
        << check.required << ", or the nofile ulimit of the container), or lower "
        << "namespace.max_namespaces_per_instance.";
    check.error = msg.str();
    return check;
}

std::optional<FdLimits> ReadFileDescriptorLimits() {
#if defined(_WIN32)
    return std::nullopt;
#else
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) return std::nullopt;
    FdLimits out;
    out.soft = rl.rlim_cur == RLIM_INFINITY ? kFdUnlimited : static_cast<uint64_t>(rl.rlim_cur);
    out.hard = rl.rlim_max == RLIM_INFINITY ? kFdUnlimited : static_cast<uint64_t>(rl.rlim_max);
    return out;
#endif
}

std::optional<FdLimits> RaiseFileDescriptorLimit(uint64_t needed) {
#if defined(_WIN32)
    (void)needed;
    return std::nullopt;
#else
    auto before = ReadFileDescriptorLimits();
    if (!before) return std::nullopt;
    for (uint64_t target : FdRaiseCandidates(*before, needed)) {
        struct rlimit rl;
        rl.rlim_cur = static_cast<rlim_t>(target);
        rl.rlim_max = before->hard == kFdUnlimited ? RLIM_INFINITY
                                                    : static_cast<rlim_t>(before->hard);
        if (setrlimit(RLIMIT_NOFILE, &rl) == 0) break;
    }
    return ReadFileDescriptorLimits();
#endif
}

// ── memory ───────────────────────────────────────────────────────────────────

uint64_t EstimateMemoryBytes(size_t limit) {
    return kMemoryBaseBytes + kMemoryPerNamespaceBytes * static_cast<uint64_t>(limit);
}

size_t RecommendedNamespaceLimit(uint64_t available_bytes) {
    size_t best = 0;
    for (const auto& row : kMemoryRecommendations) {
        if (available_bytes >= row.memory_bytes / 10 * 9) best = row.recommended_limit;
    }
    if (best != 0) return best;
    if (available_bytes <= kMemoryBaseBytes) return 1;
    const uint64_t fit = (available_bytes - kMemoryBaseBytes) / kMemoryPerNamespaceBytes;
    return static_cast<size_t>(std::max<uint64_t>(fit, 1));
}

MemoryCheck CheckMemoryEstimate(size_t limit, uint64_t available_bytes) {
    MemoryCheck check;
    check.estimated = EstimateMemoryBytes(limit);
    check.available = available_bytes;
    if (available_bytes == 0 || check.estimated <= available_bytes) return check;
    check.warn = true;
    check.recommended = RecommendedNamespaceLimit(available_bytes);
    std::ostringstream msg;
    msg << "namespace.max_namespaces_per_instance=" << limit << " is estimated to need "
        << Gib(check.estimated) << " of memory (1.9 GiB + 45 MiB per namespace) but this "
        << "instance has " << Gib(available_bytes) << ". Suggested limit for this much memory: "
        << check.recommended << ". The estimate is not a measurement and startup continues; "
        << "the process may be killed for lack of memory when the namespaces fill up.";
    check.message = msg.str();
    return check;
}

std::optional<uint64_t> ParseCgroupMemoryLimit(const std::string& content) {
    size_t begin = content.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return std::nullopt;
    if (content[begin] < '0' || content[begin] > '9') return std::nullopt;  // "max"
    errno = 0;
    char* end = nullptr;
    const unsigned long long value = std::strtoull(content.c_str() + begin, &end, 10);
    if (errno != 0 || end == content.c_str() + begin) return std::nullopt;
    // cgroup v1 reports "no limit" as a number close to 2^63.
    if (value >= (1ull << 60)) return std::nullopt;
    return static_cast<uint64_t>(value);
}

std::optional<uint64_t> ReadCgroupMemoryLimit(const std::string& root) {
    std::string base = root;
    if (!base.empty() && base.back() != '/') base += '/';
    const std::string paths[] = {base + "sys/fs/cgroup/memory.max",
                                 base + "sys/fs/cgroup/memory/memory.limit_in_bytes"};
    for (const auto& path : paths) {
        std::ifstream in(path);
        if (!in.good()) continue;
        std::stringstream buf;
        buf << in.rdbuf();
        // A readable file settles the question: "max" means unlimited, and the
        // other cgroup version's file is not consulted.
        return ParseCgroupMemoryLimit(buf.str());
    }
    return std::nullopt;
}

uint64_t PhysicalMemoryBytes() {
#if defined(__APPLE__)
    uint64_t mem = 0;
    size_t len = sizeof(mem);
    if (sysctlbyname("hw.memsize", &mem, &len, nullptr, 0) == 0) return mem;
    return 0;
#elif !defined(_WIN32) && defined(_SC_PHYS_PAGES) && defined(_SC_PAGE_SIZE)
    const long pages = sysconf(_SC_PHYS_PAGES);
    const long page_size = sysconf(_SC_PAGE_SIZE);
    if (pages <= 0 || page_size <= 0) return 0;
    return static_cast<uint64_t>(pages) * static_cast<uint64_t>(page_size);
#else
    return 0;
#endif
}

uint64_t AvailableMemoryBytes() {
    const uint64_t physical = PhysicalMemoryBytes();
    const auto cgroup = ReadCgroupMemoryLimit();
    if (cgroup && (physical == 0 || *cgroup < physical)) return *cgroup;
    return physical;
}

// ── startup ──────────────────────────────────────────────────────────────────

NamespaceLimitPreflight RunNamespaceLimitPreflight(size_t limit) {
    NamespaceLimitPreflight out;

    const uint64_t needed = RequiredFileDescriptors(limit);
    auto before = ReadFileDescriptorLimits();
    if (before) {
        auto after = RaiseFileDescriptorLimit(needed);
        const FdLimits now = after ? *after : *before;
        if (now.soft != before->soft) {
            out.info.push_back("Open-file soft limit raised from " + std::to_string(before->soft) +
                               " to " + std::to_string(now.soft));
        }
        // An unlimited soft limit is far above any need.
        const uint64_t current = now.soft;
        FdCheck check = CheckFileDescriptors(current, limit);
        if (!check.ok) {
            out.ok = false;
            out.error = check.error;
            return out;
        }
    }

    const MemoryCheck mem = CheckMemoryEstimate(limit, AvailableMemoryBytes());
    if (mem.warn) out.warnings.push_back(mem.message);
    return out;
}

std::string CatalogOverLimitMessage(size_t in_catalog, size_t limit) {
    std::ostringstream msg;
    msg << "The catalog holds " << in_catalog
        << " namespaces (not deleted) but namespace.max_namespaces_per_instance is " << limit
        << ". Raise the limit to at least " << in_catalog << " (configuration key "
        << "namespace.max_namespaces_per_instance or environment variable "
        << kNamespaceLimitEnvVar << "), restart, delete the namespaces you no longer need, "
        << "then lower the limit again. Namespaces left behind by creates that an earlier "
        << "version rejected also count; they load as empty namespaces and can be deleted.";
    return msg.str();
}

std::string IgnoredNamespaceKeyWarning(const std::string& key) {
    return "Configuration key " + key +
           " has no effect and is ignored; remove it. It never limited the number of "
           "namespaces. The instance-wide limit is a separate key, "
           "namespace.max_namespaces_per_instance.";
}

Status CheckCatalogWithinLimit(cortrix::catalog::INSRouter& router, size_t limit) {
    auto listed = router.ListNamespaces({});
    if (!listed.ok()) return listed.status();
    const size_t count = listed.value().results.size();
    if (count > limit) return Status::InvalidArgument(CatalogOverLimitMessage(count, limit));
    return Status::Ok();
}

}  // namespace cortrix::resource
