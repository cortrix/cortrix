#pragma once
// FTS5 tokenizer for the block-level full-text table (blocks_fts).
//
// `cortrix_cjk` wraps SQLite's built-in `unicode61`. Text without any CJK
// character is tokenized by `unicode61` unchanged. A run of consecutive CJK
// characters (Han, kana, Hangul) is tokenized as character bigrams:
//   - document mode: every character as a unigram, immediately followed by the
//     bigram that starts at it (FTS5_TOKEN_COLOCATED, same position);
//   - query mode: the overlapping bigrams only (a unigram when the run has one
//     character), so a quoted multi-character phrase matches the same substring
//     in the stored text.

#include <cstddef>
#include <cstdint>
#include <string>

#include "cortrix/common/status.h"

struct sqlite3;

namespace cortrix::store {

/// Name the tokenizer is registered under and used in DDL (`tokenize='...'`).
inline constexpr char kCjkTokenizerName[] = "cortrix_cjk";

/// True for code points the tokenizer treats as CJK (Han, kana, Hangul, and the
/// iteration marks U+3005-3007). Everything else is handled by `unicode61`,
/// including the punctuation inside the Katakana block (U+30A0, U+30FB), which
/// therefore ends a run like any other punctuation.
bool IsCjkCodePoint(uint32_t cp);

/// Decode one UTF-8 sequence at `p` (bounded by `end`). Returns the sequence
/// length in bytes (>= 1) and stores the code point in `cp`. Invalid, truncated,
/// overlong or surrogate input yields length 1 and `cp` = 0xFFFFFFFF.
size_t DecodeUtf8(const char* p, const char* end, uint32_t* cp);

/// Register `cortrix_cjk` on `db`. Idempotent. Needs FTS5 compiled in.
Status RegisterCjkFts5Tokenizer(sqlite3* db);

/// Make every connection opened afterwards register `cortrix_cjk` automatically
/// (sqlite3_auto_extension, once per process). Safe to call from any thread.
void EnsureCjkFts5TokenizerAutoExtension();

}  // namespace cortrix::store
