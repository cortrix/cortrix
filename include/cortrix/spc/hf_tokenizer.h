#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <unordered_map>
#include <utility>
#include "cortrix/common/status.h"

namespace cortrix {

/// Tokenizer compatible with HuggingFace tokenizer.json format.
/// Supports both BPE (GPT-2/XLM-R) and Unigram (SentencePiece/bge-m3) models.
class HfTokenizer {
public:
    struct Encoded {
        std::vector<int64_t> input_ids;
        std::vector<int64_t> attention_mask;
    };

    /// Load tokenizer from HuggingFace tokenizer.json file
    Status Load(const std::string& tokenizer_json_path);

    /// Encode text into token IDs with attention mask.
    /// Adds [CLS] and [SEP] tokens, then pads/truncates to max_length.
    Status Encode(const std::string& text, int max_length, Encoded* output) const;

    /// Encode text into token IDs with attention mask.
    /// Adds [CLS] and [SEP] tokens and truncates to max_length, but does not pad.
    /// Use this for dynamic-shape ONNX inference so `max_length` remains a safety
    /// cap instead of forcing every short text through a max-length tensor.
    Status EncodeNoPad(const std::string& text, int max_length, Encoded* output) const;

    bool loaded() const { return loaded_; }

    /// Apply the tokenizer.json `normalizer` chain (Precompiled / Strip / Replace,
    /// possibly nested in a Sequence) to `text`. Encode() runs this before the
    /// pre-tokenizer; it is public so the normalization can be checked on its own.
    /// Returns `text` unchanged when the file defines no supported normalizer.
    std::string Normalize(const std::string& text) const;

private:
    bool loaded_ = false;

    // --- Normalizer (tokenizer.json "normalizer", applied in order) ---
    struct NormalizerStep {
        enum class Kind { kPrecompiled, kStrip, kReplace };
        Kind kind = Kind::kPrecompiled;
        bool strip_left = false;        // Strip
        bool strip_right = false;       // Strip
        std::string pattern;            // Replace: literal text, or regex source
        bool pattern_is_regex = false;  // Replace
        int min_space_run = 0;          // Replace: >0 when the regex is " {N,}"
        std::string content;            // Replace: replacement text
        // Precompiled: this step's own SentencePiece character map = a darts-clone
        // double-array trie over UTF-8 byte sequences whose leaf values are offsets
        // into a block of NUL-terminated replacement strings.
        std::vector<uint32_t> trie;
        std::string normalized;
    };
    std::vector<NormalizerStep> normalizers_;

    static std::string ApplyPrecompiled(const std::string& text, const NormalizerStep& step);
    /// Checks that every leaf reachable from the trie root points inside the
    /// replacement block at a NUL-terminated string.
    static Status ValidateCharsmap(const std::vector<uint32_t>& trie,
                                   const std::string& normalized);
    static std::string ApplyStrip(const std::string& text, bool left, bool right);
    static std::string ApplyReplace(const std::string& text, const NormalizerStep& step);

    enum class ModelType { kBPE, kUnigram };
    ModelType model_type_ = ModelType::kBPE;

    // --- Common vocab ---
    // For BPE: token_string -> token_id
    // For Unigram: token_string -> token_id (built from vocab array)
    std::unordered_map<std::string, int> vocab_;

    // --- Unigram-specific ---
    // Token scores (log probabilities) for Viterbi decoding. Kept in double, as
    // Hugging Face tokenizers does, so equal-score segmentations break the same way.
    std::unordered_map<std::string, double> vocab_scores_;
    // Score of an unknown-character piece: lowest vocab score minus 10, the
    // penalty SentencePiece and Hugging Face tokenizers use.
    double unk_score_ = -100.0;

    // --- BPE-specific ---
    // BPE merge ranks: (token_a, token_b) -> priority rank (lower = merge first)
    struct PairHash {
        size_t operator()(const std::pair<std::string, std::string>& p) const {
            auto h1 = std::hash<std::string>{}(p.first);
            auto h2 = std::hash<std::string>{}(p.second);
            return h1 ^ (h2 * 2654435761u);
        }
    };
    std::unordered_map<std::pair<std::string, std::string>, int, PairHash> merge_ranks_;

    // Byte-to-Unicode mapping for BPE byte-level encoding
    std::string byte_encoder_[256];

    // --- Special token IDs ---
    int cls_id_ = 0;    // <s>
    int sep_id_ = 2;    // </s>
    int pad_id_ = 1;    // <pad>
    int unk_id_ = 3;    // <unk>

    // --- Metaspace pre-tokenizer config ---
    std::string replacement_ = "\xe2\x96\x81";  // ▁ (U+2581) default for SentencePiece
    bool add_prefix_space_ = true;

    // --- BPE methods ---
    void InitByteEncoder();
    std::string ByteEncode(const std::string& text) const;
    std::vector<std::string> BpePreTokenize(const std::string& text) const;
    std::vector<std::string> BpeWord(const std::string& word) const;

    // --- Unigram methods ---
    /// Unigram pre-tokenize: apply Metaspace replacement
    std::string UnigramPreProcess(const std::string& text) const;
    /// Viterbi decode: find best segmentation for processed text
    std::vector<int> UnigramEncode(const std::string& text) const;
    Status EncodeInternal(const std::string& text,
                          int max_length,
                          bool pad_to_max_length,
                          Encoded* output) const;

    // --- UTF-8 utilities ---
    static std::vector<std::string> Utf8Chars(const std::string& s);
    static std::string Char32ToUtf8(char32_t cp);
    /// Get byte length of a UTF-8 character from its first byte
    static int Utf8CharLen(uint8_t first_byte);
};

}  // namespace cortrix
