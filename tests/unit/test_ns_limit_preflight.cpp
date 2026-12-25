#include <gtest/gtest.h>

#include <sqlite3.h>
#include <sys/resource.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>

#include "cortrix/catalog/catalog_db.h"
#include "cortrix/catalog/catalog_types.h"
#include "cortrix/catalog/default_ns_router.h"
#include "cortrix/common/status.h"
#include "cortrix/resource/ns_limit_preflight.h"

namespace cortrix::resource {
namespace {

constexpr uint64_t kGiBytes = 1024ull * 1024ull * 1024ull;

// ── descriptors: pure parts ──────────────────────────────────────────────────

TEST(NsLimitFdTest, RequiredIsElevenPerNamespacePlus256) {
    EXPECT_EQ(kFdsPerNamespace, 11u);
    EXPECT_EQ(kFdBaseline, 256u);
    EXPECT_EQ(RequiredFileDescriptors(64), 960u);  // fits a soft and hard limit of 1024
    EXPECT_EQ(RequiredFileDescriptors(1), 267u);
    EXPECT_EQ(RequiredFileDescriptors(1024), 11520u);
}

TEST(NsLimitFdTest, MaxNamespacesIsTheInverse) {
    EXPECT_EQ(MaxNamespacesForFileDescriptors(960), 64u);
    EXPECT_EQ(MaxNamespacesForFileDescriptors(1024), 69u);
    EXPECT_EQ(MaxNamespacesForFileDescriptors(256), 0u);
    EXPECT_EQ(MaxNamespacesForFileDescriptors(100), 0u);
    for (size_t n : {1u, 20u, 64u, 384u, 1024u}) {
        EXPECT_EQ(MaxNamespacesForFileDescriptors(RequiredFileDescriptors(n)), n);
    }
}

TEST(NsLimitFdTest, DefaultLimitStartsWithSoftAndHardAt1024) {
    EXPECT_TRUE(CheckFileDescriptors(1024, 64).ok);
}

TEST(NsLimitFdTest, ErrorNamesCurrentNeededAndMaximum) {
    FdCheck check = CheckFileDescriptors(1024, 128);
    ASSERT_FALSE(check.ok);
    EXPECT_EQ(check.current, 1024u);
    EXPECT_EQ(check.required, 1664u);
    EXPECT_EQ(check.max_namespaces, 69u);
    EXPECT_NE(check.error.find("1024"), std::string::npos) << check.error;
    EXPECT_NE(check.error.find("1664"), std::string::npos) << check.error;
    EXPECT_NE(check.error.find("at most 69"), std::string::npos) << check.error;
    EXPECT_NE(check.error.find("namespace.max_namespaces_per_instance=128"), std::string::npos)
        << check.error;
}

TEST(NsLimitFdTest, RaiseCandidatesGoToTheHardLimitThenTheNeededNumber) {
    // Soft 256 (macOS default), hard far above: hard first, needed as the fallback.
    auto c = FdRaiseCandidates({256, 10240}, 960);
    ASSERT_EQ(c.size(), 2u);
    EXPECT_EQ(c[0], 10240u);
    EXPECT_EQ(c[1], 960u);
    // Unlimited hard limit: raise to the needed number only.
    c = FdRaiseCandidates({256, kFdUnlimited}, 960);
    ASSERT_EQ(c.size(), 1u);
    EXPECT_EQ(c[0], 960u);
    // Hard limit below the need: raise to it and let the check refuse.
    c = FdRaiseCandidates({256, 512}, 960);
    ASSERT_EQ(c.size(), 1u);
    EXPECT_EQ(c[0], 512u);
    // Already enough but below the hard limit: still raise to the hard limit,
    // with no fallback because the need is already covered.
    c = FdRaiseCandidates({1024, 65536}, 960);
    ASSERT_EQ(c.size(), 1u);
    EXPECT_EQ(c[0], 65536u);
    // Already at the hard limit, or unlimited: nothing to do.
    EXPECT_TRUE(FdRaiseCandidates({1024, 1024}, 960).empty());
    EXPECT_TRUE(FdRaiseCandidates({512, 512}, 960).empty());
    EXPECT_TRUE(FdRaiseCandidates({2048, kFdUnlimited}, 960).empty());
    EXPECT_TRUE(FdRaiseCandidates({kFdUnlimited, kFdUnlimited}, 960).empty());
}

// ── descriptors: the real limit, as on a macOS default of 256 ───────────────

#if !defined(_WIN32)
class RealFdLimitTest : public ::testing::Test {
protected:
    void SetUp() override { ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &saved_), 0); }
    void TearDown() override { setrlimit(RLIMIT_NOFILE, &saved_); }
    struct rlimit saved_{};
};

TEST_F(RealFdLimitTest, RaisesTheSoftLimitFromTheMacOsDefault) {
    const uint64_t needed = RequiredFileDescriptors(64);
    struct rlimit start = saved_;
    if (start.rlim_max != RLIM_INFINITY && start.rlim_max < needed) {
        GTEST_SKIP() << "hard limit " << start.rlim_max << " is below " << needed;
    }
    start.rlim_cur = 256;
    ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &start), 0);
    ASSERT_EQ(ReadFileDescriptorLimits()->soft, 256u);

    auto after = RaiseFileDescriptorLimit(needed);
    ASSERT_TRUE(after.has_value());
    EXPECT_GE(after->soft, needed);
    EXPECT_TRUE(CheckFileDescriptors(after->soft, 64).ok);
}

TEST_F(RealFdLimitTest, PreflightRaisesAndAcceptsTheDefaultLimit) {
    const uint64_t needed = RequiredFileDescriptors(64);
    struct rlimit start = saved_;
    if (start.rlim_max != RLIM_INFINITY && start.rlim_max < needed) {
        GTEST_SKIP() << "hard limit below " << needed;
    }
    start.rlim_cur = 256;
    ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &start), 0);

    NamespaceLimitPreflight result = RunNamespaceLimitPreflight(64);
    EXPECT_TRUE(result.ok) << result.error;
    ASSERT_FALSE(result.info.empty());
    EXPECT_NE(result.info.front().find("raised from 256"), std::string::npos);
    EXPECT_GE(ReadFileDescriptorLimits()->soft, needed);
}
#endif

// ── memory ───────────────────────────────────────────────────────────────────

TEST(NsLimitMemoryTest, EstimateIsBasePlus45MiBPerNamespace) {
    EXPECT_EQ(EstimateMemoryBytes(0), kMemoryBaseBytes);
    EXPECT_EQ(EstimateMemoryBytes(64), kMemoryBaseBytes + 64 * 45 * kMiB);
    // 1.9 GiB + 64 * 45 MiB is about 4.7 GiB.
    EXPECT_NEAR(static_cast<double>(EstimateMemoryBytes(64)) / kGiBytes, 4.71, 0.01);
}

TEST(NsLimitMemoryTest, RecommendationFollowsTheTable) {
    EXPECT_EQ(RecommendedNamespaceLimit(4 * kGiBytes), 20u);
    EXPECT_EQ(RecommendedNamespaceLimit(8 * kGiBytes), 64u);
    EXPECT_EQ(RecommendedNamespaceLimit(16 * kGiBytes), 128u);
    EXPECT_EQ(RecommendedNamespaceLimit(32 * kGiBytes), 256u);
    // A little under the nominal size still counts as that size.
    EXPECT_EQ(RecommendedNamespaceLimit(8 * kGiBytes - 400 * kMiB), 64u);
    // Between rows: the lower row. Above the last row: the last value.
    EXPECT_EQ(RecommendedNamespaceLimit(12 * kGiBytes), 64u);
    EXPECT_EQ(RecommendedNamespaceLimit(128 * kGiBytes), 256u);
    // Below the first row the formula applies, never below 1.
    EXPECT_EQ(RecommendedNamespaceLimit(2 * kGiBytes), (2 * kGiBytes - kMemoryBaseBytes) / (45 * kMiB));
    EXPECT_EQ(RecommendedNamespaceLimit(1 * kGiBytes), 1u);
}

TEST(NsLimitMemoryTest, DefaultLimitWarnsOnFourGigabytes) {
    MemoryCheck check = CheckMemoryEstimate(64, 4 * kGiBytes);
    ASSERT_TRUE(check.warn);
    EXPECT_EQ(check.recommended, 20u);
    EXPECT_NE(check.message.find("namespace.max_namespaces_per_instance=64"), std::string::npos)
        << check.message;
    EXPECT_NE(check.message.find("4.7 GiB"), std::string::npos) << check.message;
    EXPECT_NE(check.message.find("4.0 GiB"), std::string::npos) << check.message;
    EXPECT_NE(check.message.find("Suggested limit for this much memory: 20"), std::string::npos)
        << check.message;
}

TEST(NsLimitMemoryTest, NoWarningWhenItFitsOrWhenMemoryIsUnknown) {
    EXPECT_FALSE(CheckMemoryEstimate(64, 8 * kGiBytes).warn);
    EXPECT_FALSE(CheckMemoryEstimate(256, 32 * kGiBytes).warn);
    EXPECT_FALSE(CheckMemoryEstimate(1024, 0).warn);
    // 1024 namespaces need about 47.9 GiB: warn on 32 GiB, suggest the table value.
    MemoryCheck big = CheckMemoryEstimate(1024, 32 * kGiBytes);
    ASSERT_TRUE(big.warn);
    EXPECT_EQ(big.recommended, 256u);
}

TEST(NsLimitMemoryTest, CgroupFileParsing) {
    EXPECT_EQ(ParseCgroupMemoryLimit("4294967296\n"), std::optional<uint64_t>(4294967296ull));
    EXPECT_FALSE(ParseCgroupMemoryLimit("max\n").has_value());
    EXPECT_FALSE(ParseCgroupMemoryLimit("").has_value());
    EXPECT_FALSE(ParseCgroupMemoryLimit("garbage").has_value());
    // cgroup v1 "no limit".
    EXPECT_FALSE(ParseCgroupMemoryLimit("9223372036854771712\n").has_value());
}

class CgroupRootTest : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = std::filesystem::temp_directory_path() /
                ("ns_limit_cgroup_" + std::to_string(reinterpret_cast<uintptr_t>(this)));
        std::filesystem::create_directories(root_);
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }
    void Write(const std::string& rel, const std::string& content) {
        std::filesystem::create_directories((root_ / rel).parent_path());
        std::ofstream(root_ / rel) << content;
    }
    std::filesystem::path root_;
};

TEST_F(CgroupRootTest, ReadsVersionTwo) {
    Write("sys/fs/cgroup/memory.max", "4294967296\n");
    EXPECT_EQ(ReadCgroupMemoryLimit(root_.string()), std::optional<uint64_t>(4294967296ull));
}

TEST_F(CgroupRootTest, ReadsVersionOne) {
    Write("sys/fs/cgroup/memory/memory.limit_in_bytes", "8589934592\n");
    EXPECT_EQ(ReadCgroupMemoryLimit(root_.string()), std::optional<uint64_t>(8589934592ull));
}

TEST_F(CgroupRootTest, UnlimitedOrAbsentMeansNoLimit) {
    EXPECT_FALSE(ReadCgroupMemoryLimit(root_.string()).has_value());
    Write("sys/fs/cgroup/memory.max", "max\n");
    EXPECT_FALSE(ReadCgroupMemoryLimit(root_.string()).has_value());
}

TEST(NsLimitMemoryTest, ReadsPhysicalMemoryOnThisMachine) {
    EXPECT_GT(PhysicalMemoryBytes(), 256 * kMiB);
    EXPECT_GT(AvailableMemoryBytes(), 0u);
    EXPECT_LE(AvailableMemoryBytes(), PhysicalMemoryBytes());
}

// ── startup: catalog larger than the limit ───────────────────────────────────

class CatalogOverLimitTest : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = std::filesystem::temp_directory_path() /
                ("ns_limit_catalog_" + std::to_string(reinterpret_cast<uintptr_t>(this)));
        std::filesystem::create_directories(root_);
        ASSERT_TRUE(catalog_.Open((root_ / "catalog.db").string()).ok());
        router_ = std::make_unique<catalog::DefaultINSRouter>(catalog_.db());
    }
    void TearDown() override {
        router_.reset();
        catalog_.Close();
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }
    void Add(const std::string& id) {
        catalog::NSMetadata m;
        m.namespace_id = id;
        m.name = id;
        m.tenant_id = "default_tenant";
        ASSERT_TRUE(router_->CreateNamespace(m).ok());
    }
    std::filesystem::path root_;
    catalog::CatalogDb catalog_;
    std::unique_ptr<catalog::DefaultINSRouter> router_;
};

TEST_F(CatalogOverLimitTest, StartupIsRefusedAndTheErrorNamesBothNumbers) {
    for (const char* id : {"a", "b", "c"}) Add(id);
    Status s = CheckCatalogWithinLimit(*router_, 2);
    ASSERT_FALSE(s.ok());
    EXPECT_NE(s.message().find("holds 3 namespaces"), std::string::npos) << s.message();
    EXPECT_NE(s.message().find("is 2"), std::string::npos) << s.message();
    EXPECT_NE(s.message().find("Raise the limit to at least 3"), std::string::npos) << s.message();
    EXPECT_NE(s.message().find("delete the namespaces you no longer need"), std::string::npos)
        << s.message();
    EXPECT_NE(s.message().find("CORTRIX_NAMESPACE_MAX_NAMESPACES_PER_INSTANCE"), std::string::npos);
}

TEST_F(CatalogOverLimitTest, AtTheLimitStartsAndDeletedNamespacesDoNotCount) {
    for (const char* id : {"a", "b", "c"}) Add(id);
    EXPECT_TRUE(CheckCatalogWithinLimit(*router_, 3).ok());
    ASSERT_TRUE(router_->DeleteNamespace("c").ok());
    EXPECT_TRUE(CheckCatalogWithinLimit(*router_, 2).ok());
}

TEST(NsLimitMessagesTest, IgnoredKeyWarningDoesNotPresentANewNameForTheOldKey) {
    const std::string w = IgnoredNamespaceKeyWarning("namespace.max_active");
    EXPECT_NE(w.find("namespace.max_active has no effect and is ignored"), std::string::npos) << w;
    EXPECT_NE(w.find("never limited the number of namespaces"), std::string::npos) << w;
    EXPECT_EQ(w.find("renamed"), std::string::npos) << w;
}

}  // namespace
}  // namespace cortrix::resource
