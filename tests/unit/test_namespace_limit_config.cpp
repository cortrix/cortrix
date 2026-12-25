#include <gtest/gtest.h>

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

#include "cortrix/config/config.h"
#include "cortrix/resource/ns_limit_preflight.h"

// namespace.max_namespaces_per_instance: file key, environment override, range and
// the two legacy keys that no longer do anything.
namespace cortrix {
namespace {

constexpr const char* kEnv = "CORTRIX_NAMESPACE_MAX_NAMESPACES_PER_INSTANCE";

class NamespaceLimitConfigTest : public ::testing::Test {
protected:
    void SetUp() override {
        unsetenv(kEnv);
        path_ = std::string("/tmp/cortrix_ns_limit_cfg_") + std::to_string(getpid()) + ".yaml";
    }
    void TearDown() override {
        unsetenv(kEnv);
        std::remove(path_.c_str());
    }
    CortrixConfig LoadYaml(const std::string& body) {
        std::ofstream(path_) << body;
        return LoadConfig(path_);
    }
    static bool Mentions(const std::vector<std::string>& errors, const std::string& text) {
        for (const auto& e : errors) {
            if (e.find(text) != std::string::npos) return true;
        }
        return false;
    }
    std::string path_;
};

TEST_F(NamespaceLimitConfigTest, DefaultIs64AndValid) {
    auto config = LoadConfig("");
    EXPECT_EQ(config.ns.max_namespaces_per_instance, 64);
    EXPECT_TRUE(ValidateConfig(config).empty());
}

TEST_F(NamespaceLimitConfigTest, FileKeyIsRead) {
    auto config = LoadYaml("namespace:\n  max_namespaces_per_instance: 300\n");
    EXPECT_EQ(config.ns.max_namespaces_per_instance, 300);
    EXPECT_TRUE(ValidateConfig(config).empty());
}

TEST_F(NamespaceLimitConfigTest, RangeIsOneToTenTwentyFour) {
    for (int64_t ok : {1, 64, 384, 1024}) {
        CortrixConfig config;
        config.ns.max_namespaces_per_instance = ok;
        EXPECT_FALSE(Mentions(ValidateConfig(config), "max_namespaces_per_instance")) << ok;
    }
    for (int64_t bad : {-5, 0, 1025, 100000}) {
        CortrixConfig config;
        config.ns.max_namespaces_per_instance = bad;
        EXPECT_TRUE(Mentions(ValidateConfig(config), "max_namespaces_per_instance")) << bad;
    }
}

TEST_F(NamespaceLimitConfigTest, OutOfRangeFileValueIsRefusedWithBothWaysToSetIt) {
    auto config = LoadYaml("namespace:\n  max_namespaces_per_instance: 2000\n");
    auto errors = ValidateConfig(config);
    ASSERT_TRUE(Mentions(errors, "[1, 1024], got 2000"));
    EXPECT_TRUE(Mentions(errors, kEnv));
}

TEST_F(NamespaceLimitConfigTest, EnvironmentOverridesTheFile) {
    setenv(kEnv, "128", 1);
    auto config = LoadYaml("namespace:\n  max_namespaces_per_instance: 300\n");
    EXPECT_EQ(config.ns.max_namespaces_per_instance, 128);
    EXPECT_TRUE(ValidateConfig(config).empty());
}

TEST_F(NamespaceLimitConfigTest, EmptyEnvironmentValueCountsAsNotSet) {
    setenv(kEnv, "", 1);
    auto config = LoadYaml("namespace:\n  max_namespaces_per_instance: 300\n");
    EXPECT_EQ(config.ns.max_namespaces_per_instance, 300);
    EXPECT_TRUE(ValidateConfig(config).empty());
    EXPECT_EQ(LoadConfig("").ns.max_namespaces_per_instance, 64);
}

TEST_F(NamespaceLimitConfigTest, EnvironmentRangeEdges) {
    setenv(kEnv, "1", 1);
    EXPECT_TRUE(ValidateConfig(LoadConfig("")).empty());
    setenv(kEnv, "1024", 1);
    EXPECT_TRUE(ValidateConfig(LoadConfig("")).empty());
    for (const char* bad : {"0", "1025", "-1"}) {
        setenv(kEnv, bad, 1);
        auto errors = ValidateConfig(LoadConfig(""));
        EXPECT_TRUE(Mentions(errors, "max_namespaces_per_instance")) << bad;
    }
}

TEST_F(NamespaceLimitConfigTest, NonIntegerEnvironmentValueIsRefused) {
    for (const char* bad : {"abc", "12x", "1.5", " ", "0x10", "99999999999999999999"}) {
        setenv(kEnv, bad, 1);
        auto config = LoadConfig("");
        auto errors = ValidateConfig(config);
        ASSERT_FALSE(errors.empty()) << bad;
        EXPECT_TRUE(Mentions(errors, std::string(kEnv) + " must be an integer in range [1, 1024]"))
            << bad;
    }
}

TEST_F(NamespaceLimitConfigTest, LegacyKeysAreIgnoredWithoutRefusingStartup) {
    auto config = LoadYaml(
        "namespace:\n  data_dir: /data\n  max_active: 0\n  idle_timeout_s: -1\n");
    // Values that used to fail validation no longer do: the keys do nothing.
    EXPECT_TRUE(ValidateConfig(config).empty());
    ASSERT_EQ(config.ns.ignored_keys.size(), 2u);
    EXPECT_EQ(config.ns.ignored_keys[0], "namespace.max_active");
    EXPECT_EQ(config.ns.ignored_keys[1], "namespace.idle_timeout_s");
    EXPECT_EQ(config.ns.max_namespaces_per_instance, 64);  // not a rename
}

TEST_F(NamespaceLimitConfigTest, NoLegacyKeysNoWarnings) {
    auto config = LoadYaml("namespace:\n  data_dir: /data\n");
    EXPECT_TRUE(config.ns.ignored_keys.empty());
}

TEST(NamespaceLimitConstantsTest, RangeConstantsMatchTheDocumentedValues) {
    EXPECT_EQ(resource::kMinNamespaceLimit, 1);
    EXPECT_EQ(resource::kMaxNamespaceLimit, 1024);
    EXPECT_EQ(resource::kDefaultNamespaceLimit, 64);
    EXPECT_EQ(CortrixConfig{}.ns.max_namespaces_per_instance, resource::kDefaultNamespaceLimit);
}

}  // namespace
}  // namespace cortrix
