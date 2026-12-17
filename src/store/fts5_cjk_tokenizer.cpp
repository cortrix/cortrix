#include "cortrix/store/fts5_cjk_tokenizer.h"

#include <sqlite3.h>

#include <mutex>
#include <new>
#include <string>

namespace cortrix::store {

namespace {

// fts5_api, fts5_tokenizer, Fts5Tokenizer and the FTS5_* flags come from
// sqlite3.h, which carries the public FTS5 extension API (sqlite.org/fts5.html).
using XToken = int (*)(void*, int, const char*, int, int, int);

// One registered tokenizer instance wrapping an inner unicode61 instance.
struct CjkTokenizer {
    fts5_tokenizer inner{};
    Fts5Tokenizer* inner_inst = nullptr;
};

// Forwards inner tokens to the caller, shifting offsets by the segment start.
struct ShiftCtx {
    void* ctx;
    XToken xToken;
    int base;
};

int ShiftedToken(void* pCtx, int tflags, const char* tok, int n, int iStart, int iEnd) {
    auto* s = static_cast<ShiftCtx*>(pCtx);
    return s->xToken(s->ctx, tflags, tok, n, iStart + s->base, iEnd + s->base);
}

int CjkCreate(void* pUser, const char** azArg, int nArg, Fts5Tokenizer** ppOut) {
    auto* api = static_cast<fts5_api*>(pUser);
    auto* tok = new (std::nothrow) CjkTokenizer();
    if (tok == nullptr) return SQLITE_NOMEM;
    void* inner_user = nullptr;
    int rc = api->xFindTokenizer(api, "unicode61", &inner_user, &tok->inner);
    if (rc == SQLITE_OK) {
        rc = tok->inner.xCreate(inner_user, azArg, nArg, &tok->inner_inst);
    }
    if (rc != SQLITE_OK) {
        delete tok;
        return rc;
    }
    *ppOut = reinterpret_cast<Fts5Tokenizer*>(tok);
    return SQLITE_OK;
}

void CjkDelete(Fts5Tokenizer* p) {
    auto* tok = reinterpret_cast<CjkTokenizer*>(p);
    if (tok == nullptr) return;
    if (tok->inner_inst != nullptr) tok->inner.xDelete(tok->inner_inst);
    delete tok;
}

// One CJK character of the input: byte offset from the start of the text and
// byte length.
struct CjkChar {
    int off;
    int len;
};

// Tokenizes without allocating, so nothing can throw across the C callback.
int CjkTokenize(Fts5Tokenizer* p, void* pCtx, int flags, const char* pText, int nText,
                XToken xToken) {
    auto* tok = reinterpret_cast<CjkTokenizer*>(p);
    if (pText == nullptr || nText <= 0) {
        return tok->inner.xTokenize(tok->inner_inst, pCtx, flags, pText, nText, xToken);
    }
    const bool query_mode = (flags & FTS5_TOKENIZE_QUERY) != 0;
    const char* const base = pText;
    const char* const end = pText + nText;

    // Hand the non-CJK stretch [from, to) to unicode61.
    auto emit_other = [&](const char* from, const char* to) -> int {
        if (from >= to) return SQLITE_OK;
        ShiftCtx sc{pCtx, xToken, static_cast<int>(from - base)};
        return tok->inner.xTokenize(tok->inner_inst, &sc, flags, from,
                                    static_cast<int>(to - from), ShiftedToken);
    };

    const char* cur = pText;
    const char* other_start = pText;
    while (cur < end) {
        uint32_t cp = 0;
        size_t len = DecodeUtf8(cur, end, &cp);
        if (!IsCjkCodePoint(cp)) {
            cur += len;
            continue;
        }
        if (int rc = emit_other(other_start, cur); rc != SQLITE_OK) return rc;

        // Walk the CJK run one character at a time, looking one character ahead.
        //   document / aux: every character, plus the bigram it starts as a
        //                   colocated token.
        //   query:          the bigrams in sequence; a run of one character is
        //                   that character.
        bool first = true;
        CjkChar ch{static_cast<int>(cur - base), static_cast<int>(len)};
        cur += len;
        for (;;) {
            bool has_next = false;
            CjkChar next{0, 0};
            if (cur < end) {
                uint32_t next_cp = 0;
                const size_t next_len = DecodeUtf8(cur, end, &next_cp);
                if (IsCjkCodePoint(next_cp)) {
                    has_next = true;
                    next = {static_cast<int>(cur - base), static_cast<int>(next_len)};
                }
            }
            const int s = ch.off;
            const int uni_end = ch.off + ch.len;
            const int bi_end = next.off + next.len;
            int rc = SQLITE_OK;
            if (query_mode) {
                if (has_next) {
                    rc = xToken(pCtx, 0, base + s, bi_end - s, s, bi_end);
                } else if (first) {
                    rc = xToken(pCtx, 0, base + s, ch.len, s, uni_end);
                }
            } else {
                rc = xToken(pCtx, 0, base + s, ch.len, s, uni_end);
                if (rc == SQLITE_OK && has_next) {
                    rc = xToken(pCtx, FTS5_TOKEN_COLOCATED, base + s, bi_end - s, s, bi_end);
                }
            }
            if (rc != SQLITE_OK) return rc;
            if (!has_next) break;
            ch = next;
            cur += next.len;
            first = false;
        }
        other_start = cur;
    }
    return emit_other(other_start, end);
}

fts5_api* GetFts5Api(sqlite3* db) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT fts5(?1)", -1, &stmt, nullptr) != SQLITE_OK) {
        return nullptr;
    }
    fts5_api* api = nullptr;
    sqlite3_bind_pointer(stmt, 1, static_cast<void*>(&api), "fts5_api_ptr", nullptr);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return api;
}

int AutoExtensionInit(sqlite3* db, char** /*pzErrMsg*/, const sqlite3_api_routines* /*pApi*/) {
    // Registration failure must not stop the connection from opening; a store that
    // needs the tokenizer reports the error when it creates or opens blocks_fts.
    (void)RegisterCjkFts5Tokenizer(db);
    return SQLITE_OK;
}

}  // namespace

bool IsCjkCodePoint(uint32_t cp) {
    return (cp >= 0x3400 && cp <= 0x4DBF) ||    // CJK Extension A
           (cp >= 0x4E00 && cp <= 0x9FFF) ||    // CJK Unified Ideographs
           (cp >= 0xF900 && cp <= 0xFAFF) ||    // CJK Compatibility Ideographs
           (cp >= 0x20000 && cp <= 0x2FFFF) ||  // Extensions B to F and supplement
           (cp >= 0x30000 && cp <= 0x3134F) ||  // Extension G
           (cp >= 0x3005 && cp <= 0x3007) ||    // iteration mark, closing mark, zero
           (cp >= 0x3040 && cp <= 0x309F) ||    // Hiragana
           // Katakana without the two punctuation marks of the block: U+30A0
           // (double hyphen) and U+30FB (middle dot) separate runs, as the
           // halfwidth middle dot U+FF65 does.
           (cp >= 0x30A1 && cp <= 0x30FA) ||
           (cp >= 0x30FC && cp <= 0x30FF) ||
           (cp >= 0x31F0 && cp <= 0x31FF) ||    // Katakana phonetic extensions
           (cp >= 0xFF66 && cp <= 0xFF9F) ||    // Halfwidth Katakana
           (cp >= 0xAC00 && cp <= 0xD7AF) ||    // Hangul syllables
           (cp >= 0x1100 && cp <= 0x11FF) ||    // Hangul Jamo
           (cp >= 0x3130 && cp <= 0x318F);      // Hangul compatibility Jamo
}

size_t DecodeUtf8(const char* p, const char* end, uint32_t* cp) {
    constexpr uint32_t kInvalid = 0xFFFFFFFFu;
    *cp = kInvalid;
    if (p >= end) return 1;
    const auto b0 = static_cast<unsigned char>(p[0]);
    if (b0 < 0x80) {
        *cp = b0;
        return 1;
    }
    size_t need = 0;
    uint32_t v = 0;
    uint32_t min = 0;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        need = 1;
        v = b0 & 0x1Fu;
        min = 0x80;
    } else if (b0 >= 0xE0 && b0 <= 0xEF) {
        need = 2;
        v = b0 & 0x0Fu;
        min = 0x800;
    } else if (b0 >= 0xF0 && b0 <= 0xF4) {
        need = 3;
        v = b0 & 0x07u;
        min = 0x10000;
    } else {
        return 1;
    }
    if (static_cast<size_t>(end - p) < need + 1) return 1;
    for (size_t i = 1; i <= need; ++i) {
        const auto b = static_cast<unsigned char>(p[i]);
        if ((b & 0xC0) != 0x80) return 1;
        v = (v << 6) | (b & 0x3Fu);
    }
    if (v < min || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) return 1;
    *cp = v;
    return need + 1;
}

Status RegisterCjkFts5Tokenizer(sqlite3* db) {
    if (db == nullptr) return Status::InvalidArgument("RegisterCjkFts5Tokenizer: null db");
    fts5_api* api = GetFts5Api(db);
    if (api == nullptr) {
        return Status::Internal("FTS5 is not available on this SQLite connection");
    }
    // Idempotent: a connection registers the name once.
    fts5_tokenizer existing{};
    void* existing_user = nullptr;
    if (api->xFindTokenizer(api, kCjkTokenizerName, &existing_user, &existing) == SQLITE_OK) {
        return Status::Ok();
    }
    fts5_tokenizer impl{CjkCreate, CjkDelete, CjkTokenize};
    int rc = api->xCreateTokenizer(api, kCjkTokenizerName, api, &impl, nullptr);
    if (rc != SQLITE_OK) {
        return Status::Internal(std::string("registering FTS5 tokenizer '") +
                                kCjkTokenizerName + "' failed: " + std::to_string(rc));
    }
    return Status::Ok();
}

void EnsureCjkFts5TokenizerAutoExtension() {
    static std::once_flag once;
    std::call_once(once, [] {
        sqlite3_auto_extension(reinterpret_cast<void (*)()>(&AutoExtensionInit));
    });
}

}  // namespace cortrix::store
