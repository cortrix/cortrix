#include <gtest/gtest.h>

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "cortrix/ml/cpu_limit.h"

namespace cortrix::ml {
namespace {

namespace fs = std::filesystem;

class CpuLimitTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        root_ = fs::temp_directory_path() /
                ("cortrix-cpu-limit-" + std::to_string(::getpid()) + "-" + info->name());
        fs::remove_all(root_);
        paths_.cgroup_root = (root_ / "cgroup").string();
        paths_.proc_cgroup = (root_ / "proc_cgroup").string();
        paths_.cpu_sysfs = (root_ / "cpu").string();
    }
    void TearDown() override { fs::remove_all(root_); }

    void Write(const std::string& relative, const std::string& text) {
        const fs::path path = root_ / relative;
        fs::create_directories(path.parent_path());
        std::ofstream(path) << text;
    }

    fs::path root_;
    CpuLimitPaths paths_;
};

TEST_F(CpuLimitTest, ReadsCgroupV2QuotaAtTheContainerRoot) {
    Write("proc_cgroup", "0::/\n");
    Write("cgroup/cpu.max", "400000 100000\n");
    EXPECT_EQ(CgroupCpuQuota(paths_), 4);
}

TEST_F(CpuLimitTest, RoundsAFractionalQuotaUp) {
    Write("proc_cgroup", "0::/\n");
    Write("cgroup/cpu.max", "150000 100000\n");
    EXPECT_EQ(CgroupCpuQuota(paths_), 2);
    Write("cgroup/cpu.max", "250000 100000\n");
    EXPECT_EQ(CgroupCpuQuota(paths_), 3);
    Write("cgroup/cpu.max", "50000 100000\n");
    EXPECT_EQ(CgroupCpuQuota(paths_), 1);
}

TEST_F(CpuLimitTest, TightestAncestorWins) {
    Write("proc_cgroup", "0::/app.slice/cortrix.service\n");
    Write("cgroup/app.slice/cortrix.service/cpu.max", "800000 100000\n");
    Write("cgroup/app.slice/cpu.max", "300000 100000\n");
    EXPECT_EQ(CgroupCpuQuota(paths_), 3);
}

TEST_F(CpuLimitTest, ReadsCgroupV1Quota) {
    // The path is the host's; inside the container only the root is mounted.
    Write("proc_cgroup", "5:cpuset:/docker/abc\n4:cpu,cpuacct:/docker/abc\n");
    Write("cgroup/cpu/cpu.cfs_quota_us", "600000\n");
    Write("cgroup/cpu/cpu.cfs_period_us", "100000\n");
    EXPECT_EQ(CgroupCpuQuota(paths_), 6);
}

TEST_F(CpuLimitTest, NoQuotaIsZero) {
    EXPECT_EQ(CgroupCpuQuota(paths_), 0);  // nothing to read
    Write("proc_cgroup", "0::/\n4:cpu,cpuacct:/\n");
    Write("cgroup/cpu.max", "max 100000\n");
    Write("cgroup/cpu/cpu.cfs_quota_us", "-1\n");
    Write("cgroup/cpu/cpu.cfs_period_us", "100000\n");
    EXPECT_EQ(CgroupCpuQuota(paths_), 0);
}

TEST_F(CpuLimitTest, CountsHyperthreadSiblingsOnce) {
    EXPECT_EQ(PhysicalCores(paths_), 0);
    Write("cpu/cpu0/topology/thread_siblings_list", "0,2\n");
    Write("cpu/cpu1/topology/thread_siblings_list", "1,3\n");
    Write("cpu/cpu2/topology/thread_siblings_list", "0,2\n");
    Write("cpu/cpu3/topology/thread_siblings_list", "1,3\n");
    Write("cpu/cpufreq/topology/thread_siblings_list", "9\n");  // not a CPU
    Write("cpu/cpu4/online", "0\n");                            // offline, no topology
    EXPECT_EQ(PhysicalCores(paths_), 2);
}

TEST(CpuLimitRuleTest, LeavesTheDefaultAloneWithoutATighterLimit) {
    // 16 physical cores, 32 hardware threads.
    EXPECT_EQ(IntraThreadsUnderCpuLimit(16, 32, 0), 0);   // no limit
    EXPECT_EQ(IntraThreadsUnderCpuLimit(16, 32, 24), 0);  // looser than the core count
    EXPECT_EQ(IntraThreadsUnderCpuLimit(16, 16, 16), 0);  // equal to the core count
    EXPECT_EQ(IntraThreadsUnderCpuLimit(0, 4, 4), 0);     // core count unknown
    EXPECT_EQ(IntraThreadsUnderCpuLimit(16, 0, 0), 0);    // limits unknown
}

TEST(CpuLimitRuleTest, UsesTheTighterOfCpusetAndQuota) {
    EXPECT_EQ(IntraThreadsUnderCpuLimit(16, 32, 4), 4);
    EXPECT_EQ(IntraThreadsUnderCpuLimit(16, 8, 0), 8);
    EXPECT_EQ(IntraThreadsUnderCpuLimit(16, 8, 4), 4);
    EXPECT_EQ(IntraThreadsUnderCpuLimit(16, 2, 4), 2);
}

}  // namespace
}  // namespace cortrix::ml
