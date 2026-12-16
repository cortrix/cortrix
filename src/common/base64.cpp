#include "cortrix/common/base64.h"

#include <cstdint>

namespace cortrix {

namespace {

int Base64Value(char ch) {
    if (ch >= 'A' && ch <= 'Z') return ch - 'A';
    if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
    if (ch >= '0' && ch <= '9') return ch - '0' + 52;
    if (ch == '+') return 62;
    if (ch == '/') return 63;
    return -1;
}

bool IsSkippedWhitespace(char ch) {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

}  // namespace

bool Base64Decode(std::string_view in, std::string* out) {
    out->clear();
    out->reserve(in.size() / 4 * 3);
    uint32_t buf = 0;
    int bits = 0;
    size_t sextets = 0;  // data characters seen
    size_t padding = 0;  // '=' characters seen
    for (char ch : in) {
        if (IsSkippedWhitespace(ch)) continue;
        if (ch == '=') {
            ++padding;
            continue;
        }
        if (padding > 0) return false;  // data after padding
        const int v = Base64Value(ch);
        if (v < 0) return false;
        ++sextets;
        buf = (buf << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out->push_back(static_cast<char>((buf >> bits) & 0xFF));
        }
    }
    const size_t tail = sextets % 4;
    if (tail == 1) return false;  // six bits cannot encode a byte
    if (padding > 0) {
        // Padding must exactly complete the last group: "xx==" or "xxx=".
        if (padding > 2 || tail == 0 || tail + padding != 4) return false;
    }
    return true;
}

}  // namespace cortrix
