#pragma once
#include <optional>
#include <ostream>
#include <string>

#include "cortrix/onnx/startup_validator.h"

namespace cortrix {
struct CortrixConfig;
}

namespace cortrix::onnx {

/// `cortrix-server --check-onnx` dry-run logic (F22 §9.4). Renders the human-
/// readable [OK]/[FAIL] report from a StartupValidator::ValidationReport and
/// returns the process exit code (0 = all checks passed, 1 = a check failed).
/// On failure the report goes to `err` (stderr) with the CX_ERR_* code +
/// structured fields; on success the per-check OK lines go to `out` (stdout).
/// A successful report with no registered models also prints a [WARN] line.
///
/// Pure rendering over a given report → fully testable with no real server /
/// no real models. RunServer dispatches the dry-run through RunCheckOnnxCli
/// after loading and validating the config, before starting the server.
int RenderCheckOnnxReport(const StartupValidator::ValidationReport& report,
                          std::ostream& out, std::ostream& err);

/// Full `--check-onnx` entry: collect registered models from `config`, run
/// StartupValidator::ValidateVerbose, render via RenderCheckOnnxReport. Returns
/// the exit code. Called by RunServer before logging and server startup.
int RunCheckOnnxCli(const CortrixConfig& config,
                    std::ostream& out, std::ostream& err);

/// Print the loaded runtime version and exit without starting the server.
/// Returns nullopt unless an argument after the program name is --runtime-version.
std::optional<int> MaybeRunRuntimeVersionCli(int argc, char* argv[],
                                           std::ostream& out, std::ostream& err);

/// Recognize --check-onnx after the program name for validation without server startup.
bool HasCheckOnnxFlag(int argc, char* argv[]);

/// Accept an omitted config; report an unreadable explicit path for --check-onnx.
bool CheckOnnxConfigReadable(const std::string& config_path, std::ostream& err);

}  // namespace cortrix::onnx
