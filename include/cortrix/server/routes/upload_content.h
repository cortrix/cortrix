#pragma once
#include <string>

#include <nlohmann/json.hpp>

#include "cortrix/common/base64.h"
#include "cortrix/common/status.h"

namespace cortrix::server {

/// Reads the document bytes of a JSON upload: `content` interpreted according to
/// the optional `content_encoding` (POST /documents body and each
/// POST /documents/batch item, api/paths/documents.yaml).
///
/// - absent, null or "utf-8": `content` is the document text, taken as-is;
/// - "base64": `content` is the file's bytes in standard base64 and is decoded
///   here, so the parser receives the original file (a PDF stays a PDF).
///
/// The caller has already checked that `content` is a string. Returns
/// InvalidArgument for a non-string or unknown `content_encoding` and for
/// base64 that does not decode.
inline Status ReadUploadContent(const nlohmann::json& obj, std::string* out) {
    const std::string& raw = obj["content"].get_ref<const std::string&>();
    const auto it = obj.find("content_encoding");
    if (it == obj.end() || it->is_null()) {
        *out = raw;
        return Status::Ok();
    }
    if (!it->is_string()) {
        return Status::InvalidArgument("'content_encoding' must be a string");
    }
    const std::string& encoding = it->get_ref<const std::string&>();
    if (encoding == "utf-8") {
        *out = raw;
        return Status::Ok();
    }
    if (encoding == "base64") {
        if (!Base64Decode(raw, out)) {
            return Status::InvalidArgument(
                "'content' is not valid base64 (content_encoding is \"base64\")");
        }
        return Status::Ok();
    }
    // Echo short values only: the field is caller-controlled.
    const std::string shown = encoding.size() <= 32 ? encoding : encoding.substr(0, 32) + "...";
    return Status::InvalidArgument(
        "'content_encoding' must be \"utf-8\" or \"base64\", got \"" + shown + "\"");
}

}  // namespace cortrix::server
