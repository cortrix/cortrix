#include <cstdint>
#include "cortrix/spc/hf_tokenizer.h"
#include <nlohmann/json.hpp>
#include <fstream>
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <functional>
#include <regex>
#include <spdlog/spdlog.h>

namespace cortrix {

// --- UTF-8 utilities ---

std::string HfTokenizer::Char32ToUtf8(char32_t cp) {
    std::string r;
    if (cp < 0x80) {
        r += static_cast<char>(cp);
    } else if (cp < 0x800) {
        r += static_cast<char>(0xC0 | (cp >> 6));
        r += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        r += static_cast<char>(0xE0 | (cp >> 12));
        r += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        r += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        r += static_cast<char>(0xF0 | (cp >> 18));
        r += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        r += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        r += static_cast<char>(0x80 | (cp & 0x3F));
    }
    return r;
}

std::vector<std::string> HfTokenizer::Utf8Chars(const std::string& s) {
    std::vector<std::string> chars;
    size_t i = 0;
    while (i < s.size()) {
        int len = Utf8CharLen(static_cast<uint8_t>(s[i]));
        if (i + len > s.size()) len = 1;  // Safety
        chars.push_back(s.substr(i, len));
        i += len;
    }
    return chars;
}

int HfTokenizer::Utf8CharLen(uint8_t first_byte) {
    if (first_byte < 0x80) return 1;
    if (first_byte < 0xC0) return 1;  // continuation byte (shouldn't start here)
    if (first_byte < 0xE0) return 2;
    if (first_byte < 0xF0) return 3;
    return 4;
}

namespace {

// Standard base64 (RFC 4648) decoder for the Precompiled character map. Skips
// whitespace, stops at '='. Returns false on any other character.
bool Base64Decode(const std::string& in, std::string* out) {
    out->clear();
    out->reserve(in.size() / 4 * 3);
    uint32_t buf = 0;
    int bits = 0;
    for (char ch : in) {
        int v;
        if (ch >= 'A' && ch <= 'Z') v = ch - 'A';
        else if (ch >= 'a' && ch <= 'z') v = ch - 'a' + 26;
        else if (ch >= '0' && ch <= '9') v = ch - '0' + 52;
        else if (ch == '+') v = 62;
        else if (ch == '/') v = 63;
        else if (ch == '=') break;
        else if (ch == ' ' || ch == '\n' || ch == '\r' || ch == '\t') continue;
        else return false;
        buf = (buf << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out->push_back(static_cast<char>((buf >> bits) & 0xFF));
        }
    }
    return true;
}

// darts-clone double-array unit layout (as written by SentencePiece's
// normalizer builder and read by its Normalizer and by Hugging Face tokenizers).
inline bool UnitHasLeaf(uint32_t u) { return ((u >> 8) & 1u) == 1u; }
inline uint32_t UnitValue(uint32_t u) { return u & 0x7FFFFFFFu; }
inline uint32_t UnitLabel(uint32_t u) { return u & (0x80000000u | 0xFFu); }
inline uint32_t UnitOffset(uint32_t u) { return (u >> 10) << ((u & (1u << 9)) >> 6); }

// Byte length of the Unicode whitespace character at text[pos], or 0. Covers
// the White_Space property (what Rust's char::is_whitespace and so the Strip
// normalizer use).
size_t WhitespaceLenAt(const std::string& text, size_t pos) {
    const auto b = [&](size_t k) { return static_cast<uint8_t>(text[pos + k]); };
    const size_t left = text.size() - pos;
    const uint8_t c = b(0);
    if (c == ' ' || (c >= 0x09 && c <= 0x0D)) return 1;
    if (left >= 2 && c == 0xC2 && (b(1) == 0x85 || b(1) == 0xA0)) return 2;  // U+0085, U+00A0
    if (left >= 3) {
        const uint8_t c1 = b(1), c2 = b(2);
        if (c == 0xE1 && c1 == 0x9A && c2 == 0x80) return 3;                // U+1680
        if (c == 0xE2 && c1 == 0x80 && (c2 <= 0x8A || c2 == 0xA8 || c2 == 0xA9 || c2 == 0xAF))
            return 3;                                                       // U+2000-200A, 2028, 2029, 202F
        if (c == 0xE2 && c1 == 0x81 && c2 == 0x9F) return 3;                // U+205F
        if (c == 0xE3 && c1 == 0x80 && c2 == 0x80) return 3;                // U+3000
    }
    return 0;
}

// Byte length of the Unicode whitespace character that ends at text[end-1], or 0.
size_t WhitespaceLenBefore(const std::string& text, size_t end) {
    for (size_t len = 1; len <= 3 && len <= end; ++len) {
        if (WhitespaceLenAt(text, end - len) == len) return len;
    }
    return 0;
}

// Parses " {N,}" (the regex Hugging Face tokenizers ship for collapsing space
// runs) and returns N, or 0 when the pattern has another shape.
int ParseSpaceRunRegex(const std::string& re) {
    if (re.size() < 5 || re[0] != ' ' || re[1] != '{' || re.substr(re.size() - 2) != ",}")
        return 0;
    const std::string digits = re.substr(2, re.size() - 4);
    if (digits.empty() || digits.size() > 3) return 0;
    for (char ch : digits) if (ch < '0' || ch > '9') return 0;
    return std::stoi(digits);
}

}  // namespace

// ================================================================
// Normalizer (tokenizer.json "normalizer")
// ================================================================

std::string HfTokenizer::Normalize(const std::string& text) const {
    std::string s = text;
    for (const auto& step : normalizers_) {
        switch (step.kind) {
            case NormalizerStep::Kind::kPrecompiled: s = ApplyPrecompiled(s, step); break;
            case NormalizerStep::Kind::kStrip: s = ApplyStrip(s, step.strip_left, step.strip_right); break;
            case NormalizerStep::Kind::kReplace: s = ApplyReplace(s, step); break;
        }
    }
    return s;
}

std::string HfTokenizer::ApplyPrecompiled(const std::string& text, const NormalizerStep& step) {
    const std::vector<uint32_t>& trie = step.trie;
    const std::string& normalized = step.normalized;
    if (trie.empty()) return text;
    const size_t units = trie.size();
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    const size_t n = text.size();
    while (i < n) {
        // Longest key of the trie that is a prefix of text[i..] (SentencePiece's
        // Normalizer::NormalizePrefix). Keys are whole UTF-8 sequences.
        // Same walk as ValidateCharsmap: the child for byte c of a node whose
        // base is b sits at b ^ c (b itself may lie past the array); a node with
        // a leaf keeps its value at its base.
        size_t match_len = 0;
        uint32_t value = 0;
        size_t base = UnitOffset(trie[0]);
        for (size_t k = i; k < n; ++k) {
            const uint8_t c = static_cast<uint8_t>(text[k]);
            const size_t child = base ^ c;
            if (child >= units) break;
            const uint32_t unit = trie[child];
            if (UnitLabel(unit) != c) break;
            base = child ^ UnitOffset(unit);
            if (UnitHasLeaf(unit)) {
                if (base >= units) break;  // rejected by ValidateCharsmap at load
                match_len = k - i + 1;
                value = UnitValue(trie[base]);
            }
        }
        if (match_len > 0 && value < normalized.size()) {
            const char* p = normalized.data() + value;
            const size_t max_len = normalized.size() - value;
            out.append(p, strnlen(p, max_len));
            i += match_len;
            continue;
        }
        size_t len = static_cast<size_t>(Utf8CharLen(static_cast<uint8_t>(text[i])));
        if (i + len > n) len = 1;
        out.append(text, i, len);
        i += len;
    }
    return out;
}

Status HfTokenizer::ValidateCharsmap(const std::vector<uint32_t>& trie,
                                     const std::string& normalized) {
    // Walk every node reachable from the root exactly as ApplyPrecompiled does
    // (the child for byte c sits at base ^ c when its label is c, even when the
    // base itself lies past the array; a node with a leaf keeps its value at its
    // base) and check each leaf: inside the array, pointing at a NUL-terminated
    // string inside the replacement block.
    // The root only supplies the starting base; its own leaf bit is never read.
    // Any unit reached as a child, unit 0 included, is a node like the others.
    const size_t units = trie.size();
    std::vector<bool> visited(units, false);
    std::vector<size_t> stack;
    const auto push_children = [&](size_t base) {
        for (uint32_t c = 0; c < 256; ++c) {  // every byte the lookup can follow
            const size_t child = base ^ c;
            if (child >= units || visited[child]) continue;
            if (UnitLabel(trie[child]) != c) continue;
            visited[child] = true;
            stack.push_back(child);
        }
    };
    push_children(UnitOffset(trie[0]));
    while (!stack.empty()) {
        const size_t pos = stack.back();
        stack.pop_back();
        const uint32_t unit = trie[pos];
        const size_t base = pos ^ UnitOffset(unit);
        if (UnitHasLeaf(unit)) {
            if (base >= units) {
                return Status::Internal(
                    "tokenizer.json precompiled_charsmap has a leaf outside the trie");
            }
            const uint32_t value = UnitValue(trie[base]);
            if (value >= normalized.size() ||
                std::memchr(normalized.data() + value, '\0', normalized.size() - value) == nullptr) {
                return Status::Internal(
                    "tokenizer.json precompiled_charsmap points outside its replacement strings");
            }
        }
        push_children(base);
    }
    return Status::Ok();
}

std::string HfTokenizer::ApplyStrip(const std::string& text, bool left, bool right) {
    size_t begin = 0;
    size_t end = text.size();
    if (left) {
        while (begin < end) {
            const size_t w = WhitespaceLenAt(text, begin);
            if (w == 0) break;
            begin += w;
        }
    }
    if (right) {
        while (end > begin) {
            const size_t w = WhitespaceLenBefore(text, end);
            if (w == 0) break;
            end -= w;
        }
    }
    return text.substr(begin, end - begin);
}

std::string HfTokenizer::ApplyReplace(const std::string& text, const NormalizerStep& step) {
    if (step.min_space_run > 0) {
        std::string out;
        out.reserve(text.size());
        size_t i = 0;
        while (i < text.size()) {
            if (text[i] != ' ') { out.push_back(text[i++]); continue; }
            size_t j = i;
            while (j < text.size() && text[j] == ' ') ++j;
            if (static_cast<int>(j - i) >= step.min_space_run) out += step.content;
            else out.append(text, i, j - i);
            i = j;
        }
        return out;
    }
    if (step.pattern.empty()) return text;
    if (!step.pattern_is_regex) {
        std::string out;
        size_t pos = 0;
        while (true) {
            const size_t hit = text.find(step.pattern, pos);
            if (hit == std::string::npos) break;
            out.append(text, pos, hit - pos);
            out += step.content;
            pos = hit + step.pattern.size();
        }
        out.append(text, pos, std::string::npos);
        return out;
    }
    try {
        // The replacement is literal text; '$' is special in the ECMAScript format.
        std::string literal;
        for (char ch : step.content) {
            if (ch == '$') literal += "$$";
            else literal.push_back(ch);
        }
        return std::regex_replace(text, std::regex(step.pattern), literal);
    } catch (const std::regex_error&) {
        return text;  // rejected at load time; kept as a no-op for safety
    }
}

// ================================================================
// BPE methods (kept from original implementation)
// ================================================================

void HfTokenizer::InitByteEncoder() {
    // GPT-2 / XLM-RoBERTa byte-to-unicode mapping
    std::vector<int> bs;
    for (int i = 33; i <= 126; i++) bs.push_back(i);
    for (int i = 161; i <= 172; i++) bs.push_back(i);
    for (int i = 174; i <= 255; i++) bs.push_back(i);

    std::vector<int> cs(bs.begin(), bs.end());

    int n = 0;
    for (int b = 0; b < 256; b++) {
        if (std::find(bs.begin(), bs.end(), b) == bs.end()) {
            bs.push_back(b);
            cs.push_back(256 + n);
            n++;
        }
    }

    for (size_t i = 0; i < bs.size(); i++) {
        byte_encoder_[static_cast<uint8_t>(bs[i])] = Char32ToUtf8(static_cast<char32_t>(cs[i]));
    }
}

std::string HfTokenizer::ByteEncode(const std::string& text) const {
    std::string result;
    for (uint8_t c : text) {
        result += byte_encoder_[c];
    }
    return result;
}

std::vector<std::string> HfTokenizer::BpePreTokenize(const std::string& text) const {
    std::string t = text;
    if (!t.empty() && t[0] != ' ') {
        t = " " + t;
    }

    std::vector<std::string> words;
    size_t pos = 0;

    while (pos < t.size()) {
        size_t word_start = pos;
        while (pos < t.size() && (t[pos] == ' ' || t[pos] == '\t' ||
                                   t[pos] == '\n' || t[pos] == '\r')) {
            pos++;
        }
        while (pos < t.size() && t[pos] != ' ' && t[pos] != '\t' &&
               t[pos] != '\n' && t[pos] != '\r') {
            pos++;
        }
        if (pos > word_start) {
            std::string word = t.substr(word_start, pos - word_start);
            words.push_back(ByteEncode(word));
        }
    }
    return words;
}

std::vector<std::string> HfTokenizer::BpeWord(const std::string& word) const {
    auto chars = Utf8Chars(word);
    if (chars.size() <= 1) return chars;

    while (true) {
        int best_rank = INT_MAX;
        std::pair<std::string, std::string> best_pair;
        bool found = false;

        for (size_t i = 0; i + 1 < chars.size(); i++) {
            auto pair = std::make_pair(chars[i], chars[i + 1]);
            auto it = merge_ranks_.find(pair);
            if (it != merge_ranks_.end() && it->second < best_rank) {
                best_rank = it->second;
                best_pair = pair;
                found = true;
            }
        }

        if (!found) break;

        std::string merged = best_pair.first + best_pair.second;
        std::vector<std::string> new_chars;
        size_t i = 0;
        while (i < chars.size()) {
            if (i + 1 < chars.size() &&
                chars[i] == best_pair.first && chars[i + 1] == best_pair.second) {
                new_chars.push_back(merged);
                i += 2;
            } else {
                new_chars.push_back(chars[i]);
                i++;
            }
        }
        chars = std::move(new_chars);
        if (chars.size() <= 1) break;
    }
    return chars;
}

// ================================================================
// Unigram methods (SentencePiece Viterbi)
// ================================================================

std::string HfTokenizer::UnigramPreProcess(const std::string& text) const {
    // Metaspace pre-tokenizer: replace spaces with the replacement (U+2581) and,
    // with add_prefix_space, prepend one unless the text already starts with it
    // (so a leading space does not become two).
    std::string body;
    body.reserve(text.size() + replacement_.size());
    for (char c : text) {
        if (c == ' ') {
            body += replacement_;
        } else {
            body += c;
        }
    }
    if (body.empty()) return body;  // empty input encodes to just <s> </s>
    if (add_prefix_space_ && body.compare(0, replacement_.size(), replacement_) != 0) {
        return replacement_ + body;
    }
    return body;
}

std::vector<int> HfTokenizer::UnigramEncode(const std::string& processed) const {
    // Viterbi algorithm for Unigram tokenization
    // dp[i] = {best_score, best_token_end_pos} for position i
    int n = static_cast<int>(processed.size());
    if (n == 0) return {};

    const double kNegInf = -1e300;

    // best_score[i] = best cumulative log-prob to reach position i
    // best_prev[i] = the start position of the token that ends at i
    std::vector<double> best_score(n + 1, kNegInf);
    std::vector<int> best_prev(n + 1, -1);
    best_score[0] = 0.0;

    // For each position, try all possible tokens starting here
    for (int i = 0; i < n; i++) {
        if (best_score[i] == kNegInf) continue;

        // Try substrings of increasing length from position i
        // Limit max token length to avoid O(n^2) in extreme cases
        int max_token_len = std::min(n - i, 128);  // Most tokens are < 128 bytes
        int char_len = Utf8CharLen(static_cast<uint8_t>(processed[i]));
        bool has_single_char_token = false;

        for (int len = 1; len <= max_token_len; len++) {
            // Only try substrings that end on UTF-8 character boundaries
            int end = i + len;
            if (end <= n) {
                // Check if this ends on a valid UTF-8 boundary
                if (end < n) {
                    uint8_t next_byte = static_cast<uint8_t>(processed[end]);
                    // If next byte is a continuation byte (10xxxxxx), we're mid-character
                    if ((next_byte & 0xC0) == 0x80) continue;
                }

                std::string token = processed.substr(i, len);
                auto it = vocab_scores_.find(token);
                if (it != vocab_scores_.end()) {
                    if (len == char_len) has_single_char_token = true;
                    double new_score = best_score[i] + it->second;
                    if (new_score > best_score[end]) {
                        best_score[end] = new_score;
                        best_prev[end] = i;
                    }
                }
            }
        }

        // Unknown character: only when no vocab token is exactly this one
        // character (as SentencePiece and Hugging Face tokenizers do), scored at
        // the lowest vocab score minus 10.
        if (char_len > n - i) char_len = 1;
        if (!has_single_char_token) {
            double unk_score = best_score[i] + unk_score_;
            if (unk_score > best_score[i + char_len]) {
                best_score[i + char_len] = unk_score;
                best_prev[i + char_len] = i;
            }
        }
    }

    // Backtrack to get token sequence
    std::vector<std::string> tokens;
    int pos = n;
    while (pos > 0) {
        int prev = best_prev[pos];
        if (prev < 0) {
            // Should not happen if UNK fallback works
            break;
        }
        tokens.push_back(processed.substr(prev, pos - prev));
        pos = prev;
    }
    std::reverse(tokens.begin(), tokens.end());

    // Convert to token IDs. Consecutive unknown characters become one <unk>
    // (fuse_unk, the Hugging Face Unigram default).
    std::vector<int> ids;
    ids.reserve(tokens.size());
    bool prev_unknown = false;
    for (const auto& tok : tokens) {
        auto it = vocab_.find(tok);
        if (it != vocab_.end()) {
            ids.push_back(it->second);
            prev_unknown = false;
        } else {
            if (!prev_unknown) ids.push_back(unk_id_);
            prev_unknown = true;
        }
    }
    return ids;
}

// ================================================================
// Loading
// ================================================================

Status HfTokenizer::Load(const std::string& tokenizer_json_path) {
    std::ifstream f(tokenizer_json_path);
    if (!f.is_open()) {
        return Status::NotFound("tokenizer file not found: " + tokenizer_json_path);
    }

    nlohmann::json j;
    try {
        f >> j;
    } catch (const nlohmann::json::exception& e) {
        return Status::Internal("failed to parse tokenizer.json: " + std::string(e.what()));
    }

    if (!j.contains("model")) {
        return Status::Internal("tokenizer.json missing 'model' section");
    }

    auto& model = j["model"];
    std::string model_type = model.value("type", "BPE");

    if (model_type == "Unigram") {
        // ---- Unigram model ----
        model_type_ = ModelType::kUnigram;

        if (!model.contains("vocab") || !model["vocab"].is_array()) {
            return Status::Internal("Unigram tokenizer.json missing model.vocab array");
        }

        // Vocab is array of [token_string, score] pairs
        int id = 0;
        double min_score = 0.0;
        for (const auto& entry : model["vocab"]) {
            if (!entry.is_array() || entry.size() < 2) continue;
            std::string token = entry[0].get<std::string>();
            double score = entry[1].get<double>();
            vocab_[token] = id;
            vocab_scores_[token] = score;
            if (id == 0 || score < min_score) min_score = score;
            id++;
        }
        // kUnkPenalty: 10 below the lowest piece score (SentencePiece and
        // Hugging Face tokenizers).
        unk_score_ = min_score - 10.0;

        spdlog::info("Loaded Unigram tokenizer: {} tokens", vocab_.size());

    } else {
        // ---- BPE model ----
        model_type_ = ModelType::kBPE;
        InitByteEncoder();

        if (!model.contains("vocab") || !model["vocab"].is_object()) {
            return Status::Internal("BPE tokenizer.json missing model.vocab object");
        }

        for (auto& [token, token_id] : model["vocab"].items()) {
            vocab_[token] = token_id.get<int>();
        }

        if (model.contains("merges")) {
            int rank = 0;
            for (const auto& merge : model["merges"]) {
                std::string m = merge.get<std::string>();
                auto space_pos = m.find(' ');
                if (space_pos != std::string::npos) {
                    std::string a = m.substr(0, space_pos);
                    std::string b = m.substr(space_pos + 1);
                    merge_ranks_[std::make_pair(a, b)] = rank++;
                }
            }
        }

        spdlog::info("Loaded BPE tokenizer: {} tokens, {} merges",
                      vocab_.size(), merge_ranks_.size());
    }

    // Load pre-tokenizer config
    if (j.contains("pre_tokenizer")) {
        auto& pt = j["pre_tokenizer"];
        std::string pt_type = pt.value("type", "");
        if (pt_type == "Metaspace") {
            replacement_ = pt.value("replacement", std::string("\xe2\x96\x81"));
            add_prefix_space_ = pt.value("add_prefix_space", true);
        }
    }

    // Load the normalizer chain; EncodeInternal applies it before the
    // pre-tokenizer. Unsupported normalizer types are skipped with a warning;
    // a malformed Precompiled map fails the load instead of silently encoding
    // un-normalized text.
    normalizers_.clear();
    if (j.contains("normalizer") && j["normalizer"].is_object()) {
        std::function<Status(const nlohmann::json&)> add_step =
            [&](const nlohmann::json& node) -> Status {
            const std::string type = node.value("type", "");
            if (type == "Sequence") {
                if (!node.contains("normalizers") || !node["normalizers"].is_array()) {
                    return Status::Internal(
                        "tokenizer.json Sequence normalizer has no 'normalizers' array");
                }
                for (const auto& child : node["normalizers"]) {
                    if (!child.is_object()) continue;
                    Status s = add_step(child);
                    if (!s.ok()) return s;
                }
                return Status::Ok();
            }
            if (type == "Precompiled") {
                const auto it = node.find("precompiled_charsmap");
                if (it == node.end() || it->is_null()) return Status::Ok();  // empty map
                if (!it->is_string()) {
                    return Status::Internal(
                        "tokenizer.json precompiled_charsmap must be a base64 string");
                }
                std::string blob;
                if (!Base64Decode(it->get<std::string>(), &blob) || blob.size() < 4) {
                    return Status::Internal(
                        "tokenizer.json precompiled_charsmap is not valid base64");
                }
                const auto le32 = [&blob](size_t off) {
                    return static_cast<uint32_t>(static_cast<uint8_t>(blob[off])) |
                           (static_cast<uint32_t>(static_cast<uint8_t>(blob[off + 1])) << 8) |
                           (static_cast<uint32_t>(static_cast<uint8_t>(blob[off + 2])) << 16) |
                           (static_cast<uint32_t>(static_cast<uint8_t>(blob[off + 3])) << 24);
                };
                const uint32_t trie_bytes = le32(0);
                if (trie_bytes == 0 || trie_bytes % 4 != 0 ||
                    static_cast<size_t>(trie_bytes) > blob.size() - 4) {
                    return Status::Internal(
                        "tokenizer.json precompiled_charsmap has an invalid trie size");
                }
                NormalizerStep step;
                step.kind = NormalizerStep::Kind::kPrecompiled;
                step.trie.resize(trie_bytes / 4);
                for (size_t k = 0; k < step.trie.size(); ++k) {
                    step.trie[k] = le32(4 + 4 * k);
                }
                step.normalized = blob.substr(4 + trie_bytes);
                Status valid = ValidateCharsmap(step.trie, step.normalized);
                if (!valid.ok()) return valid;
                normalizers_.push_back(std::move(step));
                return Status::Ok();
            }
            if (type == "Strip") {
                NormalizerStep step;
                step.kind = NormalizerStep::Kind::kStrip;
                step.strip_left = node.value("strip_left", false);
                step.strip_right = node.value("strip_right", false);
                normalizers_.push_back(step);
                return Status::Ok();
            }
            if (type == "Replace") {
                NormalizerStep step;
                step.kind = NormalizerStep::Kind::kReplace;
                step.content = node.value("content", std::string());
                const auto pit = node.find("pattern");
                if (pit != node.end() && pit->is_object() && pit->contains("String") &&
                    (*pit)["String"].is_string()) {
                    step.pattern = (*pit)["String"].get<std::string>();
                } else if (pit != node.end() && pit->is_object() && pit->contains("Regex") &&
                           (*pit)["Regex"].is_string()) {
                    step.pattern = (*pit)["Regex"].get<std::string>();
                    step.pattern_is_regex = true;
                    step.min_space_run = ParseSpaceRunRegex(step.pattern);
                    if (step.min_space_run == 0) {
                        try {
                            std::regex probe(step.pattern);
                        } catch (const std::regex_error&) {
                            spdlog::warn("tokenizer.json Replace regex '{}' is not supported "
                                         "and is skipped", step.pattern);
                            return Status::Ok();
                        }
                    }
                } else {
                    return Status::Internal(
                        "tokenizer.json Replace normalizer has no String or Regex pattern");
                }
                normalizers_.push_back(step);
                return Status::Ok();
            }
            spdlog::warn("tokenizer.json normalizer type '{}' is not supported and is skipped",
                         type);
            return Status::Ok();
        };
        Status ns = add_step(j["normalizer"]);
        if (!ns.ok()) return ns;
    }

    // Load special token IDs from added_tokens
    if (j.contains("added_tokens")) {
        for (const auto& tok : j["added_tokens"]) {
            std::string content = tok.value("content", "");
            int id = tok.value("id", -1);
            if (content == "<s>") cls_id_ = id;
            else if (content == "</s>") sep_id_ = id;
            else if (content == "<pad>") pad_id_ = id;
            else if (content == "<unk>") unk_id_ = id;
        }
    }

    loaded_ = true;
    return Status::Ok();
}

// ================================================================
// Encoding
// ================================================================

Status HfTokenizer::Encode(const std::string& text, int max_length, Encoded* output) const {
    return EncodeInternal(text, max_length, /*pad_to_max_length=*/true, output);
}

Status HfTokenizer::EncodeNoPad(const std::string& text,
                                int max_length,
                                Encoded* output) const {
    return EncodeInternal(text, max_length, /*pad_to_max_length=*/false, output);
}

Status HfTokenizer::EncodeInternal(const std::string& text,
                                   int max_length,
                                   bool pad_to_max_length,
                                   Encoded* output) const {
    if (!output) return Status::InvalidArgument("null output pointer");
    if (!loaded_) return Status::Internal("tokenizer not loaded");
    if (max_length < 2) return Status::InvalidArgument("max_length must be >= 2");

    std::vector<int64_t> ids;
    ids.push_back(cls_id_);  // <s>

    // tokenizer.json normalizer (e.g. the SentencePiece character map that folds
    // full-width forms and turns newlines and tabs into spaces) runs first.
    const std::string normalized = Normalize(text);

    if (model_type_ == ModelType::kUnigram) {
        // Unigram encoding
        std::string processed = UnigramPreProcess(normalized);
        auto token_ids = UnigramEncode(processed);
        for (int tid : token_ids) {
            ids.push_back(static_cast<int64_t>(tid));
        }
    } else {
        // BPE encoding
        auto words = BpePreTokenize(normalized);
        for (const auto& word : words) {
            auto bpe_tokens = BpeWord(word);
            for (const auto& tok : bpe_tokens) {
                auto it = vocab_.find(tok);
                if (it != vocab_.end()) {
                    ids.push_back(it->second);
                } else {
                    ids.push_back(unk_id_);
                }
            }
        }
    }

    ids.push_back(sep_id_);  // </s>

    // Truncate if needed (keep CLS at start and SEP at end)
    if (static_cast<int>(ids.size()) > max_length) {
        ids.resize(max_length - 1);
        ids.push_back(sep_id_);
    }

    // Create attention mask
    int real_len = static_cast<int>(ids.size());
    output->input_ids = std::move(ids);
    output->attention_mask.assign(real_len, 1);

    if (pad_to_max_length) {
        while (static_cast<int>(output->input_ids.size()) < max_length) {
            output->input_ids.push_back(pad_id_);
            output->attention_mask.push_back(0);
        }
    }

    return Status::Ok();
}

}  // namespace cortrix
