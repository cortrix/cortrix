// cortrix_cjk FTS5 tokenizer, BuildBlocksFtsQuery, and the F09 v1 -> v2 migration.
// CJK text is written as \u escapes so this file stays ASCII; the compiler encodes
// them as UTF-8. Recurring strings: \u5408\u540c "contract", \u7ea0\u7eb7 "dispute",
// \u5408\u540c\u7ea0\u7eb7 "contract dispute", \u7a0e "tax", \u6771\u4eac\u30bf\u30ef\u30fc "Tokyo Tower".
#include <gtest/gtest.h>

#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>
#include <sqlite3.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "cortrix/catalog/schema_provider.h"
#include "cortrix/common/block_header.h"
#include "cortrix/store/cortrix_store_sqlite.h"
#include "cortrix/store/f09_schema_provider.h"
#include "cortrix/store/fts5_cjk_tokenizer.h"
#include "cortrix/store/per_unit_schema_ddl.h"

using namespace cortrix;
using cortrix::store::DecodeUtf8;
using cortrix::store::IsCjkCodePoint;
namespace fs = std::filesystem;

namespace {

// fts5_api, fts5_tokenizer and Fts5Tokenizer come from sqlite3.h.
constexpr int kQuery = FTS5_TOKENIZE_QUERY;
constexpr int kPrefix = FTS5_TOKENIZE_PREFIX;
constexpr int kDocument = FTS5_TOKENIZE_DOCUMENT;
constexpr int kAux = FTS5_TOKENIZE_AUX;
constexpr int kColocated = FTS5_TOKEN_COLOCATED;

struct Tok {
    std::string text;
    int tflags;
    int start;
    int end;
    bool operator==(const Tok& o) const {
        return text == o.text && tflags == o.tflags && start == o.start && end == o.end;
    }
};

int Collect(void* ctx, int tflags, const char* p, int n, int s, int e) {
    static_cast<std::vector<Tok>*>(ctx)->push_back({std::string(p, n), tflags, s, e});
    return SQLITE_OK;
}

fts5_api* ApiOf(sqlite3* db) {
    sqlite3_stmt* st = nullptr;
    EXPECT_EQ(sqlite3_prepare_v2(db, "SELECT fts5(?1)", -1, &st, nullptr), SQLITE_OK);
    fts5_api* api = nullptr;
    sqlite3_bind_pointer(st, 1, &api, "fts5_api_ptr", nullptr);
    sqlite3_step(st);
    sqlite3_finalize(st);
    return api;
}

class TokenizerTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_EQ(sqlite3_open(":memory:", &db_), SQLITE_OK);
        ASSERT_TRUE(store::RegisterCjkFts5Tokenizer(db_).ok());
    }
    void TearDown() override { sqlite3_close(db_); }

    std::vector<Tok> Run(const char* name, const std::string& text, int flags,
                         std::vector<const char*> args = {}) {
        fts5_api* api = ApiOf(db_);
        fts5_tokenizer tk{};
        void* user = nullptr;
        EXPECT_EQ(api->xFindTokenizer(api, name, &user, &tk), SQLITE_OK);
        Fts5Tokenizer* inst = nullptr;
        EXPECT_EQ(tk.xCreate(user, args.data(), static_cast<int>(args.size()), &inst),
                  SQLITE_OK);
        std::vector<Tok> out;
        EXPECT_EQ(tk.xTokenize(inst, &out, flags, text.data(),
                               static_cast<int>(text.size()), Collect),
                  SQLITE_OK);
        tk.xDelete(inst);
        return out;
    }

    int Count(const std::string& sql) {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return -1;
        int n = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : -1;
        sqlite3_finalize(st);
        return n;
    }

    sqlite3* db_ = nullptr;
};

}  // namespace

// --- code point ranges -----------------------------------------------------------

TEST(CjkCodePoint, RangeBoundaries) {
    const uint32_t in[] = {0x3400, 0x4DBF, 0x4E00, 0x9FFF, 0xF900, 0xFAFF, 0x20000,
                           0x2FFFF, 0x30000, 0x3134F, 0x3005, 0x3006, 0x3007, 0x3040,
                           0x309F, 0x30A1, 0x30FA, 0x30FC, 0x30FF, 0x31F0, 0x31FF,
                           0xFF66, 0xFF9F, 0xAC00, 0xD7AF, 0x1100, 0x11FF, 0x3130, 0x318F};
    for (uint32_t cp : in) EXPECT_TRUE(IsCjkCodePoint(cp)) << std::hex << cp;
    const uint32_t out[] = {0x33FF, 0x4DC0, 0x4DFF, 0xA000, 0xF8FF, 0xFB00, 0x1FFFF, 0x31350,
                            0x3004, 0x3008, 0x303F, 0x3100, 0x312F, 0x3190, 0x31EF, 0x3200,
                            0xFF65, 0xFFA0, 0xFF00, 0xABFF, 0xD7B0, 0x10FF, 0x1200,
                            0x30A0, 0x30FB,  // punctuation inside the Katakana block
                            'a', '0', 0x00E9, 0x0000};
    for (uint32_t cp : out) EXPECT_FALSE(IsCjkCodePoint(cp)) << std::hex << cp;
}

TEST(CjkCodePoint, Utf8Decode) {
    uint32_t cp = 0;
    const std::string han = "\u4e2d";
    EXPECT_EQ(DecodeUtf8(han.data(), han.data() + han.size(), &cp), 3u);
    EXPECT_EQ(cp, 0x4E2Du);
    const std::string extb = "\xF0\xA0\x80\x80";  // U+20000
    EXPECT_EQ(DecodeUtf8(extb.data(), extb.data() + 4, &cp), 4u);
    EXPECT_EQ(cp, 0x20000u);
    const std::string truncated = "\xE4\xB8";
    EXPECT_EQ(DecodeUtf8(truncated.data(), truncated.data() + 2, &cp), 1u);
    EXPECT_EQ(cp, 0xFFFFFFFFu);
    const std::string overlong = "\xC0\x80";
    EXPECT_EQ(DecodeUtf8(overlong.data(), overlong.data() + 2, &cp), 1u);
    const std::string surrogate = "\xED\xA0\x80";
    EXPECT_EQ(DecodeUtf8(surrogate.data(), surrogate.data() + 3, &cp), 1u);
    const std::string stray = "\x80";
    EXPECT_EQ(DecodeUtf8(stray.data(), stray.data() + 1, &cp), 1u);
}

// --- tokenizer --------------------------------------------------------------------

TEST_F(TokenizerTest, DocumentModeBigramsAreColocated) {
    auto toks = Run("cortrix_cjk", "\u5408\u540c\u7ea0\u7eb7", kDocument);
    std::vector<Tok> want = {
        {"\u5408", 0, 0, 3},        {"\u5408\u540c", kColocated, 0, 6}, {"\u540c", 0, 3, 6},
        {"\u540c\u7ea0", kColocated, 3, 9}, {"\u7ea0", 0, 6, 9},        {"\u7ea0\u7eb7", kColocated, 6, 12},
        {"\u7eb7", 0, 9, 12},
    };
    EXPECT_EQ(toks, want);
    EXPECT_EQ(Run("cortrix_cjk", "\u5408\u540c\u7ea0\u7eb7", kAux), want);
}

TEST_F(TokenizerTest, QueryModeBigramsOnly) {
    std::vector<Tok> want = {{"\u5408\u540c", 0, 0, 6}, {"\u540c\u7ea0", 0, 3, 9}, {"\u7ea0\u7eb7", 0, 6, 12}};
    EXPECT_EQ(Run("cortrix_cjk", "\u5408\u540c\u7ea0\u7eb7", kQuery), want);
    EXPECT_EQ(Run("cortrix_cjk", "\u5408\u540c\u7ea0\u7eb7", kQuery | kPrefix), want);
}

TEST_F(TokenizerTest, SingleCharacterRun) {
    std::vector<Tok> want = {{"\u7a0e", 0, 0, 3}};
    EXPECT_EQ(Run("cortrix_cjk", "\u7a0e", kDocument), want);
    EXPECT_EQ(Run("cortrix_cjk", "\u7a0e", kQuery), want);
}

TEST_F(TokenizerTest, LongRunsKeepOrderAndOffsets) {
    // 20,000 characters in one run: n unigrams and n-1 colocated bigrams in
    // document mode, n-1 bigrams in query mode, each with exact byte offsets.
    const int n = 20000;
    std::string text;
    for (int i = 0; i < n; ++i) text += (i % 2 == 0) ? "\u5408" : "\u540c";
    auto doc = Run("cortrix_cjk", text, kDocument);
    ASSERT_EQ(doc.size(), static_cast<size_t>(2 * n - 1));
    for (int i = 0; i < n; ++i) {
        const Tok& uni = doc[static_cast<size_t>(2 * i)];
        EXPECT_EQ(uni.tflags, 0);
        EXPECT_EQ(uni.start, 3 * i);
        EXPECT_EQ(uni.end, 3 * i + 3);
        if (i + 1 < n) {
            const Tok& bi = doc[static_cast<size_t>(2 * i + 1)];
            EXPECT_EQ(bi.tflags, kColocated);
            EXPECT_EQ(bi.start, 3 * i);
            EXPECT_EQ(bi.end, 3 * i + 6);
        }
    }
    auto q = Run("cortrix_cjk", text, kQuery);
    ASSERT_EQ(q.size(), static_cast<size_t>(n - 1));
    EXPECT_EQ(q.front(), (Tok{"\u5408\u540c", 0, 0, 6}));
    EXPECT_EQ(q.back().text, "\u5408\u540c");
    EXPECT_EQ(q.back().start, 3 * (n - 2));
    EXPECT_EQ(q.back().end, 3 * n);
}

TEST_F(TokenizerTest, NonCjkTextMatchesUnicode61) {
    const std::vector<std::string> samples = {
        "Hello World-Wide Caf\xC3\xA9 na\xC3\xAFve 2024 foo_bar, Z\xC3\xBCrich!",
        "The QUICK brown fox; jumps over: 13 lazy dogs.", "", "   ", "a", "x-ray 3.14 e-mail",
        "\xC3\x85ngstr\xC3\xB6m \xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82 \xCE\x95\xCE\xBB\xCE\xB1"};
    for (int flags : {kDocument, kQuery, kQuery | kPrefix, kAux}) {
        for (const auto& s : samples) {
            EXPECT_EQ(Run("cortrix_cjk", s, flags), Run("unicode61", s, flags)) << s;
        }
    }
}

TEST_F(TokenizerTest, ArgumentsPassThroughToUnicode61) {
    const std::string s = "Caf\xC3\xA9 na\xC3\xAFve";
    std::vector<const char*> args = {"remove_diacritics", "0"};
    EXPECT_EQ(Run("cortrix_cjk", s, kDocument, args), Run("unicode61", s, kDocument, args));
    EXPECT_NE(Run("cortrix_cjk", s, kDocument, args), Run("cortrix_cjk", s, kDocument));
}

TEST_F(TokenizerTest, MixedScriptsKeepByteOffsets) {
    const std::string s = "K8s\u96c6\u7fa4\u7684Pod\u91cd\u542f\u4e86";
    std::vector<Tok> doc = {
        {"k8s", 0, 0, 3},      {"\u96c6", 0, 3, 6},         {"\u96c6\u7fa4", kColocated, 3, 9},
        {"\u7fa4", 0, 6, 9},       {"\u7fa4\u7684", kColocated, 6, 12}, {"\u7684", 0, 9, 12},
        {"pod", 0, 12, 15},    {"\u91cd", 0, 15, 18},       {"\u91cd\u542f", kColocated, 15, 21},
        {"\u542f", 0, 18, 21},     {"\u542f\u4e86", kColocated, 18, 24}, {"\u4e86", 0, 21, 24},
    };
    EXPECT_EQ(Run("cortrix_cjk", s, kDocument), doc);
    std::vector<Tok> qry = {{"k8s", 0, 0, 3},   {"\u96c6\u7fa4", 0, 3, 9},  {"\u7fa4\u7684", 0, 6, 12},
                            {"pod", 0, 12, 15}, {"\u91cd\u542f", 0, 15, 21}, {"\u542f\u4e86", 0, 18, 24}};
    EXPECT_EQ(Run("cortrix_cjk", s, kQuery), qry);
}

TEST_F(TokenizerTest, PunctuationSplitsCjkRuns) {
    std::vector<Tok> want = {{"\u5408\u540c", 0, 0, 6}, {"\u7ea0\u7eb7", 0, 9, 15}};
    EXPECT_EQ(Run("cortrix_cjk", "\u5408\u540c\uff0c\u7ea0\u7eb7", kQuery), want);
}

TEST_F(TokenizerTest, KatakanaPunctuationSplitsRuns) {
    // U+30FB (middle dot) and U+30A0 (double hyphen) sit inside the Katakana block
    // but are punctuation: no token contains them and no pair spans them.
    const std::string dot = "\u30b8\u30e7\u30f3\u30fb\u30b9\u30df\u30b9";
    std::vector<Tok> qwant = {{"\u30b8\u30e7", 0, 0, 6},  {"\u30e7\u30f3", 0, 3, 9},
                              {"\u30b9\u30df", 0, 12, 18}, {"\u30df\u30b9", 0, 15, 21}};
    EXPECT_EQ(Run("cortrix_cjk", dot, kQuery), qwant);
    for (const Tok& t : Run("cortrix_cjk", dot, kDocument)) {
        EXPECT_EQ(t.text.find("\u30fb"), std::string::npos) << t.text;
        EXPECT_TRUE(t.end <= 9 || t.start >= 12) << t.text;
    }
    std::vector<Tok> hwant = {{"\u30d1\u30ea", 0, 0, 6}, {"\u6771\u4eac", 0, 9, 15}};
    EXPECT_EQ(Run("cortrix_cjk", "\u30d1\u30ea\u30a0\u6771\u4eac", kQuery), hwant);
    // The prolonged sound mark U+30FC stays part of the run.
    std::vector<Tok> lwant = {{"\u30bf\u30ef", 0, 0, 6}, {"\u30ef\u30fc", 0, 3, 9}};
    EXPECT_EQ(Run("cortrix_cjk", "\u30bf\u30ef\u30fc", kQuery), lwant);
}

TEST_F(TokenizerTest, JapaneseKanaAndKorean) {
    auto kana = Run("cortrix_cjk", "\u3053\u3093\u306b\u3061\u306f", kDocument);
    ASSERT_EQ(kana.size(), 9u);  // 5 unigrams + 4 bigrams
    EXPECT_EQ(kana[0], (Tok{"\u3053", 0, 0, 3}));
    EXPECT_EQ(kana[1], (Tok{"\u3053\u3093", kColocated, 0, 6}));
    EXPECT_EQ(kana[8], (Tok{"\u306f", 0, 12, 15}));
    auto mixed = Run("cortrix_cjk", "\u6771\u4eac\u30bf\u30ef\u30fc", kQuery);
    std::vector<Tok> want = {{"\u6771\u4eac", 0, 0, 6}, {"\u4eac\u30bf", 0, 3, 9}, {"\u30bf\u30ef", 0, 6, 12},
                             {"\u30ef\u30fc", 0, 9, 15}};
    EXPECT_EQ(mixed, want);
    auto hangul = Run("cortrix_cjk", "\ud55c\uad6d\uc5b4", kDocument);
    std::vector<Tok> hwant = {{"\ud55c", 0, 0, 3},        {"\ud55c\uad6d", kColocated, 0, 6}, {"\uad6d", 0, 3, 6},
                              {"\uad6d\uc5b4", kColocated, 3, 9}, {"\uc5b4", 0, 6, 9}};
    EXPECT_EQ(hangul, hwant);
}

TEST_F(TokenizerTest, ExtensionBFourByteCharacters) {
    const std::string s = "\xF0\xA0\x80\x80\xF0\xA0\x80\x81";  // U+20000 U+20001
    std::vector<Tok> want = {{s.substr(0, 4), 0, 0, 4},
                             {s, kColocated, 0, 8},
                             {s.substr(4, 4), 0, 4, 8}};
    EXPECT_EQ(Run("cortrix_cjk", s, kDocument), want);
}

TEST_F(TokenizerTest, InvalidUtf8DoesNotCrash) {
    const std::vector<std::string> bad = {
        std::string("ab\xFF\xFE" "cd"), std::string("\xE4\xB8"), std::string("\xE4\xB8\xAD\xE6\x96"),
        std::string("abc\x80"), std::string("\xC0\x80x"), std::string("a\0b", 3),
        std::string("\xF0\xA0\x80"), std::string("\xED\xA0\x80\xE4\xB8\xAD")};
    for (const auto& s : bad) {
        for (int flags : {kDocument, kQuery}) {
            auto toks = Run("cortrix_cjk", s, flags);
            for (const auto& t : toks) {
                EXPECT_GE(t.start, 0);
                EXPECT_LE(t.end, static_cast<int>(s.size()));
                EXPECT_LE(t.start, t.end);
            }
        }
    }
    // No CJK character: identical to unicode61 even when bytes are invalid.
    EXPECT_EQ(Run("cortrix_cjk", bad[0], kDocument), Run("unicode61", bad[0], kDocument));
}

TEST_F(TokenizerTest, RegistrationIsIdempotent) {
    EXPECT_TRUE(store::RegisterCjkFts5Tokenizer(db_).ok());
    EXPECT_TRUE(store::RegisterCjkFts5Tokenizer(db_).ok());
    store::EnsureCjkFts5TokenizerAutoExtension();
    store::EnsureCjkFts5TokenizerAutoExtension();
    // A connection opened after the auto-extension call has the tokenizer without
    // an explicit registration.
    sqlite3* other = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &other), SQLITE_OK);
    EXPECT_EQ(sqlite3_exec(other,
                           "CREATE VIRTUAL TABLE t USING fts5(x, tokenize='cortrix_cjk')",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    sqlite3_close(other);
}

TEST_F(TokenizerTest, FtsTableMatchesSubstrings) {
    ASSERT_EQ(sqlite3_exec(db_,
                           "CREATE VIRTUAL TABLE t USING fts5(x, tokenize='cortrix_cjk');"
                           "INSERT INTO t VALUES('\u5408\u540c\u7ea0\u7eb7\u7684\u8bc9\u8bbc\u65f6\u6548'),('Contract dispute'),"
                           "('\u7a0e\u52a1\u767b\u8bb0');",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    EXPECT_EQ(Count("SELECT count(*) FROM t WHERE t MATCH '\"\u540c\u7ea0\"'"), 1);
    EXPECT_EQ(Count("SELECT count(*) FROM t WHERE t MATCH '\"\u5408\u540c\u7ea0\u7eb7\"'"), 1);
    EXPECT_EQ(Count("SELECT count(*) FROM t WHERE t MATCH '\"\u7eb7\u5408\"'"), 0);
    EXPECT_EQ(Count("SELECT count(*) FROM t WHERE t MATCH '\"\u7a0e\"'"), 1);
    EXPECT_EQ(Count("SELECT count(*) FROM t WHERE t MATCH 'dispute'"), 1);
    // highlight() reports the offsets of the first token at a matched position, so a
    // bigram match marks its leading character only.
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db_,
                                 "SELECT highlight(t,0,'[',']') FROM t WHERE t MATCH '\"\u540c\u7ea0\"'",
                                 -1, &st, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(sqlite3_column_text(st, 0))),
              "\u5408[\u540c]\u7ea0\u7eb7\u7684\u8bc9\u8bbc\u65f6\u6548");
    sqlite3_finalize(st);
}

// --- BuildBlocksFtsQuery -----------------------------------------------------------

TEST(BuildBlocksFtsQuery, NonCjkInputEqualsSanitize) {
    const std::vector<std::string> inputs = {
        "", "   ", "\t\n", "hello", "hello world", "cat AND dog", "cat OR dog", "NOT cat",
        "NEAR(cat,dog)", "*", "^", "* ^ -", "a\"b", "  foo  \t bar \n", "^ :", "a a",
        "machine AND learning", "* NOT *", "foo*", "\"quoted phrase\"", "x-ray e-mail",
        "caf\xC3\xA9 na\xC3\xAFve", "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82",
        "\xEF\xBC\x8C\xE3\x80\x82", "col:val", "a OR OR b", "'; DROP TABLE blocks; --"};
    for (const auto& in : inputs) {
        EXPECT_EQ(BuildBlocksFtsQuery(in), SanitizeFts5Query(in)) << in;
    }
}

TEST(BuildBlocksFtsQuery, CjkBehaviour) {
    EXPECT_EQ(BuildBlocksFtsQuery("\u5408\u540c\u7ea0\u7eb7"), "\"\u5408\u540c\" OR \"\u540c\u7ea0\" OR \"\u7ea0\u7eb7\"");
    EXPECT_EQ(BuildBlocksFtsQuery("\u7a0e"), "\"\u7a0e\"");
    EXPECT_EQ(BuildBlocksFtsQuery("\u7a0e \u7a0e"), "\"\u7a0e\"");
    EXPECT_EQ(BuildBlocksFtsQuery("K8s\u96c6\u7fa4\u7684Pod\u91cd\u542f\u4e86"),
              "\"K8s\" OR \"\u96c6\u7fa4\" OR \"\u7fa4\u7684\" OR \"Pod\" OR \"\u91cd\u542f\" OR \"\u542f\u4e86\"");
    EXPECT_EQ(BuildBlocksFtsQuery("\u5408\u540c \u5408\u540c\u7ea0\u7eb7"), "\"\u5408\u540c\" OR \"\u540c\u7ea0\" OR \"\u7ea0\u7eb7\"");
    EXPECT_EQ(BuildBlocksFtsQuery("\u5408\u540c\uff0c\u7ea0\u7eb7\uff1f"), "\"\u5408\u540c\" OR \"\u7ea0\u7eb7\"");
    EXPECT_EQ(BuildBlocksFtsQuery("\xE3\x80\x8C" "\u5408\u540c\xE3\x80\x8D"), "\"\u5408\u540c\"");
    EXPECT_EQ(BuildBlocksFtsQuery("\"\u5408\u540c\""), "\"\u5408\u540c\"");
    EXPECT_EQ(BuildBlocksFtsQuery("a\"b\u5408\u540c"), "\"a\"\"b\" OR \"\u5408\u540c\"");
    EXPECT_EQ(BuildBlocksFtsQuery("AND \u5408\u540c"), "\"AND\" OR \"\u5408\u540c\"");
    EXPECT_EQ(BuildBlocksFtsQuery("\u5408\u540c OR \u7ea0\u7eb7"), "\"\u5408\u540c\" OR \"OR\" OR \"\u7ea0\u7eb7\"");
    EXPECT_EQ(BuildBlocksFtsQuery("NEAR(\u5408\u540c,\u7ea0\u7eb7)"), "\"NEAR(\" OR \"\u5408\u540c\" OR \"\u7ea0\u7eb7\"");
    EXPECT_EQ(BuildBlocksFtsQuery("* \u5408\u540c"), "\"\u5408\u540c\"");
    EXPECT_EQ(BuildBlocksFtsQuery("\u5408\u540c*"), "\"\u5408\u540c\"");
    EXPECT_EQ(BuildBlocksFtsQuery("\u4e2da\u4e2d"), "\"\u4e2d\" OR \"a\"");
    EXPECT_EQ(BuildBlocksFtsQuery("\xEF\xBC\xA1\xEF\xBC\xA2\xEF\xBC\x91" "\u4e2d"),  // fullwidth A, B, 1, then a Han character
              "\"\xEF\xBC\xA1\xEF\xBC\xA2\xEF\xBC\x91\" OR \"\u4e2d\"");
    EXPECT_EQ(BuildBlocksFtsQuery("\u6771\u4eac\u30bf\u30ef\u30fc"),
              "\"\u6771\u4eac\" OR \"\u4eac\u30bf\" OR \"\u30bf\u30ef\" OR \"\u30ef\u30fc\"");
    EXPECT_EQ(BuildBlocksFtsQuery("\xF0\xA0\x80\x80\xF0\xA0\x80\x81"),
              "\"\xF0\xA0\x80\x80\xF0\xA0\x80\x81\"");
    EXPECT_EQ(BuildBlocksFtsQuery("\uff0c\u3002\u4e2d"), "\"\u4e2d\"");
    // Punctuation only next to a CJK character produces nothing else.
    EXPECT_EQ(BuildBlocksFtsQuery("^ \u5408"), "\"\u5408\"");
}

// --- search_fulltext ----------------------------------------------------------------

class CjkSearchTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("cortrix_cjk_test_" + std::to_string(::getpid()) + "_" + std::to_string(rand()));
        fs::create_directories(dir_);
        store_ = std::make_unique<CortrixStoreSqlite>((dir_ / "t.db").string());
        ASSERT_EQ(store_->Open(), 0);
        CortrixDoc doc;
        doc.source_type = "test";
        doc.source_path = "t.txt";
        ASSERT_EQ(store_->doc_create(doc), 0);
        doc_id_ = doc.doc_id;
    }
    void TearDown() override {
        store_->Close();
        store_.reset();
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }
    int64_t Add(int idx, const std::string& text) {
        CortrixBlock b;
        b.doc_id = doc_id_;
        b.chunk_index = idx;
        b.block_type = 1;
        b.processing_level = 2;
        b.data = BlockBuild(kBlockFile, kLevelL2, text, "", "", 0, 0);
        b.content_text = text;
        EXPECT_EQ(store_->block_insert(b), 0);
        return b.block_id;
    }
    std::vector<int64_t> Search(const std::string& q) {
        std::vector<SearchResult> r;
        EXPECT_EQ(store_->search_fulltext(q, 20, r), 0);
        std::vector<int64_t> ids;
        for (const auto& x : r) ids.push_back(x.block_id);
        return ids;
    }
    static bool Has(const std::vector<int64_t>& v, int64_t id) {
        return std::find(v.begin(), v.end(), id) != v.end();
    }
    fs::path dir_;
    std::string doc_id_;
    std::unique_ptr<CortrixStoreSqlite> store_;
};

TEST_F(CjkSearchTest, TraditionalChineseSentenceFromIssue317) {
    const int64_t row = Add(0, "\u672c\u5408\u7d04\u4e4b\u6709\u6548\u671f\u9593\u70ba\u4e09\u5e74 (the term is three years)");
    Add(1, "unrelated english block about retrieval");
    Add(2, "\u5b8c\u5168\u7121\u95dc\u7684\u53e6\u4e00\u6bb5\u6587\u5b57");
    for (const char* q : {"\u5408\u7d04", "\u6709\u6548\u671f\u9593", "\u6709\u6548\u671f\u9593\u70ba\u4e09\u5e74", "three", "\u671f\u9593\u70ba\u4e09"}) {
        auto ids = Search(q);
        EXPECT_TRUE(Has(ids, row)) << q;
    }
    EXPECT_EQ(Search("\u6709\u6548\u671f\u9593\u70ba\u4e09\u5e74").size(), 1u);
}

TEST_F(CjkSearchTest, SingleCharacterAndQuestionQueries) {
    const int64_t tax = Add(0, "\u589e\u503c\u7a0e\u4e13\u7528\u53d1\u7968\u7684\u5f00\u5177\u89c4\u5219");
    const int64_t dispute = Add(1, "\u5408\u540c\u7ea0\u7eb7\u7684\u8bc9\u8bbc\u65f6\u6548\u4e3a\u4e09\u5e74");
    Add(2, "Machine learning model");
    EXPECT_TRUE(Has(Search("\u7a0e"), tax));
    EXPECT_FALSE(Has(Search("\u7a0e"), dispute));
    // A sentence without spaces: bigrams of the question share "\u5408\u540c\u7ea0\u7eb7" with the row.
    EXPECT_TRUE(Has(Search("\u5408\u540c\u7ea0\u7eb7\u7684\u8bc9\u8bbc\u65f6\u6548\u662f\u591a\u4e45"), dispute));
    EXPECT_EQ(Search("\u7eb7\u5408").size(), 0u);
}

TEST_F(CjkSearchTest, MixedScriptQuery) {
    const int64_t row = Add(0, "K8s\u96c6\u7fa4\u7684Pod\u91cd\u542f\u4e86\u4e09\u6b21");
    EXPECT_TRUE(Has(Search("Pod\u91cd\u542f"), row));
    EXPECT_TRUE(Has(Search("K8s"), row));
}

TEST_F(CjkSearchTest, EnglishResultsUnchangedFromUnicode61) {
    Add(0, "Machine learning model for ranking");
    Add(1, "Learning to rank with BM25 and dense retrieval");
    Add(2, "Caf\u00e9 menu: na\u00efve Bayes and e-mail filtering");
    Add(3, "Retrieval-augmented generation, RAG 2024");
    sqlite3* db = store_->db_handle();
    ASSERT_EQ(sqlite3_exec(db,
                           "CREATE VIRTUAL TABLE ref_fts USING fts5(content_text, "
                           "content='blocks', content_rowid='block_id');"
                           "INSERT INTO ref_fts(ref_fts) VALUES('rebuild');",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    for (const char* q : {"learning", "learning model", "machine OR rank", "cafe", "e-mail",
                          "retrieval generation", "RAG", "BM25 dense", "naive bayes", "zzz"}) {
        std::vector<int64_t> want;
        sqlite3_stmt* st = nullptr;
        const std::string sql =
            "SELECT b.block_id FROM ref_fts JOIN blocks b ON b.block_id = ref_fts.rowid "
            "WHERE ref_fts MATCH ? ORDER BY rank LIMIT 20";
        ASSERT_EQ(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr), SQLITE_OK);
        const std::string expr = SanitizeFts5Query(q);
        sqlite3_bind_text(st, 1, expr.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(st) == SQLITE_ROW) want.push_back(sqlite3_column_int64(st, 0));
        sqlite3_finalize(st);
        EXPECT_EQ(Search(q), want) << q;
    }
}

TEST(BuildBlocksFtsQuery, LongRepetitiveQueryCollapses) {
    // A long query made of two alternating characters has only two distinct bigrams.
    std::string q;
    for (int i = 0; i < 50000; ++i) q += (i % 2 == 0) ? "\u5408" : "\u540c";
    EXPECT_EQ(BuildBlocksFtsQuery(q), "\"\u5408\u540c\" OR \"\u540c\u5408\"");
    // Many distinct phrases stay in first-seen order.
    EXPECT_EQ(BuildBlocksFtsQuery("\u7ea0\u7eb7 \u5408\u540c \u7ea0\u7eb7 \u65f6\u6548 \u5408\u540c"),
              "\"\u7ea0\u7eb7\" OR \"\u5408\u540c\" OR \"\u65f6\u6548\"");
}

// --- F09 schema: fresh v2 store and v1 -> v2 migration --------------------------------

namespace {

std::string V1Ddl() {
    std::string ddl = store::kPerUnitFrameworkDdl;
    const std::string tail = ",\n            tokenize='cortrix_cjk'";
    const auto pos = ddl.find(tail);
    EXPECT_NE(pos, std::string::npos);
    if (pos != std::string::npos) ddl.erase(pos, tail.size());
    return ddl;
}

int Scalar(sqlite3* db, const std::string& sql) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return -1;
    int n = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : -1;
    sqlite3_finalize(st);
    return n;
}

std::string TableSql(sqlite3* db, const char* name) {
    sqlite3_stmt* st = nullptr;
    std::string out;
    sqlite3_prepare_v2(db, "SELECT sql FROM sqlite_master WHERE name = ?", -1, &st, nullptr);
    sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
        out = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
    }
    sqlite3_finalize(st);
    return out;
}

}  // namespace

TEST(F09CjkMigration, FreshStoreUsesTokenizerAtVersionTwo) {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    store::F09SchemaProvider p;
    catalog::SchemaMigrator m;
    m.Register(&p);
    ASSERT_TRUE(m.MigrateUnit(db, "u").ok());
    EXPECT_EQ(m.CurrentVersion(db, "F09"), 2);
    EXPECT_NE(TableSql(db, "blocks_fts").find("cortrix_cjk"), std::string::npos);
    sqlite3_close(db);
}

TEST(F09CjkMigration, FrameworkDdlEmbedsBlocksFtsDdl) {
    const std::string full = store::kPerUnitFrameworkDdl;
    const std::string fts = store::kBlocksFtsDdl;
    const auto pos = full.find(fts);
    ASSERT_NE(pos, std::string::npos);
    EXPECT_EQ(full.find(fts, pos + 1), std::string::npos);
    EXPECT_NE(fts.find("tokenize='cortrix_cjk'"), std::string::npos);
}

TEST(F09CjkMigration, V1ToV2TouchesOnlyBlocksFts) {
    // Everything outside blocks_fts must come out of the step exactly as it went
    // in, including an object the full DDL would have created again.
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, V1Ddl().c_str(), nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(
                  db,
                  "CREATE TABLE schema_version (feature TEXT PRIMARY KEY, version INTEGER NOT NULL);"
                  "INSERT INTO schema_version VALUES('F09', 1);"
                  "DROP INDEX idx_doc_deleted_at;"
                  "DROP TRIGGER blocks_au;",
                  nullptr, nullptr, nullptr),
              SQLITE_OK);
    auto snapshot = [db]() {
        std::string out;
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(db,
                           "SELECT type || ' ' || name || ' ' || coalesce(sql, '') FROM sqlite_master "
                           "WHERE name NOT LIKE 'blocks_fts%' ORDER BY type, name",
                           -1, &st, nullptr);
        while (sqlite3_step(st) == SQLITE_ROW) {
            out += reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
            out += '\n';
        }
        sqlite3_finalize(st);
        return out;
    };
    const std::string before = snapshot();
    ASSERT_NE(before.find("table blocks "), std::string::npos);

    store::F09SchemaProvider p;
    catalog::SchemaMigrator m;
    m.Register(&p);
    ASSERT_TRUE(m.MigrateUnit(db, "u").ok());
    EXPECT_EQ(m.CurrentVersion(db, "F09"), 2);
    EXPECT_NE(TableSql(db, "blocks_fts").find("cortrix_cjk"), std::string::npos);
    EXPECT_EQ(snapshot(), before);
    sqlite3_close(db);
}

TEST(F09CjkMigration, V1StoreIsRebuiltFromBlocks) {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, V1Ddl().c_str(), nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(
                  db,
                  "CREATE TABLE schema_version (feature TEXT PRIMARY KEY, version INTEGER NOT NULL);"
                  "INSERT INTO schema_version VALUES('F09', 1);"
                  "INSERT INTO documents(doc_id, source_type, source_path) VALUES('d','f','/p');"
                  "INSERT INTO blocks(block_id, doc_id, chunk_index, block_type, processing_level,"
                  " data, content_text) VALUES"
                  "(1,'d',0,0,3,x'00','\u5408\u540c\u7ea0\u7eb7\u7684\u8bc9\u8bbc\u65f6\u6548'),"
                  "(2,'d',1,0,3,x'00','alpha bravo charlie'),"
                  "(3,'d',2,0,3,x'00',NULL);",
                  nullptr, nullptr, nullptr),
              SQLITE_OK);
    EXPECT_EQ(TableSql(db, "blocks_fts").find("cortrix_cjk"), std::string::npos);

    store::F09SchemaProvider p;
    catalog::SchemaMigrator m;
    m.Register(&p);
    ASSERT_TRUE(m.MigrateUnit(db, "u").ok());
    EXPECT_EQ(m.CurrentVersion(db, "F09"), 2);
    EXPECT_NE(TableSql(db, "blocks_fts").find("cortrix_cjk"), std::string::npos);

    EXPECT_EQ(Scalar(db, "SELECT count(*) FROM blocks"), 3);
    EXPECT_EQ(Scalar(db, "SELECT count(*) FROM blocks_fts WHERE blocks_fts MATCH '\"\u540c\u7ea0\"'"), 1);
    EXPECT_EQ(Scalar(db, "SELECT count(*) FROM blocks_fts WHERE blocks_fts MATCH '\"\u7ea0\u7eb7\"'"), 1);
    EXPECT_EQ(Scalar(db, "SELECT count(*) FROM blocks_fts WHERE blocks_fts MATCH 'bravo'"), 1);
    EXPECT_EQ(Scalar(db, "SELECT count(*) FROM blocks_fts WHERE blocks_fts MATCH 'nothing'"), 0);

    // Triggers survived: insert, update and delete keep the new index in sync.
    for (const char* name : {"blocks_ai", "blocks_ad", "blocks_au"}) {
        EXPECT_FALSE(TableSql(db, name).empty()) << name;
    }
    ASSERT_EQ(sqlite3_exec(db,
                           "INSERT INTO blocks(block_id, doc_id, chunk_index, block_type,"
                           " processing_level, data, content_text)"
                           " VALUES(4,'d',3,0,3,x'00','\u65b0\u589e\u7684\u7a0e\u52a1\u767b\u8bb0')",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    EXPECT_EQ(Scalar(db, "SELECT count(*) FROM blocks_fts WHERE blocks_fts MATCH '\"\u7a0e\u52a1\"'"), 1);
    ASSERT_EQ(sqlite3_exec(db, "UPDATE blocks SET content_text='\u53d1\u7968' WHERE block_id=4", nullptr,
                           nullptr, nullptr),
              SQLITE_OK);
    EXPECT_EQ(Scalar(db, "SELECT count(*) FROM blocks_fts WHERE blocks_fts MATCH '\"\u7a0e\u52a1\"'"), 0);
    EXPECT_EQ(Scalar(db, "SELECT count(*) FROM blocks_fts WHERE blocks_fts MATCH '\"\u53d1\u7968\"'"), 1);
    ASSERT_EQ(sqlite3_exec(db, "DELETE FROM blocks WHERE block_id=4", nullptr, nullptr, nullptr),
              SQLITE_OK);
    EXPECT_EQ(Scalar(db, "SELECT count(*) FROM blocks_fts WHERE blocks_fts MATCH '\"\u53d1\u7968\"'"), 0);
    EXPECT_EQ(sqlite3_exec(db, "INSERT INTO blocks_fts(blocks_fts, rank) VALUES('integrity-check', 1)",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    sqlite3_close(db);
}

// The 1 -> 2 rebuild holds up the namespace load, so it announces itself: one info
// line when it starts and one when it ends, naming the store. Creating a fresh
// store logs nothing.
TEST(F09CjkMigration, RebuildLogsStartAndEnd) {
    std::ostringstream captured;
    auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(captured);
    auto logger = std::make_shared<spdlog::logger>("f09_rebuild_capture", sink);
    logger->set_level(spdlog::level::info);
    logger->set_pattern("[%l] %v");
    struct RestoreLogger {
        std::shared_ptr<spdlog::logger> saved = spdlog::default_logger();
        ~RestoreLogger() {
            spdlog::set_default_logger(saved);
            spdlog::drop("f09_rebuild_capture");
        }
    } restore;
    spdlog::set_default_logger(logger);

    auto open_v1 = [](sqlite3** db) {
        ASSERT_EQ(sqlite3_open(":memory:", db), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(*db, V1Ddl().c_str(), nullptr, nullptr, nullptr), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(
                      *db,
                      "CREATE TABLE schema_version (feature TEXT PRIMARY KEY, version INTEGER NOT NULL);"
                      "INSERT INTO schema_version VALUES('F09', 1);"
                      "INSERT INTO documents(doc_id, source_type, source_path) VALUES('d','f','/p');"
                      "INSERT INTO blocks(block_id, doc_id, chunk_index, block_type, processing_level,"
                      " data, content_text) VALUES"
                      "(1,'d',0,0,3,x'00','alpha bravo'),(2,'d',1,0,3,x'00','charlie delta');",
                      nullptr, nullptr, nullptr),
                  SQLITE_OK);
    };
    auto lines = [&captured, &logger] {
        logger->flush();
        const std::string out = captured.str();
        return std::count(out.begin(), out.end(), '\n');
    };

    // Labelled, as on the pool's load path.
    sqlite3* db = nullptr;
    open_v1(&db);
    {
        store::F09SchemaProvider p("ns-a");
        catalog::SchemaMigrator m;
        m.Register(&p);
        ASSERT_TRUE(m.MigrateUnit(db, "u").ok());
    }
    sqlite3_close(db);
    EXPECT_EQ(lines(), 2) << captured.str();
    std::string out = captured.str();
    const auto start = out.find(
        "[info] [store] rebuilding the full-text index of namespace 'ns-a' with the "
        "cortrix_cjk tokenizer: 2 passages");
    const auto end = out.find("[info] [store] rebuilt the full-text index of namespace 'ns-a': 2 passages in ");
    EXPECT_NE(start, std::string::npos) << out;
    EXPECT_NE(end, std::string::npos) << out;
    EXPECT_LT(start, end);

    // Unlabelled, as in tools and tests: the line names the database instead.
    captured.str("");
    db = nullptr;
    open_v1(&db);
    {
        store::F09SchemaProvider p;
        catalog::SchemaMigrator m;
        m.Register(&p);
        ASSERT_TRUE(m.MigrateUnit(db, "u").ok());
    }
    sqlite3_close(db);
    EXPECT_EQ(lines(), 2) << captured.str();
    EXPECT_NE(captured.str().find("the full-text index of an in-memory store"), std::string::npos)
        << captured.str();

    // A store already at version 2, and a fresh one, log nothing.
    captured.str("");
    db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    {
        store::F09SchemaProvider p("ns-b");
        catalog::SchemaMigrator m;
        m.Register(&p);
        ASSERT_TRUE(m.MigrateUnit(db, "u").ok());
        ASSERT_TRUE(m.MigrateUnit(db, "u").ok());
    }
    sqlite3_close(db);
    EXPECT_EQ(lines(), 0) << captured.str();
}
