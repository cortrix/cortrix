#include "cortrix/ml/cpu_limit.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <system_error>

#ifdef __linux__
#include <sched.h>
#endif

namespace fs = std::filesystem;

namespace cortrix::ml {

namespace {

// quota / period rounded up to whole CPUs; 0 when either is missing or unlimited.
int WholeCpus(long long quota, long long period) {
    if (quota <= 0 || period <= 0) return 0;
    return static_cast<int>((quota + period - 1) / period);
}

int Tighter(int a, int b) {
    if (a <= 0) return b;
    if (b <= 0) return a;
    return std::min(a, b);
}

long long ReadNumber(const std::string& path) {
    std::ifstream in(path);
    long long value = 0;
    return in >> value ? value : 0;
}

int QuotaV2(const std::string& dir) {
    std::ifstream in(dir + "/cpu.max");  // "<quota|max> <period>"
    std::string quota;
    long long period = 0;
    if (!(in >> quota >> period) || quota == "max") return 0;
    std::istringstream number(quota);
    long long value = 0;
    return number >> value ? WholeCpus(value, period) : 0;
}

int QuotaV1(const std::string& dir) {
    return WholeCpus(ReadNumber(dir + "/cpu.cfs_quota_us"),
                     ReadNumber(dir + "/cpu.cfs_period_us"));
}

// Tightest quota from `root + path` up to `root`. A container often sees the host's path
// here while only its own cgroup is mounted, at the root; missing levels are skipped.
template <typename ReadQuota>
int TightestQuota(const std::string& root, std::string path, ReadQuota read_quota) {
    int limit = 0;
    while (!path.empty() && path != "/") {
        limit = Tighter(limit, read_quota(root + path));
        path.resize(path.find_last_of('/') == std::string::npos ? 0 : path.find_last_of('/'));
    }
    return Tighter(limit, read_quota(root));
}

bool HasController(const std::string& list, const std::string& name) {
    std::istringstream in(list);
    std::string item;
    while (std::getline(in, item, ',')) {
        if (item == name) return true;
    }
    return false;
}

}  // namespace

int CgroupCpuQuota(const CpuLimitPaths& paths) {
    int limit = 0;
    std::ifstream in(paths.proc_cgroup);
    std::string line;  // "<id>:<controllers>:<path>", with no controllers on v2
    while (std::getline(in, line)) {
        const size_t first = line.find(':');
        const size_t second = first == std::string::npos ? first : line.find(':', first + 1);
        if (second == std::string::npos) continue;
        const std::string controllers = line.substr(first + 1, second - first - 1);
        const std::string path = line.substr(second + 1);
        if (controllers.empty()) {
            limit = Tighter(limit, TightestQuota(paths.cgroup_root, path, QuotaV2));
        } else if (HasController(controllers, "cpu")) {
            limit = Tighter(limit, TightestQuota(paths.cgroup_root + "/cpu", path, QuotaV1));
        }
    }
    return limit;
}

int SchedulableCpus() {
#ifdef __linux__
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) == 0) return CPU_COUNT(&set);
#endif
    return 0;
}

int PhysicalCores(const CpuLimitPaths& paths) {
    std::set<std::string> cores;  // siblings share one list, such as "1,17"
    std::error_code ec;
    for (fs::directory_iterator it(paths.cpu_sysfs, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.size() < 4 || name.compare(0, 3, "cpu") != 0 ||
            !std::all_of(name.begin() + 3, name.end(),
                         [](unsigned char c) { return std::isdigit(c) != 0; })) {
            continue;
        }
        std::ifstream in(it->path() / "topology" / "thread_siblings_list");
        std::string siblings;
        if (in >> siblings) cores.insert(siblings);
    }
    return static_cast<int>(cores.size());
}

int IntraThreadsUnderCpuLimit(int physical_cores, int schedulable_cpus, int cpu_quota) {
    const int available = Tighter(schedulable_cpus, cpu_quota);
    if (physical_cores <= 0 || available <= 0 || available >= physical_cores) return 0;
    return available;
}

int IntraThreadsUnderCpuLimit() {
#ifdef __linux__
    return IntraThreadsUnderCpuLimit(PhysicalCores(), SchedulableCpus(), CgroupCpuQuota());
#else
    return 0;
#endif
}

}  // namespace cortrix::ml
