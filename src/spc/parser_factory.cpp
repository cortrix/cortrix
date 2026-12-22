#include <cstdint>
#include "cortrix/spc/parser_factory.h"

#include <algorithm>
#include <cctype>
#include <sys/stat.h>
#include <utility>

namespace cortrix::spc {

namespace {

constexpr int64_t kBytesPerMb = 1024 * 1024;

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string ParserRuntimeGuidance(const std::string& ext, const std::string& python_path,
                                  bool launch_failed) {
    if (launch_failed) {
        return "Could not start the parser interpreter '" + python_path +
               "' (spc.python_bin). Every upload, including .txt and .md, needs it; "
               "check that spc.python_bin points at an existing Python 3 executable.";
    }
    return "The parser for ." + ext +
           " is not installed for interpreter '" + python_path +
           "' (spc.python_bin); plain-text formats (txt, md) still work. "
           "In the Cortrix container image, start with CORTRIX_PROFILE=full to install "
           "the document parser stack; if the deployment already uses full, check that "
           "spc.python_bin points at the interpreter that has it. From source, install "
           "scripts/requirements-parser.txt into that interpreter.";
}

// Error ParsedDocs use the shared cortrix::spc::MakeErrorDoc (parser.cpp) so the
// registry-fill logic lives in one place.

/// The pure-image formats that route straight to OCR (§4.1 step 2): Docling does
/// not handle them.
bool IsImageExt(const std::string& ext) {
    return ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "tiff" ||
           ext == "tif" || ext == "bmp";
}

/// Every extension the factory accepts, with its media type. ExtensionToMimeType() and
/// SupportedExtensions() both read this table, so the reported list cannot miss one.
constexpr std::pair<const char*, const char*> kExtensionMimeTypes[] = {
    {"pdf", "application/pdf"},
    {"docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
    {"pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation"},
    {"xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
    {"html", "text/html"},
    {"htm", "text/html"},
    {"md", "text/markdown"},
    {"markdown", "text/markdown"},
    {"txt", "text/plain"},
    {"png", "image/png"},
    {"jpg", "image/jpeg"},
    {"jpeg", "image/jpeg"},
    {"tiff", "image/tiff"},
    {"tif", "image/tiff"},
    {"bmp", "image/bmp"},
};

}  // namespace

DocumentParserFactory::DocumentParserFactory(const ParserFactoryConfig& config)
    : config_(config) {}

std::string DocumentParserFactory::ExtractExtension(const std::string& filepath) {
    // Last path component, then text after the last dot. A leading-dot file with
    // no other dot (".bashrc") has no extension.
    std::string::size_type slash = filepath.find_last_of("/\\");
    std::string name = (slash == std::string::npos) ? filepath
                                                     : filepath.substr(slash + 1);
    std::string::size_type dot = name.find_last_of('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= name.size()) return "";
    return ToLower(name.substr(dot + 1));
}

std::string DocumentParserFactory::ExtensionToMimeType(const std::string& ext) {
    const std::string e = ToLower(ext);
    for (const auto& [known, mime] : kExtensionMimeTypes) {
        if (e == known) return mime;
    }
    return "";
}

const std::vector<std::string>& DocumentParserFactory::SupportedExtensions() {
    static const std::vector<std::string> kExtensions = [] {
        std::vector<std::string> out;
        for (const auto& entry : kExtensionMimeTypes) out.emplace_back(entry.first);
        return out;
    }();
    return kExtensions;
}

void DocumentParserFactory::SetPrimaryParser(std::unique_ptr<IDocumentParser> parser) {
    primary_ = std::move(parser);
}

void DocumentParserFactory::SetFallbackParser(std::unique_ptr<IDocumentParser> parser) {
    fallback_ = std::move(parser);
}

void DocumentParserFactory::RegisterParser(const std::string& name,
                                           std::unique_ptr<IDocumentParser> parser) {
    if (custom_parsers_.find(name) == custom_parsers_.end()) {
        custom_order_.push_back(name);
    }
    custom_parsers_[name] = std::move(parser);
}

std::vector<std::string> DocumentParserFactory::ListParsers() const {
    std::vector<std::string> names;
    if (primary_) names.push_back(primary_->Name());
    if (fallback_) names.push_back(fallback_->Name());
    for (const std::string& n : custom_order_) {
        names.push_back(n);
    }
    return names;
}

IDocumentParser* DocumentParserFactory::SelectPrimary(const std::string& ext) const {
    // §4.1 step 2: pure images go straight to OCR; everything else (PDF / Office
    // / markup / text) routes to the primary (Docling) parser. PDF per-page
    // pre-detection (§4.1 step 3) lives inside the Docling/OCR path itself (S2/S3).
    if (IsImageExt(ext)) {
        return fallback_.get();
    }
    return primary_.get();
}

bool DocumentParserFactory::NeedsFallback(const ParsedDoc& result,
                                          float threshold) const {
    // OCR cannot fix permanent file errors (password / corrupted) or a missing
    // parser runtime, which is a deployment condition.
    if (result.status == ParserErrorCode::kPasswordProtected ||
        result.status == ParserErrorCode::kCorruptedFile ||
        result.status == ParserErrorCode::kSubprocessFailed) {
        return false;
    }

    // Empty pages → try image extraction + OCR (Q2: image-only PPTX / scanned DOCX).
    if (result.pages.empty()) return true;

    // High proportion of failed pages → OCR may recover the scan pages.
    const size_t total = result.pages.size() + result.failed_pages.size();
    if (total > 0) {
        const double failed_ratio =
            static_cast<double>(result.failed_pages.size()) / static_cast<double>(total);
        if (failed_ratio > 0.5) return true;
    }

    // Low average page confidence across the parsed pages → likely a scan the
    // primary mis-handled.
    double sum = 0.0;
    size_t counted = 0;
    for (const ParsedPage& p : result.pages) {
        sum += p.page_metadata.page_confidence;
        ++counted;
    }
    if (counted > 0) {
        const double avg = sum / static_cast<double>(counted);
        if (avg < static_cast<double>(threshold)) return true;
    }
    return false;
}

ParsedDoc DocumentParserFactory::ParseDocument(const std::string& filepath,
                                               const ParserOptions& opts) {
    // --- 1. file pre-check (§4.1 step 1) ---
    struct stat st {};
    if (::stat(filepath.c_str(), &st) != 0) {
        return MakeErrorDoc(ParserErrorCode::kFileNotFound,
                         "File not found: " + filepath,
                         {{"filepath", filepath}});
    }

    if (opts.max_file_size_mb > 0) {
        const int64_t limit_bytes =
            static_cast<int64_t>(opts.max_file_size_mb) * kBytesPerMb;
        if (static_cast<int64_t>(st.st_size) > limit_bytes) {
            const int64_t actual_mb = static_cast<int64_t>(st.st_size) / kBytesPerMb;
            return MakeErrorDoc(ParserErrorCode::kFileTooLarge,
                             "File size exceeds limit",
                             {{"actual_size_mb", actual_mb},
                              {"limit_mb", opts.max_file_size_mb},
                              {"tier", "ce"}});
        }
    }

    const std::string ext = ExtractExtension(filepath);
    const std::string mime = ExtensionToMimeType(ext);
    if (mime.empty()) {
        return MakeErrorDoc(ParserErrorCode::kUnsupportedFormat,
                         "Unsupported file format: ." + ext,
                         {{"extension", ext},
                          {"supported_formats",
                           SupportedExtensions()}});
    }

    // --- 2. parser selection (§4.1 step 2) ---
    IDocumentParser* primary = SelectPrimary(ext);
    if (primary == nullptr) {
        // No parser registered for this route (e.g. image with no OCR parser
        // injected, or Docling not set). All parsers effectively failed.
        return MakeErrorDoc(ParserErrorCode::kAllParsersFailed,
                         "No parser available for ." + ext,
                         {{"attempted", nlohmann::json::array()}});
    }

    // --- 3. primary parse execution ---
    ParsedDoc result = primary->Parse(filepath, opts);
    if (result.status == ParserErrorCode::kSubprocessFailed) {
        if (!result.structured_data.is_object()) {
            result.structured_data = nlohmann::json::object();
        }
        const auto python = result.structured_data.find("python_path");
        const std::string python_path =
            python != result.structured_data.end() && python->is_string()
                ? python->get<std::string>()
                : (IsImageExt(ext) ? config_.paddleocr.python_path : config_.docling.python_path);
        const bool launch_failed = result.structured_data.contains("launch_failed") &&
                                   result.structured_data["launch_failed"] == true;
        const std::string guidance = ParserRuntimeGuidance(ext, python_path, launch_failed);
        if (!result.error_msg.empty()) result.error_msg += ". ";
        result.error_msg += guidance;
        const auto hint = result.structured_data.find("hint");
        if (hint != result.structured_data.end() && hint->is_string()) {
            result.structured_data["parser_hint"] = *hint;
        }
        result.structured_data["python_path"] = python_path;
        result.structured_data["hint"] = guidance;
        result.structured_data["extension"] = ext;
        return result;
    }

    // --- 4. fallback orchestration (§4.1 step 4-5, Q2) ---
    const bool fallback_allowed =
        opts.enable_ocr_fallback && config_.enable_paddleocr &&
        fallback_ != nullptr && fallback_.get() != primary;
    if (fallback_allowed && NeedsFallback(result, config_.fallback_confidence_threshold)) {
        ParsedDoc ocr = fallback_->Parse(filepath, opts);
        if (ocr.ok() && !ocr.pages.empty()) {
            // OCR recovered content. If the primary had also produced pages this
            // is a mixed result; otherwise it's a pure OCR result.
            if (!result.pages.empty()) {
                ocr.parser_name = std::string(primary->Name()) + "+" + fallback_->Name();
            }
            return ocr;
        }
        // Both failed → ALL_PARSERS_FAILED (§4.1 step 4 double failure). Keep each
        // parser's own reason (timeout and its limit, exit code, output cap, ...)
        // in the message and in structured_data.errors[], so the caller can tell a
        // too-long document from a damaged one.
        if (!result.ok() && !ocr.ok()) {
            const auto entry = [](const std::string& parser, const ParsedDoc& d) {
                return nlohmann::json{{"parser", parser},
                                      {"code", ParserErrorCodeString(d.status)},
                                      {"message", d.error_msg},
                                      {"structured_data", d.structured_data}};
            };
            const std::string primary_name = primary->Name();
            const std::string fallback_name = fallback_->Name();
            return MakeErrorDoc(
                ParserErrorCode::kAllParsersFailed,
                "All parsers failed (primary + OCR fallback): " + primary_name + ": " +
                    result.error_msg + "; " + fallback_name + ": " + ocr.error_msg,
                {{"attempted", nlohmann::json::array({primary_name, fallback_name})},
                 {"errors", nlohmann::json::array({entry(primary_name, result),
                                                   entry(fallback_name, ocr)})}});
        }
        // Primary produced something usable (non-empty) but tripped the
        // low-confidence threshold; OCR added nothing → keep primary's result.
    }

    return result;
}

}  // namespace cortrix::spc
