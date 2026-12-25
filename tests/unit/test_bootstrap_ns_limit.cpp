// Startup refusals for namespace.max_namespaces_per_instance. They boot the real
// RunServer() entry with a bad setting and read the result from the return code
// and the server log, the two places an operator sees them. Each refusal happens
// before any model is loaded, so these tests return in well under a second.
#include <gtest/gtest.h>

#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>

#include "cortrix/catalog/catalog_db.h"
#include "cortrix/catalog/catalog_types.h"
#include "cortrix/catalog/default_ns_router.h"
#include "cortrix/config/config.h"
#include "cortrix/logging/logging.h"
#include "cortrix/server/bootstrap.h"
#include "support/free_port.h"

namespace cortrix {
namespace {

constexpr const char* kLimitEnv = "CORTRIX_NAMESPACE_MAX_NAMESPACES_PER_INSTANCE";

std::string Slurp(const std::filesystem::path& path) {
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

class BootstrapNsLimitTest : public ::testing::Test {
protected:
    void SetUp() override {
        base_ = std::filesystem::temp_directory_path() /
                ("cortrix_bootstrap_nslimit_" + std::to_string(getpid()));
        data_dir_ = base_ / "data";
        log_file_ = base_ / "server.log";
        config_path_ = base_ / "config.yaml";
        std::error_code ec;
        std::filesystem::remove_all(base_, ec);
        std::filesystem::create_directories(data_dir_);
        WriteConfig("");
        for (const char* v : {"CORTRIX_LOG_LEVEL", "CORTRIX_LOG_FORMAT", "CORTRIX_LOG_OUTPUT",
                              "CORTRIX_DATA_DIR", kLimitEnv}) {
            unsetenv(v);
        }
        setenv("CORTRIX_METRICS_PORT", std::to_string(cortrix::test::PickFreePort()).c_str(), 1);
    }
    void TearDown() override {
        unsetenv(kLimitEnv);
        unsetenv("CORTRIX_METRICS_PORT");
        LogConfig lc;
        InitLogging(lc);  // the server leaves its logger on this fixture's file
        std::error_code ec;
        std::filesystem::remove_all(base_, ec);
    }

    void WriteConfig(const std::string& namespace_extra) {
        std::ofstream cfg(config_path_);
        cfg << "server:\n  host: \"127.0.0.1\"\n  port: " << cortrix::test::PickFreePort() << "\n"
            << "namespace:\n  data_dir: " << data_dir_.string() << "\n"
            << namespace_extra << "log:\n  level: \"info\"\n  format: \"text\"\n  output: "
            << log_file_.string() << "\n";
    }

    void SeedCatalog(int count) {
        catalog::CatalogDb db;
        ASSERT_TRUE(db.Open((data_dir_ / "catalog.db").string()).ok());
        catalog::DefaultINSRouter router(db.db());
        for (int i = 0; i < count; ++i) {
            catalog::NSMetadata m;
            m.namespace_id = "ns-" + std::to_string(i);
            m.name = m.namespace_id;
            m.tenant_id = "default_tenant";
            ASSERT_TRUE(router.CreateNamespace(m).ok());
        }
        db.Close();
    }

    int Run() {
        std::string program = "cortrix-server";
        std::string flag = "--config";
        std::string config_arg = config_path_.string();
        char* argv[] = {program.data(), flag.data(), config_arg.data()};
        return server::RunServer(3, argv);
    }

    std::filesystem::path base_, data_dir_, log_file_, config_path_;
};

TEST_F(BootstrapNsLimitTest, CatalogLargerThanTheLimitRefusesToStart) {
    SeedCatalog(3);
    setenv(kLimitEnv, "2", 1);

    EXPECT_EQ(Run(), 1);
    const std::string log = Slurp(log_file_);
    EXPECT_NE(log.find("Refusing to start"), std::string::npos) << log.substr(0, 3000);
    EXPECT_NE(log.find("holds 3 namespaces"), std::string::npos) << log.substr(0, 3000);
    EXPECT_NE(log.find("max_namespaces_per_instance is 2"), std::string::npos)
        << log.substr(0, 3000);
    // Nothing was loaded: the refusal came before the pool existed.
    EXPECT_EQ(log.find("StartupLoadAll"), std::string::npos);
}

TEST_F(BootstrapNsLimitTest, OutOfRangeEnvironmentValueRefusesToStart) {
    setenv(kLimitEnv, "2000", 1);
    EXPECT_EQ(Run(), 1);
}

TEST_F(BootstrapNsLimitTest, LegacyKeysWarnAndTheCheckStillRuns) {
    SeedCatalog(3);
    WriteConfig("  max_active: 5\n  idle_timeout_s: 10\n");
    setenv(kLimitEnv, "2", 1);

    EXPECT_EQ(Run(), 1);  // refused for the catalog, not for the legacy keys
    const std::string log = Slurp(log_file_);
    EXPECT_NE(log.find("namespace.max_active has no effect and is ignored"), std::string::npos)
        << log.substr(0, 3000);
    EXPECT_NE(log.find("namespace.idle_timeout_s has no effect and is ignored"), std::string::npos);
    EXPECT_NE(log.find("holds 3 namespaces"), std::string::npos);
}

}  // namespace
}  // namespace cortrix
