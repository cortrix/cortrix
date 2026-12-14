#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "cortrix/config/config.h"
#include "cortrix/onnx/onnx_cli.h"
#include "cortrix/onnx/onnx_error.h"
#include "cortrix/onnx/onnx_metrics.h"
#include "cortrix/onnx/runtime.h"
#include "cortrix/onnx/startup_validator.h"

namespace cortrix::onnx {
namespace {

class OnnxCliTest : public ::testing::Test {
 protected:
    void SetUp() override { OnnxMetrics::Instance().ResetForTest(); }
    void TearDown() override { OnnxMetrics::Instance().ResetForTest(); }
};

class Argv {
 public:
    explicit Argv(std::initializer_list<std::string> args) : args_(args) {
        for (auto& arg : args_) argv_.push_back(arg.data());
    }
    Argv(const Argv& other) : args_(other.args_) {
        for (auto& arg : args_) argv_.push_back(arg.data());
    }
    Argv& operator=(const Argv&) = delete;
    Argv(Argv&&) = delete;
    Argv& operator=(Argv&&) = delete;
    int argc() const { return static_cast<int>(argv_.size()); }
    char** argv() { return argv_.data(); }

 private:
    std::vector<std::string> args_;
    std::vector<char*> argv_;
};

TEST_F(OnnxCliTest, RuntimeVersionWithoutFlagLeavesStreamsEmpty) {
    for (auto args : {Argv{"cortrix-server"}, Argv{"cortrix-server", "--config", "x.yaml"},
                      Argv{"cortrix-server", "--runtime-version-foo"}, Argv{"--runtime-version"}}) {
        std::ostringstream out, err;
        EXPECT_FALSE(MaybeRunRuntimeVersionCli(args.argc(), args.argv(), out, err).has_value());
        EXPECT_TRUE(out.str().empty());
        EXPECT_TRUE(err.str().empty());
    }
}

TEST_F(OnnxCliTest, RuntimeVersionPrintsLoadedVersionOrReportsUnlinkedRuntime) {
    for (auto args : {Argv{"cortrix-server", "--runtime-version"},
                      Argv{"cortrix-server", "--config", "x.yaml", "--runtime-version"}}) {
        std::ostringstream out, err;
        const auto code = MaybeRunRuntimeVersionCli(args.argc(), args.argv(), out, err);
        ASSERT_TRUE(code.has_value());
        if (Runtime::IsRuntimeLinked()) {
            EXPECT_EQ(*code, 0);
            EXPECT_EQ(out.str(), Runtime::GetRuntimeVersion() + "\n");
            EXPECT_TRUE(err.str().empty());
        } else {
            EXPECT_EQ(*code, 1);
            EXPECT_TRUE(out.str().empty());
            EXPECT_FALSE(err.str().empty());
        }
    }
}

TEST_F(OnnxCliTest, CheckOnnxRecognizesOnlyExactFlagAfterProgramName) {
    for (auto args : {Argv{"cortrix-server", "--check-onnx"},
                      Argv{"cortrix-server", "--config", "x.yaml", "--check-onnx"}}) {
        EXPECT_TRUE(HasCheckOnnxFlag(args.argc(), args.argv()));
    }
    for (auto args : {Argv{"cortrix-server"}, Argv{"cortrix-server", "--check-onnx-foo"},
                      Argv{"--check-onnx"}}) {
        EXPECT_FALSE(HasCheckOnnxFlag(args.argc(), args.argv()));
    }
}

TEST_F(OnnxCliTest, ArgvCopyOwnsStringsAfterSourceIsDestroyed) {
    std::optional<Argv> source(std::in_place,
                              std::initializer_list<std::string>{"cortrix-server", "--check-onnx"});
    Argv copy(*source);
    EXPECT_NE(copy.argv()[1], source->argv()[1]);
    source.reset();
    EXPECT_TRUE(HasCheckOnnxFlag(copy.argc(), copy.argv()));
    EXPECT_STREQ(copy.argv()[1], "--check-onnx");
}

TEST_F(OnnxCliTest, CheckOnnxConfigReadableAcceptsEmptyPath) {
    std::ostringstream err;
    EXPECT_TRUE(CheckOnnxConfigReadable("", err));
    EXPECT_TRUE(err.str().empty());
}

TEST_F(OnnxCliTest, CheckOnnxConfigReadableReportsMissingAndAcceptsReadableFile) {
    char pattern[] = "/tmp/cortrix-onnx-cli-XXXXXX";
    const char* dir = mkdtemp(pattern);
    ASSERT_NE(dir, nullptr);
    const auto path = std::filesystem::path(dir) / "config.yaml";
    std::ostringstream err;
    EXPECT_FALSE(CheckOnnxConfigReadable(path.string(), err));
    EXPECT_NE(err.str().find("[FAIL] config file cannot be read: " + path.string()), std::string::npos);
    EXPECT_NE(err.str().find("action: pass the --config path the running service uses"), std::string::npos);
    {
        std::ofstream file(path);
        EXPECT_TRUE(file.good());
        file << "{}\n";
    }
    std::ostringstream readable_err;
    EXPECT_TRUE(CheckOnnxConfigReadable(path.string(), readable_err));
    EXPECT_TRUE(readable_err.str().empty());
    std::filesystem::remove_all(dir);
}

TEST_F(OnnxCliTest, RenderPassReportWithoutModelsWarns) {
    StartupValidator::ValidationReport report;
    report.status = Status::Ok();
    report.runtime_version = "1.17.1";
    report.runtime_major = 1;
    std::ostringstream out, err;
    EXPECT_EQ(RenderCheckOnnxReport(report, out, err), 0);
    EXPECT_NE(out.str().find("\n[WARN]"), std::string::npos);
    EXPECT_NE(out.str().find("All checks passed"), std::string::npos);
    EXPECT_TRUE(err.str().empty());
}

// TC-11: dry-run PASS → exit 0, stdout all-OK, stderr empty.
TEST_F(OnnxCliTest, RenderPassReport) {
    StartupValidator::ValidationReport report;
    report.status = Status::Ok();
    report.runtime_version = "1.17.1";
    report.runtime_major = 1;
    report.supported_opset_range = {7, 19};
    report.models.push_back({"/models/bge-m3/model.onnx", 17, true});

    std::ostringstream out, err;
    int code = RenderCheckOnnxReport(report, out, err);

    EXPECT_EQ(code, 0);
    EXPECT_NE(out.str().find("[OK] ONNX Runtime: 1.17.1"), std::string::npos);
    EXPECT_NE(out.str().find("opset 17 in [7, 19]"), std::string::npos);
    EXPECT_EQ(out.str().find("[WARN]"), std::string::npos);
    EXPECT_NE(out.str().find("All checks passed"), std::string::npos);
    EXPECT_TRUE(err.str().empty());
    // Outcome metric recorded as ok.
    EXPECT_EQ(OnnxMetrics::Instance().StartupValidationCount(
                  OnnxMetrics::StartupResult::kOk), 1u);
}

// A skipped (missing) model renders [SKIP] rather than [OK]/[FAIL].
TEST_F(OnnxCliTest, RenderPassReportWithSkippedModel) {
    StartupValidator::ValidationReport report;
    report.status = Status::Ok();
    report.runtime_version = "1.17.1";
    report.runtime_major = 1;
    report.supported_opset_range = {7, 19};
    report.models.push_back({"/models/absent.onnx", 0, false});

    std::ostringstream out, err;
    EXPECT_EQ(RenderCheckOnnxReport(report, out, err), 0);
    EXPECT_NE(out.str().find("[SKIP] Model /models/absent.onnx"), std::string::npos);
    EXPECT_EQ(out.str().find("[WARN]"), std::string::npos);
}

// TC-12: dry-run FAIL (opset incompatible) → exit 1, stderr has code +
// structured fields, stdout empty.
TEST_F(OnnxCliTest, RenderOpsetFailReport) {
    StartupValidator::ValidationReport report;
    report.runtime_version = "1.17.1";
    report.runtime_major = 1;
    report.supported_opset_range = {7, 19};
    report.models.push_back({"/models/bge-reranker-v2-m3.onnx", 20, true});
    report.status = OnnxStatus(OnnxErrorCode::kOpsetIncompatible,
                               "model opset 20 outside range");

    std::ostringstream out, err;
    int code = RenderCheckOnnxReport(report, out, err);

    EXPECT_EQ(code, 1);
    EXPECT_TRUE(out.str().empty());
    EXPECT_NE(err.str().find("[FAIL] CX_ERR_ONNX_OPSET_INCOMPATIBLE"), std::string::npos);
    EXPECT_NE(err.str().find("model_path: /models/bge-reranker-v2-m3.onnx"), std::string::npos);
    EXPECT_NE(err.str().find("model_opset: 20"), std::string::npos);
    EXPECT_NE(err.str().find("supported_opset_range: [7, 19]"), std::string::npos);
    EXPECT_NE(err.str().find("action: downgrade_model_or_upgrade_runtime"), std::string::npos);
    EXPECT_EQ(OnnxMetrics::Instance().StartupValidationCount(
                  OnnxMetrics::StartupResult::kOpsetIncompatible), 1u);
}

// FAIL (version mismatch) → stderr has the version-mismatch code + action.
TEST_F(OnnxCliTest, RenderVersionMismatchFailReport) {
    StartupValidator::ValidationReport report;
    report.runtime_version = "2.0.1";
    report.runtime_major = 2;
    report.supported_opset_range = {0, 0};
    report.status = OnnxStatus(OnnxErrorCode::kRuntimeVersionMismatch,
                               "loaded major 2 != compiled 1");

    std::ostringstream out, err;
    int code = RenderCheckOnnxReport(report, out, err);

    EXPECT_EQ(code, 1);
    EXPECT_NE(err.str().find("[FAIL] CX_ERR_ONNXRT_VERSION_MISMATCH"), std::string::npos);
    EXPECT_NE(err.str().find("current_version: 2.0.1"), std::string::npos);
    EXPECT_NE(err.str().find("action: replace_so_or_rebuild"), std::string::npos);
    EXPECT_EQ(OnnxMetrics::Instance().StartupValidationCount(
                  OnnxMetrics::StartupResult::kVersionMismatch), 1u);
}

// RunCheckOnnxCli end-to-end on a stub-only config (no model_path) → PASS, and
// sets the runtime version Info gauge when a runtime is linked.
TEST_F(OnnxCliTest, RunCheckOnnxCliStubConfigPasses) {
    CortrixConfig config;  // empty embedding.model_path → nothing registered
    std::ostringstream out, err;
    int code = RunCheckOnnxCli(config, out, err);
    EXPECT_EQ(code, 0);
    EXPECT_NE(out.str().find("\n[WARN]"), std::string::npos);
    EXPECT_NE(out.str().find("All checks passed"), std::string::npos);
    if (Runtime::IsRuntimeLinked()) {
        // Info gauge populated from the loaded runtime version.
        std::string metrics = OnnxMetrics::Instance().RenderOpenMetrics();
        EXPECT_NE(metrics.find("cortrix_onnx_runtime_version_info{major=\"1\""),
                  std::string::npos);
    }
}

}  // namespace
}  // namespace cortrix::onnx
