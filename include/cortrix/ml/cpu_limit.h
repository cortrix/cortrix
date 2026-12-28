#pragma once

#include <string>

namespace cortrix::ml {

/// Where the CPU limits are read from. Tests point these at a directory of their own.
struct CpuLimitPaths {
    std::string cgroup_root = "/sys/fs/cgroup";
    std::string proc_cgroup = "/proc/self/cgroup";
    std::string cpu_sysfs = "/sys/devices/system/cpu";
};

/// CPUs granted by the cgroup CPU quota (v2 `cpu.max`, v1 `cpu.cfs_quota_us`), rounded
/// up; the tightest limit between this process's cgroup and the root wins. 0 = no quota.
int CgroupCpuQuota(const CpuLimitPaths& paths = {});

/// CPUs this process may be scheduled on (a container's cpuset). 0 = unknown.
int SchedulableCpus();

/// Physical cores of the host, counting hyperthread siblings once. 0 = unknown.
int PhysicalCores(const CpuLimitPaths& paths = {});

/// The thread count to set given these three numbers (0 = unknown or no limit), or 0 to
/// leave ONNX Runtime's default alone. The default is one thread per physical core of the
/// host, so it only needs replacing when fewer CPUs than that are available.
int IntraThreadsUnderCpuLimit(int physical_cores, int schedulable_cpus, int cpu_quota);

/// Same, for the machine this process runs on. Always 0 outside Linux.
int IntraThreadsUnderCpuLimit();

}  // namespace cortrix::ml
