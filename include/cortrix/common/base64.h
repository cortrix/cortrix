#pragma once
#include <string>
#include <string_view>

namespace cortrix {

/// Decodes standard base64 (RFC 4648 section 4: A-Z a-z 0-9 + /) into raw bytes.
///
/// - Padding with '=' is optional, but when present it must close the final
///   group (one or two '=' making the length a multiple of 4) and nothing but
///   whitespace may follow it.
/// - ASCII whitespace (space, tab, CR, LF) is skipped, so line-wrapped
///   (MIME-style) input is accepted.
/// - A lone trailing character (a group of one) cannot encode a byte and is
///   rejected.
///
/// Returns false on any other character or malformed ending; *out is then
/// unspecified. URL-safe base64 ('-' and '_') is not accepted.
bool Base64Decode(std::string_view in, std::string* out);

}  // namespace cortrix
