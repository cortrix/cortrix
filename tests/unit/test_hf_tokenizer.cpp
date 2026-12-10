#include <gtest/gtest.h>
#include "cortrix/spc/hf_tokenizer.h"
#include <fstream>
#include <filesystem>
#include <map>
#include <nlohmann/json.hpp>
#include <utility>
#include <vector>
#include "test_name_util.h"

namespace cortrix {
namespace {

namespace fs = std::filesystem;

// Helper: create a minimal tokenizer.json for testing
std::string CreateMinimalTokenizerJson(const std::string& dir) {
    // Minimal tokenizer.json compatible with HfTokenizer::Load()
    // Uses a tiny vocab and merge set
    nlohmann::json j;

    // Vocab: byte-level tokens + special tokens
    nlohmann::json vocab;
    vocab["<s>"] = 0;
    vocab["<pad>"] = 1;
    vocab["</s>"] = 2;
    vocab["<unk>"] = 3;
    // A few byte-level tokens for "hello"
    // In byte-level BPE, 'h'=104 maps to 'h', 'e'=101 maps to 'e', etc.
    // With prefix space, ' h' -> byte-encoded as '\u0120h' where \u0120 is Ġ (256+32-33=... actually space=32 maps to Ġ)
    // Simplified: just add individual character tokens
    vocab["Ġ"] = 4;  // space byte in GPT-2 byte encoding
    vocab["h"] = 5;
    vocab["e"] = 6;
    vocab["l"] = 7;
    vocab["o"] = 8;
    vocab["Ġh"] = 9;
    vocab["Ġhe"] = 10;
    vocab["ll"] = 11;
    vocab["llo"] = 12;

    nlohmann::json model;
    model["type"] = "BPE";
    model["vocab"] = vocab;

    // Merges
    nlohmann::json merges = nlohmann::json::array();
    merges.push_back("Ġ h");    // rank 0: Ġ + h -> Ġh
    merges.push_back("l l");     // rank 1: l + l -> ll
    merges.push_back("Ġh e");   // rank 2: Ġh + e -> Ġhe
    merges.push_back("ll o");    // rank 3: ll + o -> llo
    model["merges"] = merges;

    j["model"] = model;

    // Added tokens (special tokens)
    nlohmann::json added_tokens = nlohmann::json::array();
    added_tokens.push_back({{"id", 0}, {"content", "<s>"}, {"special", true}});
    added_tokens.push_back({{"id", 1}, {"content", "<pad>"}, {"special", true}});
    added_tokens.push_back({{"id", 2}, {"content", "</s>"}, {"special", true}});
    added_tokens.push_back({{"id", 3}, {"content", "<unk>"}, {"special", true}});
    j["added_tokens"] = added_tokens;

    std::string path = dir + "/tokenizer.json";
    std::ofstream f(path);
    f << j.dump(2);
    f.close();
    return path;
}

class HfTokenizerTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Unique per test: parallel ctest processes must not share this dir
        // (a sibling's TearDown/remove_all would yank files mid-test).
        test_dir_ = fs::temp_directory_path() /
                    (std::string("cortrix_tokenizer_test_") +
                     cortrix::test::SanitizedTestName());
        fs::create_directories(test_dir_);
    }
    void TearDown() override {
        fs::remove_all(test_dir_);
    }
    fs::path test_dir_;
};

// ============================================================
// Load tests
// ============================================================

TEST_F(HfTokenizerTest, Load_FileNotFound) {
    HfTokenizer tok;
    Status s = tok.Load("/nonexistent/tokenizer.json");
    EXPECT_FALSE(s.ok());
    EXPECT_EQ(s.code(), StatusCode::kNotFound);
}

TEST_F(HfTokenizerTest, Load_InvalidJson) {
    std::string path = (test_dir_ / "tokenizer.json").string();
    std::ofstream f(path);
    f << "not json content{{{";
    f.close();

    HfTokenizer tok;
    Status s = tok.Load(path);
    EXPECT_FALSE(s.ok());
    EXPECT_EQ(s.code(), StatusCode::kInternal);
}

TEST_F(HfTokenizerTest, Load_MissingVocab) {
    std::string path = (test_dir_ / "tokenizer.json").string();
    nlohmann::json j;
    j["model"] = {{"type", "BPE"}};
    std::ofstream f(path);
    f << j.dump();
    f.close();

    HfTokenizer tok;
    Status s = tok.Load(path);
    EXPECT_FALSE(s.ok());
}

TEST_F(HfTokenizerTest, Load_Success) {
    std::string path = CreateMinimalTokenizerJson(test_dir_.string());

    HfTokenizer tok;
    Status s = tok.Load(path);
    EXPECT_TRUE(s.ok()) << s.message();
}

// ============================================================
// Encode tests
// ============================================================

TEST_F(HfTokenizerTest, Encode_NotLoaded) {
    HfTokenizer tok;
    HfTokenizer::Encoded enc;
    Status s = tok.Encode("hello", 512, &enc);
    EXPECT_FALSE(s.ok());
    EXPECT_EQ(s.code(), StatusCode::kInternal);
}

TEST_F(HfTokenizerTest, Encode_NullOutput) {
    HfTokenizer tok;
    Status s = tok.Encode("hello", 512, nullptr);
    EXPECT_FALSE(s.ok());
    EXPECT_EQ(s.code(), StatusCode::kInvalidArgument);
}

TEST_F(HfTokenizerTest, Encode_RejectsMaxLengthBelowSpecialTokenFloor) {
    std::string path = CreateMinimalTokenizerJson(test_dir_.string());

    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());

    HfTokenizer::Encoded enc;
    Status s = tok.Encode("hello", 1, &enc);
    EXPECT_FALSE(s.ok());
    EXPECT_EQ(s.code(), StatusCode::kInvalidArgument);

    s = tok.EncodeNoPad("hello", 1, &enc);
    EXPECT_FALSE(s.ok());
    EXPECT_EQ(s.code(), StatusCode::kInvalidArgument);
}

TEST_F(HfTokenizerTest, Encode_BasicOutput) {
    std::string path = CreateMinimalTokenizerJson(test_dir_.string());

    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());

    HfTokenizer::Encoded enc;
    Status s = tok.Encode("hello", 32, &enc);
    ASSERT_TRUE(s.ok()) << s.message();

    // Should have CLS at start, SEP near end, padded to max_length
    EXPECT_EQ(static_cast<int>(enc.input_ids.size()), 32);
    EXPECT_EQ(static_cast<int>(enc.attention_mask.size()), 32);

    // First token should be CLS (<s> = 0)
    EXPECT_EQ(enc.input_ids[0], 0);

    // Attention mask: real tokens have 1, padding has 0
    EXPECT_EQ(enc.attention_mask[0], 1);  // CLS
    // Last positions should be padding (0)
    EXPECT_EQ(enc.attention_mask[31], 0);
}

TEST_F(HfTokenizerTest, EncodeNoPad_DoesNotPadShortBpeText) {
    std::string path = CreateMinimalTokenizerJson(test_dir_.string());

    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());

    HfTokenizer::Encoded enc;
    Status s = tok.EncodeNoPad("hello", 32, &enc);
    ASSERT_TRUE(s.ok()) << s.message();

    EXPECT_LT(static_cast<int>(enc.input_ids.size()), 32);
    EXPECT_EQ(enc.attention_mask.size(), enc.input_ids.size());
    EXPECT_EQ(enc.input_ids.front(), 0);
    EXPECT_EQ(enc.input_ids.back(), 2);
    for (auto m : enc.attention_mask) {
        EXPECT_EQ(m, 1);
    }
}

TEST_F(HfTokenizerTest, Encode_EmptyText) {
    std::string path = CreateMinimalTokenizerJson(test_dir_.string());

    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());

    HfTokenizer::Encoded enc;
    Status s = tok.Encode("", 16, &enc);
    ASSERT_TRUE(s.ok()) << s.message();

    // Should at least have CLS + SEP
    EXPECT_EQ(static_cast<int>(enc.input_ids.size()), 16);
    EXPECT_EQ(enc.input_ids[0], 0);  // CLS

    // Find SEP
    bool has_sep = false;
    for (auto id : enc.input_ids) {
        if (id == 2) { has_sep = true; break; }
    }
    EXPECT_TRUE(has_sep);
}

TEST_F(HfTokenizerTest, Encode_Truncation) {
    std::string path = CreateMinimalTokenizerJson(test_dir_.string());

    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());

    // Very short max_length should still work
    HfTokenizer::Encoded enc;
    Status s = tok.Encode("hello", 4, &enc);
    ASSERT_TRUE(s.ok()) << s.message();

    EXPECT_EQ(static_cast<int>(enc.input_ids.size()), 4);
    // First token = CLS
    EXPECT_EQ(enc.input_ids[0], 0);
    // Last real token should be SEP
    EXPECT_EQ(enc.input_ids[3], 2);
}

TEST_F(HfTokenizerTest, Encode_AttentionMaskCorrect) {
    std::string path = CreateMinimalTokenizerJson(test_dir_.string());

    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());

    HfTokenizer::Encoded enc;
    ASSERT_TRUE(tok.Encode("hello", 32, &enc).ok());

    // Count real tokens (attention_mask == 1)
    int real_count = 0;
    for (auto m : enc.attention_mask) {
        if (m == 1) real_count++;
    }
    EXPECT_GT(real_count, 0);
    EXPECT_LE(real_count, 32);

    // Padding tokens should have attention_mask == 0
    int pad_count = 0;
    for (auto m : enc.attention_mask) {
        if (m == 0) pad_count++;
    }
    EXPECT_EQ(real_count + pad_count, 32);
}

// ============================================================
// Unigram (SentencePiece / bge-m3) model path
// ============================================================

// Build a minimal Unigram tokenizer.json: a [token,score] vocab array, a
// Metaspace pre_tokenizer, and the 4 XLM-R special tokens via added_tokens.
std::string CreateMinimalUnigramJson(const std::string& dir,
                                     bool with_metaspace = true,
                                     bool add_prefix_space = true) {
    nlohmann::json model;
    model["type"] = "Unigram";
    // vocab is an array of [token_string, score] pairs (id = array index).
    nlohmann::json vocab = nlohmann::json::array();
    vocab.push_back({"<s>", 0.0});      // id 0
    vocab.push_back({"<pad>", 0.0});    // id 1
    vocab.push_back({"</s>", 0.0});     // id 2
    vocab.push_back({"<unk>", 0.0});    // id 3
    // The metaspace replacement is U+2581 (a 3-byte UTF-8 char), bytes e2 96 81.
    vocab.push_back({"\xe2\x96\x81he", -1.0});   // id 4: "U+2581he"
    vocab.push_back({"llo", -2.0});               // id 5
    vocab.push_back({"\xe2\x96\x81", -5.0});     // id 6: bare "U+2581"
    vocab.push_back({"h", -8.0});                 // id 7
    vocab.push_back({"e", -8.0});                 // id 8
    vocab.push_back({"l", -8.0});                 // id 9
    vocab.push_back({"o", -8.0});                 // id 10
    model["vocab"] = vocab;

    nlohmann::json j;
    j["model"] = model;

    if (with_metaspace) {
        nlohmann::json pt;
        pt["type"] = "Metaspace";
        pt["replacement"] = "\xe2\x96\x81";
        pt["add_prefix_space"] = add_prefix_space;
        j["pre_tokenizer"] = pt;
    }

    nlohmann::json added = nlohmann::json::array();
    added.push_back({{"id", 0}, {"content", "<s>"}});
    added.push_back({{"id", 1}, {"content", "<pad>"}});
    added.push_back({{"id", 2}, {"content", "</s>"}});
    added.push_back({{"id", 3}, {"content", "<unk>"}});
    j["added_tokens"] = added;

    std::string path = dir + "/tokenizer.json";
    std::ofstream f(path);
    f << j.dump(2);
    f.close();
    return path;
}

TEST_F(HfTokenizerTest, Load_UnigramSuccess) {
    std::string path = CreateMinimalUnigramJson(test_dir_.string());
    HfTokenizer tok;
    Status s = tok.Load(path);
    EXPECT_TRUE(s.ok()) << s.message();
    EXPECT_TRUE(tok.loaded());
}

TEST_F(HfTokenizerTest, Load_UnigramMissingVocabArray) {
    // model.type=Unigram but vocab is an object (not the required array) -> error.
    std::string path = (test_dir_ / "tokenizer.json").string();
    nlohmann::json j;
    j["model"] = {{"type", "Unigram"}, {"vocab", {{"a", 1}}}};
    std::ofstream f(path);
    f << j.dump();
    f.close();

    HfTokenizer tok;
    Status s = tok.Load(path);
    EXPECT_FALSE(s.ok());
    EXPECT_EQ(s.code(), StatusCode::kInternal);
}

TEST_F(HfTokenizerTest, Load_UnigramSkipsMalformedVocabEntries) {
    // Vocab entries that are not [token, score] pairs are skipped (the `continue`
    // branch) without failing the load.
    std::string path = (test_dir_ / "tokenizer.json").string();
    nlohmann::json vocab = nlohmann::json::array();
    vocab.push_back({"<s>", 0.0});
    vocab.push_back("not_an_array");       // skipped (not array)
    vocab.push_back({"only_one_element"}); // skipped (size < 2)
    vocab.push_back({"valid", -1.0});      // kept
    nlohmann::json j;
    j["model"] = {{"type", "Unigram"}, {"vocab", vocab}};
    std::ofstream f(path);
    f << j.dump();
    f.close();

    HfTokenizer tok;
    Status s = tok.Load(path);
    EXPECT_TRUE(s.ok()) << s.message();
}

TEST_F(HfTokenizerTest, Encode_UnigramViterbiSegmentation) {
    std::string path = CreateMinimalUnigramJson(test_dir_.string());
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());

    // "hello" -> metaspace prefix -> "U+2581hello"; Viterbi prefers "U+2581he" + "llo"
    // (scores -1 + -2 = -3) over single chars (much heavier penalty).
    HfTokenizer::Encoded enc;
    Status s = tok.Encode("hello", 32, &enc);
    ASSERT_TRUE(s.ok()) << s.message();
    EXPECT_EQ(static_cast<int>(enc.input_ids.size()), 32);
    EXPECT_EQ(enc.input_ids[0], 0);   // <s>
    // The two best tokens "U+2581he"(id4) and "llo"(id5) should both appear.
    bool has_he = false, has_llo = false;
    for (auto id : enc.input_ids) {
        if (id == 4) has_he = true;
        if (id == 5) has_llo = true;
    }
    EXPECT_TRUE(has_he);
    EXPECT_TRUE(has_llo);
}

TEST_F(HfTokenizerTest, EncodeNoPad_DoesNotPadShortUnigramText) {
    std::string path = CreateMinimalUnigramJson(test_dir_.string());
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());

    HfTokenizer::Encoded enc;
    ASSERT_TRUE(tok.EncodeNoPad("hello", 32, &enc).ok());

    EXPECT_LT(static_cast<int>(enc.input_ids.size()), 32);
    EXPECT_EQ(enc.attention_mask.size(), enc.input_ids.size());
    EXPECT_EQ(enc.input_ids.front(), 0);
    EXPECT_EQ(enc.input_ids.back(), 2);
    for (auto m : enc.attention_mask) {
        EXPECT_EQ(m, 1);
    }
}

TEST_F(HfTokenizerTest, Encode_UnigramEmptyText) {
    // Empty text gets no metaspace prefix (as in Hugging Face tokenizers): just
    // CLS + SEP, then padding.
    std::string path = CreateMinimalUnigramJson(test_dir_.string());
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());

    HfTokenizer::Encoded enc;
    ASSERT_TRUE(tok.Encode("", 8, &enc).ok());
    EXPECT_EQ(enc.input_ids[0], 0);  // <s>
    EXPECT_EQ(enc.input_ids[1], 2);  // </s>
    EXPECT_EQ(enc.attention_mask[2], 0);
}

TEST_F(HfTokenizerTest, Encode_UnigramUnkFallback) {
    // A character with no matching vocab token forces the UNK single-char
    // fallback branch in UnigramEncode (heavy penalty, but keeps the path total).
    std::string path = CreateMinimalUnigramJson(test_dir_.string());
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());

    HfTokenizer::Encoded enc;
    // 'z' / 'x' / 'q' are not in the tiny vocab -> UNK id 3.
    ASSERT_TRUE(tok.Encode("zxq", 16, &enc).ok());
    bool has_unk = false;
    for (auto id : enc.input_ids) if (id == 3) has_unk = true;
    EXPECT_TRUE(has_unk);
}

TEST_F(HfTokenizerTest, Encode_UnigramNoMetaspaceNoPrefix) {
    // pre_tokenizer absent -> defaults kept; add_prefix_space=false variant exercises
    // the UnigramPreProcess branch that does NOT prepend the replacement.
    std::string path = CreateMinimalUnigramJson(test_dir_.string(),
                                                /*with_metaspace=*/true,
                                                /*add_prefix_space=*/false);
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());
    HfTokenizer::Encoded enc;
    ASSERT_TRUE(tok.Encode("hello", 16, &enc).ok());
    EXPECT_EQ(enc.input_ids[0], 0);
}

// ============================================================
// Multi-byte UTF-8 + pre_tokenizer + special-token parsing
// ============================================================

TEST_F(HfTokenizerTest, Encode_MultiByteUtf8Input) {
    // A 2-byte, a 3-byte and a 4-byte UTF-8 code point drive the Utf8Chars /
    // Utf8CharLen / Char32ToUtf8 multi-byte branches via the BPE byte encoder.
    std::string path = CreateMinimalTokenizerJson(test_dir_.string());
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());

    HfTokenizer::Encoded enc;
    // U+00E9 (2-byte) + U+4E2D (3-byte) + U+1F600 (4-byte), written as raw bytes
    // so the source stays ASCII-only; unknown tokens map to <unk>.
    Status s = tok.Encode("\xc3\xa9\xe4\xb8\xad\xf0\x9f\x98\x80", 32, &enc);
    ASSERT_TRUE(s.ok()) << s.message();
    EXPECT_EQ(enc.input_ids[0], 0);  // <s>
    EXPECT_EQ(static_cast<int>(enc.input_ids.size()), 32);
}

TEST_F(HfTokenizerTest, Load_AddedTokensSetSpecialIds) {
    // added_tokens with non-default ids must update cls/sep/pad/unk so Encode uses
    // them (exercises each `content ==` branch in the added_tokens loop).
    std::string path = (test_dir_ / "tokenizer.json").string();
    nlohmann::json vocab;
    vocab["<s>"] = 10;
    vocab["</s>"] = 11;
    vocab["<pad>"] = 12;
    vocab["<unk>"] = 13;
    vocab["a"] = 14;
    nlohmann::json j;
    j["model"] = {{"type", "BPE"}, {"vocab", vocab}};
    nlohmann::json added = nlohmann::json::array();
    added.push_back({{"id", 10}, {"content", "<s>"}});
    added.push_back({{"id", 11}, {"content", "</s>"}});
    added.push_back({{"id", 12}, {"content", "<pad>"}});
    added.push_back({{"id", 13}, {"content", "<unk>"}});
    added.push_back({{"id", 99}, {"content", "<other>"}});  // none of the 4 -> no-op
    j["added_tokens"] = added;
    std::ofstream f(path);
    f << j.dump();
    f.close();

    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());
    HfTokenizer::Encoded enc;
    ASSERT_TRUE(tok.Encode("a", 8, &enc).ok());
    EXPECT_EQ(enc.input_ids[0], 10);                       // remapped <s>
    EXPECT_EQ(enc.input_ids[enc.input_ids.size() == 8 ? 7 : 0], 12);  // padded with <pad>=12
}

TEST_F(HfTokenizerTest, Load_BpeWithoutMerges) {
    // A BPE model.vocab present but NO "merges" key -> the merges loop is skipped;
    // every char encodes to its own token (or <unk>). Exercises the no-merges path.
    std::string path = (test_dir_ / "tokenizer.json").string();
    nlohmann::json vocab;
    vocab["<s>"] = 0; vocab["<pad>"] = 1; vocab["</s>"] = 2; vocab["<unk>"] = 3;
    vocab["a"] = 4;
    nlohmann::json j;
    j["model"] = {{"type", "BPE"}, {"vocab", vocab}};  // no merges
    std::ofstream f(path);
    f << j.dump();
    f.close();

    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());
    HfTokenizer::Encoded enc;
    EXPECT_TRUE(tok.Encode("a", 8, &enc).ok());
}

TEST_F(HfTokenizerTest, Encode_BpeMergesActuallyTrigger) {
    // The minimal fixture's merges (Gspace+h, l+l, Gspaceh+e, ll+o) drive BpeWord's
    // best-pair search + the merge-application loop (found==true repeatedly).
    std::string path = CreateMinimalTokenizerJson(test_dir_.string());
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());

    HfTokenizer::Encoded enc;
    ASSERT_TRUE(tok.Encode("hello", 32, &enc).ok());
    // "Gspacehe" (id 10) and/or "llo" (id 12) should result from merges.
    bool merged = false;
    for (auto id : enc.input_ids) {
        if (id == 10 || id == 12 || id == 9 || id == 11) merged = true;
    }
    EXPECT_TRUE(merged);
}

TEST_F(HfTokenizerTest, Encode_MissingModelSection) {
    // JSON with no "model" section -> Internal error (the early model-missing guard).
    std::string path = (test_dir_ / "tokenizer.json").string();
    std::ofstream f(path);
    f << R"({"version":"1.0"})";
    f.close();

    HfTokenizer tok;
    Status s = tok.Load(path);
    EXPECT_FALSE(s.ok());
    EXPECT_EQ(s.code(), StatusCode::kInternal);
}

// ============================================================
// BPE merge priority and truncation / max_length branches
// ============================================================

// BPE merge priority: when two adjacent pairs can both merge, the lower-rank
// merge is applied first (the best_rank comparison + the re-scan loop). Fixture
// gives "l l" rank 0 and "h e" rank 5, so for "hello" the "ll" merge wins the
// first round; the loop then continues until no pair matches.
TEST_F(HfTokenizerTest, Encode_BpeMergePriorityLowestRankFirst) {
    std::string path = (test_dir_ / "tokenizer.json").string();
    nlohmann::json vocab;
    vocab["<s>"] = 0; vocab["<pad>"] = 1; vocab["</s>"] = 2; vocab["<unk>"] = 3;
    vocab["h"] = 4; vocab["e"] = 5; vocab["l"] = 6; vocab["o"] = 7;
    vocab["ll"] = 8;     // result of the rank-0 merge
    vocab["he"] = 9;     // result of the rank-5 merge
    vocab["llo"] = 10;   // result of a later merge
    nlohmann::json merges = nlohmann::json::array();
    merges.push_back("l l");   // rank 0 (highest priority)
    merges.push_back("ll o");  // rank 1
    merges.push_back("h e");   // rank 2
    nlohmann::json j;
    j["model"] = {{"type", "BPE"}, {"vocab", vocab}, {"merges", merges}};
    std::ofstream f(path);
    f << j.dump();
    f.close();

    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());
    HfTokenizer::Encoded enc;
    ASSERT_TRUE(tok.Encode("hello", 32, &enc).ok());
    // "llo" (id 10, via ll then ll+o) should appear if the priority + re-scan ran.
    bool has_llo = false;
    for (auto id : enc.input_ids) if (id == 10) has_llo = true;
    EXPECT_TRUE(has_llo);
}

// Truncation arm: a Unigram input that produces more tokens than max_length forces
// the `ids.size() > max_length` true branch (CLS kept, last slot replaced by SEP).
TEST_F(HfTokenizerTest, Encode_TruncationArmUnigram) {
    std::string path = CreateMinimalUnigramJson(test_dir_.string());
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());

    // Long input -> many single-char/UNK tokens; max_length=5 forces truncation.
    HfTokenizer::Encoded enc;
    ASSERT_TRUE(tok.Encode("hellohellohello", 5, &enc).ok());
    EXPECT_EQ(static_cast<int>(enc.input_ids.size()), 5);
    EXPECT_EQ(enc.input_ids[0], 0);        // CLS preserved
    EXPECT_EQ(enc.input_ids[4], 2);        // last slot forced to SEP after truncation
}

// No-truncation, no-padding boundary: an input whose token count exactly fills
// max_length exercises the truncation-false + padding-false arms together.
TEST_F(HfTokenizerTest, Encode_ExactFitNoPadNoTruncate) {
    std::string path = CreateMinimalTokenizerJson(test_dir_.string());
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());

    // Find the natural length first, then request exactly that as max_length.
    HfTokenizer::Encoded big;
    ASSERT_TRUE(tok.Encode("hello", 64, &big).ok());
    int natural = 0;
    for (auto m : big.attention_mask) if (m == 1) natural += 1;

    HfTokenizer::Encoded exact;
    ASSERT_TRUE(tok.Encode("hello", natural, &exact).ok());
    EXPECT_EQ(static_cast<int>(exact.input_ids.size()), natural);
    // Every slot is a real token (no padding), and the last is SEP.
    for (auto m : exact.attention_mask) EXPECT_EQ(m, 1);
    EXPECT_EQ(exact.input_ids.back(), 2);
}

// ============================================================
// Normalizer (tokenizer.json "normalizer") and unknown characters
// ============================================================

std::string Base64Encode(const std::string& in) {
    static const char* kAlphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const uint32_t v = (static_cast<uint8_t>(in[i]) << 16) |
                           (static_cast<uint8_t>(in[i + 1]) << 8) |
                           static_cast<uint8_t>(in[i + 2]);
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += kAlphabet[(v >> 6) & 63];
        out += kAlphabet[v & 63];
    }
    if (i + 1 == in.size()) {
        const uint32_t v = static_cast<uint8_t>(in[i]) << 16;
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += "==";
    } else if (i + 2 == in.size()) {
        const uint32_t v = (static_cast<uint8_t>(in[i]) << 16) |
                           (static_cast<uint8_t>(in[i + 1]) << 8);
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += kAlphabet[(v >> 6) & 63];
        out += '=';
    }
    return out;
}

// Builds a SentencePiece "Precompiled" character map for key -> replacement
// pairs: a darts-clone double array over the UTF-8 bytes of each key, whose
// leaf values are offsets into a block of NUL-terminated replacements, with
// the array size in bytes in front, base64-encoded. Each trie node's children
// get their own 256-unit block, which keeps the builder simple.
std::string BuildCharsmapBlob(
    const std::vector<std::pair<std::string, std::string>>& pairs) {
    struct Node {
        std::map<uint8_t, int> kids;
        int value = -1;
    };
    std::vector<Node> nodes(1);
    std::string normalized;
    for (const auto& [key, rep] : pairs) {
        int cur = 0;
        for (unsigned char c : key) {
            auto it = nodes[cur].kids.find(c);
            if (it == nodes[cur].kids.end()) {
                nodes.push_back(Node{});
                const int id = static_cast<int>(nodes.size()) - 1;
                nodes[cur].kids[c] = id;
                cur = id;
            } else {
                cur = it->second;
            }
        }
        nodes[cur].value = static_cast<int>(normalized.size());
        normalized += rep;
        normalized.push_back('\0');
    }
    std::vector<uint32_t> units(256, 0);
    std::vector<uint32_t> pos(nodes.size(), 0);
    uint32_t next_block = 256;
    std::vector<int> queue{0};
    for (size_t qi = 0; qi < queue.size(); ++qi) {
        const int n = queue[qi];
        const bool terminal = nodes[n].value >= 0;
        if (nodes[n].kids.empty() && !terminal) continue;
        const uint32_t base = next_block;
        next_block += 256;
        units.resize(next_block, 0);
        const uint32_t p = pos[n];
        units[p] |= (p ^ base) << 10;  // offset; small enough for the short form
        if (terminal) {
            units[p] |= 1u << 8;  // has_leaf
            units[base] = static_cast<uint32_t>(nodes[n].value) | 0x80000000u;
        }
        for (const auto& [label, child] : nodes[n].kids) {
            const uint32_t q = base ^ label;
            units[q] = label;
            pos[child] = q;
            queue.push_back(child);
        }
    }
    std::string blob;
    const auto put32 = [&blob](uint32_t v) {
        for (int k = 0; k < 4; ++k) blob.push_back(static_cast<char>((v >> (8 * k)) & 0xFF));
    };
    put32(static_cast<uint32_t>(units.size() * 4));
    for (uint32_t u : units) put32(u);
    blob += normalized;
    return blob;
}

std::string BuildCharsmapBase64(
    const std::vector<std::pair<std::string, std::string>>& pairs) {
    return Base64Encode(BuildCharsmapBlob(pairs));
}

// The minimal Unigram fixture plus extra vocab pieces and a normalizer node.
std::string CreateUnigramJsonWithNormalizer(
    const std::string& dir, const nlohmann::json& normalizer,
    const std::vector<std::pair<std::string, double>>& extra_vocab = {}) {
    const std::string path = CreateMinimalUnigramJson(dir);
    nlohmann::json j;
    {
        std::ifstream in(path);
        in >> j;
    }
    for (const auto& [piece, score] : extra_vocab) {
        j["model"]["vocab"].push_back({piece, score});
    }
    j["normalizer"] = normalizer;
    std::ofstream out(path);
    out << j.dump(2);
    return path;
}

nlohmann::json PrecompiledNode(
    const std::vector<std::pair<std::string, std::string>>& pairs) {
    return {{"type", "Precompiled"}, {"precompiled_charsmap", BuildCharsmapBase64(pairs)}};
}

TEST_F(HfTokenizerTest, Normalize_NoNormalizerLeavesTextUnchanged) {
    std::string path = CreateMinimalUnigramJson(test_dir_.string());
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());
    EXPECT_EQ(tok.Normalize("a\tb\n"), "a\tb\n");
}

TEST_F(HfTokenizerTest, Normalize_PrecompiledMapsFullWidthFormsAndWhitespace) {
    // FULLWIDTH COMMA -> ",", FULLWIDTH DIGIT ONE -> "1", newline and tab -> space,
    // as in the SentencePiece map the bundled models ship.
    std::string path = CreateUnigramJsonWithNormalizer(
        test_dir_.string(),
        PrecompiledNode({{"\xef\xbc\x8c", ","}, {"\xef\xbc\x91", "1"}, {"\n", " "}, {"\t", " "}}));
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());
    EXPECT_EQ(tok.Normalize("x\xef\xbc\x91\xef\xbc\x8c\xef\xbc\x91\ny\tz"), "x1,1 y z");
    // A character without an entry (U+4E2D) passes through unchanged.
    EXPECT_EQ(tok.Normalize("\xe4\xb8\xad\xef\xbc\x8c"), "\xe4\xb8\xad,");
}

TEST_F(HfTokenizerTest, Normalize_PrecompiledTakesTheLongestKey) {
    std::string path = CreateUnigramJsonWithNormalizer(
        test_dir_.string(), PrecompiledNode({{"ab", "X"}, {"abc", "Y"}}));
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());
    EXPECT_EQ(tok.Normalize("abcab"), "YX");
    EXPECT_EQ(tok.Normalize("abd"), "Xd");
    EXPECT_EQ(tok.Normalize("a"), "a");
}

TEST_F(HfTokenizerTest, Normalize_SequenceAppliesStripThenReplace) {
    // The reranker's chain: strip trailing whitespace, then turn runs of two or
    // more spaces into U+2581.
    nlohmann::json seq = {
        {"type", "Sequence"},
        {"normalizers",
         {{{"type", "Strip"}, {"strip_left", false}, {"strip_right", true}},
          {{"type", "Replace"}, {"pattern", {{"Regex", " {2,}"}}}, {"content", "\xe2\x96\x81"}}}}};
    std::string path = CreateUnigramJsonWithNormalizer(test_dir_.string(), seq);
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());
    EXPECT_EQ(tok.Normalize("  two  spaces \t"), "\xe2\x96\x81two\xe2\x96\x81spaces");
    EXPECT_EQ(tok.Normalize("one two"), "one two");  // a single space is left alone
}

TEST_F(HfTokenizerTest, Normalize_ReplaceWithLiteralString) {
    nlohmann::json rep = {{"type", "Replace"}, {"pattern", {{"String", "--"}}}, {"content", "-"}};
    std::string path = CreateUnigramJsonWithNormalizer(test_dir_.string(), rep);
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());
    EXPECT_EQ(tok.Normalize("a----b"), "a--b");
}

TEST_F(HfTokenizerTest, Load_RejectsMalformedPrecompiledCharsmap) {
    {
        std::string path = CreateUnigramJsonWithNormalizer(
            test_dir_.string(), {{"type", "Precompiled"}, {"precompiled_charsmap", "!!not base64"}});
        HfTokenizer tok;
        EXPECT_FALSE(tok.Load(path).ok());
    }
    {
        // Claims an 8-byte trie but carries none.
        const std::string blob("\x08\x00\x00\x00", 4);
        std::string path = CreateUnigramJsonWithNormalizer(
            test_dir_.string(),
            {{"type", "Precompiled"}, {"precompiled_charsmap", Base64Encode(blob)}});
        HfTokenizer tok;
        EXPECT_FALSE(tok.Load(path).ok());
    }
}

TEST_F(HfTokenizerTest, Normalize_SequentialPrecompiledStepsCompose) {
    // Each Precompiled step keeps its own map: A -> B, then B -> C.
    nlohmann::json seq = {{"type", "Sequence"},
                          {"normalizers", {PrecompiledNode({{"A", "B"}}),
                                           PrecompiledNode({{"B", "C"}})}}};
    std::string path = CreateUnigramJsonWithNormalizer(test_dir_.string(), seq);
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());
    EXPECT_EQ(tok.Normalize("AB"), "CC");
    EXPECT_EQ(tok.Normalize("xAy"), "xCy");
}

TEST_F(HfTokenizerTest, Normalize_NestedSequencePrecompiledStepsCompose) {
    nlohmann::json inner = {{"type", "Sequence"}, {"normalizers", {PrecompiledNode({{"A", "B"}})}}};
    nlohmann::json seq = {{"type", "Sequence"},
                          {"normalizers", {inner, PrecompiledNode({{"B", "C"}})}}};
    std::string path = CreateUnigramJsonWithNormalizer(test_dir_.string(), seq);
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());
    EXPECT_EQ(tok.Normalize("A"), "C");
}

TEST_F(HfTokenizerTest, Load_RejectsCharsmapWithoutItsReplacementStrings) {
    const std::string blob = BuildCharsmapBlob({{"\xef\xbc\x8c", ","}, {"\xef\xbc\x91", "1"}});
    uint32_t trie_bytes = 0;
    for (int k = 3; k >= 0; --k) trie_bytes = (trie_bytes << 8) | static_cast<uint8_t>(blob[k]);
    {
        // The trie is intact but the replacement block is gone.
        const std::string cut = blob.substr(0, 4 + trie_bytes);
        std::string path = CreateUnigramJsonWithNormalizer(
            test_dir_.string(), {{"type", "Precompiled"}, {"precompiled_charsmap", Base64Encode(cut)}});
        HfTokenizer tok;
        EXPECT_FALSE(tok.Load(path).ok());
    }
    {
        // The last replacement lost its NUL terminator.
        const std::string cut = blob.substr(0, blob.size() - 1);
        std::string path = CreateUnigramJsonWithNormalizer(
            test_dir_.string(), {{"type", "Precompiled"}, {"precompiled_charsmap", Base64Encode(cut)}});
        HfTokenizer tok;
        EXPECT_FALSE(tok.Load(path).ok());
    }
    {
        // Control: the untouched blob loads.
        std::string path = CreateUnigramJsonWithNormalizer(
            test_dir_.string(), {{"type", "Precompiled"}, {"precompiled_charsmap", Base64Encode(blob)}});
        HfTokenizer tok;
        EXPECT_TRUE(tok.Load(path).ok());
    }
}

// Raw Precompiled blob from explicit trie units and a replacement block.
std::string RawCharsmapBlob(const std::vector<uint32_t>& units, const std::string& normalized) {
    std::string blob;
    const auto put32 = [&blob](uint32_t v) {
        for (int k = 0; k < 4; ++k) blob.push_back(static_cast<char>((v >> (8 * k)) & 0xFF));
    };
    put32(static_cast<uint32_t>(units.size() * 4));
    for (uint32_t u : units) put32(u);
    return blob + normalized;
}

TEST_F(HfTokenizerTest, Load_ValidatesLeavesBehindARootBasePastTheArray) {
    // 300 units. The root's base is 320 (past the array), yet the child for 'A'
    // is 320 ^ 65 = 257, inside it; that child has a leaf whose value (unit 1)
    // is replacement offset 0.
    std::vector<uint32_t> units(300, 0);
    units[0] = 0x50000;       // root: offset 320
    units[257] = 0x40141;     // label 'A', has_leaf, offset 256 -> base 1
    units[1] = 0x80000000u;   // leaf value 0
    {
        // No replacement strings: must be rejected, not silently ignored.
        std::string path = CreateUnigramJsonWithNormalizer(
            test_dir_.string(),
            {{"type", "Precompiled"}, {"precompiled_charsmap", Base64Encode(RawCharsmapBlob(units, ""))}});
        HfTokenizer tok;
        EXPECT_FALSE(tok.Load(path).ok());
    }
    {
        // Same layout with a replacement block: loads, and 'A' maps to "x".
        std::string path = CreateUnigramJsonWithNormalizer(
            test_dir_.string(),
            {{"type", "Precompiled"},
             {"precompiled_charsmap", Base64Encode(RawCharsmapBlob(units, std::string("x\0", 2)))}});
        HfTokenizer tok;
        ASSERT_TRUE(tok.Load(path).ok());
        EXPECT_EQ(tok.Normalize("BAB"), "BxB");
    }
}

TEST_F(HfTokenizerTest, Load_ValidatesTheRootUnitWhenItIsReachedAsAChild) {
    // The root's base is 65, so the child for 'A' is unit 65 ^ 65 = 0: the root
    // unit itself, which here carries label 'A' and a leaf (value at unit 65).
    std::vector<uint32_t> units(70, 0);
    units[0] = (65u << 10) | (1u << 8) | 0x41u;  // offset 65, has_leaf, label 'A'
    units[65] = 0x80000000u | 5u;                // leaf value 5
    {
        std::string path = CreateUnigramJsonWithNormalizer(
            test_dir_.string(),
            {{"type", "Precompiled"},
             {"precompiled_charsmap", Base64Encode(RawCharsmapBlob(units, std::string("x\0", 2)))}});
        HfTokenizer tok;
        EXPECT_FALSE(tok.Load(path).ok());  // offset 5 is past the 2-byte block
    }
    {
        units[65] = 0x80000000u;  // value 0 -> "x"
        std::string path = CreateUnigramJsonWithNormalizer(
            test_dir_.string(),
            {{"type", "Precompiled"},
             {"precompiled_charsmap", Base64Encode(RawCharsmapBlob(units, std::string("x\0", 2)))}});
        HfTokenizer tok;
        ASSERT_TRUE(tok.Load(path).ok());
        EXPECT_EQ(tok.Normalize("AbA"), "xbx");
    }
}

TEST_F(HfTokenizerTest, Load_SkipsUnsupportedNormalizerType) {
    std::string path = CreateUnigramJsonWithNormalizer(test_dir_.string(), {{"type", "Lowercase"}});
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());
    EXPECT_EQ(tok.Normalize("AbC"), "AbC");
}

TEST_F(HfTokenizerTest, Encode_UnigramNormalizesBeforeSegmenting) {
    // Without the normalizer the FULLWIDTH COMMA would be <unk>; with it, it is
    // the "," piece (id 11).
    std::string path = CreateUnigramJsonWithNormalizer(
        test_dir_.string(), PrecompiledNode({{"\xef\xbc\x8c", ","}}), {{",", -3.0}});
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());
    HfTokenizer::Encoded enc;
    ASSERT_TRUE(tok.EncodeNoPad("hello\xef\xbc\x8c", 32, &enc).ok());
    const std::vector<int64_t> expected{0, 4, 5, 11, 2};  // <s> U+2581he llo , </s>
    EXPECT_EQ(enc.input_ids, expected);
}

TEST_F(HfTokenizerTest, Encode_UnigramFusesConsecutiveUnknowns) {
    // z, x and q have no piece: one <unk> for the run, as Hugging Face tokenizers
    // does by default for Unigram models.
    std::string path = CreateMinimalUnigramJson(test_dir_.string());
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());
    HfTokenizer::Encoded enc;
    ASSERT_TRUE(tok.EncodeNoPad("zxq", 16, &enc).ok());
    const std::vector<int64_t> expected{0, 6, 3, 2};  // <s> U+2581 <unk> </s>
    EXPECT_EQ(enc.input_ids, expected);
}

TEST_F(HfTokenizerTest, Encode_UnigramLeadingSpaceGetsOnePrefix) {
    std::string path = CreateMinimalUnigramJson(test_dir_.string());
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());
    HfTokenizer::Encoded plain, leading;
    ASSERT_TRUE(tok.EncodeNoPad("hello", 16, &plain).ok());
    ASSERT_TRUE(tok.EncodeNoPad(" hello", 16, &leading).ok());
    EXPECT_EQ(leading.input_ids, plain.input_ids);
}

// --- Bundled model files: ids must match Hugging Face tokenizers 0.22.2. ---
// Runs only where the models are present (same lookup as the ONNX real-inference
// test); skipped in CI.

std::string FindModelTokenizer(const std::string& model) {
    for (const char* dir : {"models/", "../models/", "../../models/"}) {
        const std::string p = std::string(dir) + model + "/tokenizer.json";
        if (fs::exists(p)) return p;
    }
    return "";
}

std::vector<int64_t> EncodeIds(const HfTokenizer& tok, const std::string& text) {
    HfTokenizer::Encoded enc;
    EXPECT_TRUE(tok.EncodeNoPad(text, 512, &enc).ok());
    return enc.input_ids;
}

TEST(HfTokenizerModelParity, BgeM3MatchesReferenceIds) {
    const std::string path = FindModelTokenizer("bge-m3");
    if (path.empty()) GTEST_SKIP() << "models/bge-m3/tokenizer.json absent";
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());
    // "Total" + FULLWIDTH COLON + FULLWIDTH 120 + FULLWIDTH COMMA + FULLWIDTH 000 + " USD"
    EXPECT_EQ(EncodeIds(tok, "Total\xef\xbc\x9a\xef\xbc\x91\xef\xbc\x92\xef\xbc\x90\xef\xbc\x8c"
                             "\xef\xbc\x90\xef\xbc\x90\xef\xbc\x90 USD"),
              (std::vector<int64_t>{0, 33867, 19721, 91578, 19052, 2}));
    EXPECT_EQ(EncodeIds(tok, "first line\nsecond line"),
              (std::vector<int64_t>{0, 5117, 13315, 17932, 13315, 2}));
    // A Traditional Chinese sentence with a FULLWIDTH COMMA.
    EXPECT_EQ(EncodeIds(tok, "\xe6\x9c\xac\xe5\x90\x88\xe7\xb4\x84\xe8\x87\xaa\xe7\xb0\xbd\xe8\xa8\x82"
                             "\xe6\x97\xa5\xe8\xb5\xb7\xe7\x94\x9f\xe6\x95\x88\xef\xbc\x8c\xe6\x9c\x89"
                             "\xe6\x95\x88\xe6\x9c\x9f\xe9\x96\x93\xe7\x82\xba\xe4\xb8\x89\xe5\xb9\xb4"
                             "\xe3\x80\x82"),
              (std::vector<int64_t>{0, 19071, 206020, 2122, 61339, 23234, 45817, 175118, 4,
                                    18000, 16983, 1318, 42700, 30, 2}));
    EXPECT_EQ(EncodeIds(tok, "  two  spaces "),
              (std::vector<int64_t>{0, 6626, 32628, 7, 6, 2}));
}

TEST(HfTokenizerModelParity, BgeRerankerV2M3MatchesReferenceIds) {
    const std::string path = FindModelTokenizer("bge-reranker-v2-m3");
    if (path.empty()) GTEST_SKIP() << "models/bge-reranker-v2-m3/tokenizer.json absent";
    HfTokenizer tok;
    ASSERT_TRUE(tok.Load(path).ok());
    // The reranker strips trailing whitespace and maps space runs to U+2581.
    EXPECT_EQ(EncodeIds(tok, "  two  spaces "),
              (std::vector<int64_t>{0, 6626, 32628, 7, 2}));
}

}  // namespace
}  // namespace cortrix
