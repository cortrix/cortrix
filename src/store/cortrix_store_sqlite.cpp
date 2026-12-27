#include <cstdint>
#include "cortrix/store/cortrix_store_sqlite.h"
#include "cortrix/store/per_unit_schema_ddl.h"  // [D3.5-B] kPerUnitFrameworkDdl (single DDL SoT)
#include "cortrix/store/fts5_cjk_tokenizer.h"    // cortrix_cjk tokenizer for blocks_fts
#include "cortrix/store/f34_schema_provider.h"  // [A unified-blocks] standalone child cols + parents
#include "cortrix/store/doc_status_lookup.h"    // HiddenDocPredicate (BM25's visibility)
#include "cortrix/common/doc_title.h"  // RealDocTitle
#include "cortrix/logging/logging.h"
#include <sqlite3.h>
#include <algorithm>
#include <cctype>
#include <unordered_set>
#include <vector>
#include "cortrix/id/ulid.h"   // id::GenerateUlid (doc_id ULID mint, D-I6)
#include "cortrix/id/types.h"  // id::ToSqliteInt (block_id uint64 → int64, D3.5 wire⑤)

namespace cortrix {

namespace {

const char* kDocStatusToString[] = {"pending", "processing", "ready",
                                    "error", "stale", "deleting", "deleted"};

const char* DocStatusStr(DocStatus s) {
    int idx = static_cast<int>(s);
    if (idx >= 0 && idx <= 6) return kDocStatusToString[idx];
    return "pending";
}

DocStatus DocStatusFromStr(const char* s) {
    if (!s) return DocStatus::kPending;
    if (std::strcmp(s, "processing") == 0) return DocStatus::kProcessing;
    if (std::strcmp(s, "ready") == 0) return DocStatus::kReady;
    if (std::strcmp(s, "error") == 0) return DocStatus::kError;
    if (std::strcmp(s, "stale") == 0) return DocStatus::kStale;
    if (std::strcmp(s, "deleting") == 0) return DocStatus::kDeleting;
    if (std::strcmp(s, "deleted") == 0) return DocStatus::kDeleted;
    return DocStatus::kPending;
}

// Helper to safely get text from sqlite3_column_text (handles NULL)
std::string ColText(sqlite3_stmt* stmt, int col) {
    const char* t = reinterpret_cast<const char*>(sqlite3_column_text(stmt, col));
    return t ? std::string(t) : std::string();
}

bool ColumnExists(sqlite3* db, const char* table, const char* column) {
    if (db == nullptr) return false;
    const std::string sql = "PRAGMA table_info(" + std::string(table) + ")";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    bool exists = false;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char* name = sqlite3_column_text(stmt, 1);
        if (name != nullptr && std::string(reinterpret_cast<const char*>(name)) == column) {
            exists = true;
            break;
        }
    }
    sqlite3_finalize(stmt);
    return exists;
}

void ReadDocFromStmt(sqlite3_stmt* stmt, CortrixDoc& doc) {
    doc.doc_id           = ColText(stmt, 0);
    doc.source_type      = ColText(stmt, 1);
    doc.source_path      = ColText(stmt, 2);
    doc.source_ref       = ColText(stmt, 3);
    doc.content_hash     = ColText(stmt, 4);
    doc.file_size        = sqlite3_column_int64(stmt, 5);
    doc.mime_type        = ColText(stmt, 6);
    doc.status           = DocStatusFromStr(ColText(stmt, 7).c_str());
    doc.error_message    = ColText(stmt, 8);
    doc.processing_level = sqlite3_column_int(stmt, 9);
    doc.block_count      = sqlite3_column_int64(stmt, 10);
    doc.chunk_strategy   = ColText(stmt, 11);
    doc.created_at       = ColText(stmt, 12);
    doc.updated_at       = ColText(stmt, 13);
    doc.processed_at     = ColText(stmt, 14);
    doc.cdc_schema       = ColText(stmt, 15);
    doc.cdc_position     = ColText(stmt, 16);
    doc.cdc_last_sync    = ColText(stmt, 17);
    doc.title            = ColText(stmt, 18);
    doc.language         = ColText(stmt, 19);
    doc.metadata_json    = ColText(stmt, 20);
}

}  // namespace

// --- FTS5 Query Sanitization (M-SEC-001) ---

std::string SanitizeFts5Query(const std::string& raw_query) {
    if (raw_query.empty()) return {};

    std::string sanitized;
    sanitized.reserve(raw_query.size() + 32);

    size_t i = 0;
    bool first_token = true;

    while (i < raw_query.size()) {
        // Skip whitespace
        while (i < raw_query.size() && (raw_query[i] == ' ' || raw_query[i] == '\t'
               || raw_query[i] == '\n' || raw_query[i] == '\r')) {
            ++i;
        }
        if (i >= raw_query.size()) break;

        // Extract a token (non-whitespace run)
        size_t start = i;
        while (i < raw_query.size() && raw_query[i] != ' ' && raw_query[i] != '\t'
               && raw_query[i] != '\n' && raw_query[i] != '\r') {
            ++i;
        }

        std::string token = raw_query.substr(start, i - start);

        // Skip tokens that are purely FTS5 syntax characters (* ^ etc.)
        // but keep actual word tokens
        bool has_alnum = false;
        for (char c : token) {
            // Consider UTF-8 multi-byte chars (high bit set) as valid content
            if (std::isalnum(static_cast<unsigned char>(c)) || (static_cast<unsigned char>(c) > 127)) {
                has_alnum = true;
                break;
            }
        }
        if (!has_alnum) continue;

        // Escape any double quotes within the token by doubling them
        std::string escaped;
        escaped.reserve(token.size() + 4);
        for (char c : token) {
            if (c == '"') {
                escaped += '"';  // FTS5 escapes " by doubling it inside quoted string
            }
            escaped += c;
        }

        if (!first_token) {
            // OR-join (D6): FTS5 treats a bare space between terms as implicit
            // AND, so a natural-language query required every token to co-occur
            // inside ONE block — the BM25 route returned zero rows on ~98% of
            // benchmark queries. OR restores bag-of-words BM25 (rank still
            // rewards blocks matching more/rarer terms); every token stays
            // quoted, so user-supplied operator words remain literals (M-SEC-001).
            sanitized += " OR ";
        }
        // Wrap token in double quotes to force literal matching
        sanitized += '"';
        sanitized += escaped;
        sanitized += '"';
        first_token = false;
    }

    return sanitized;
}

// The owns-db constructors open the connection later in Open(); blocks_fts needs the
// cortrix_cjk tokenizer on every connection, so make sure the process registers it
// for connections opened from here on.
CortrixStoreSqlite::CortrixStoreSqlite(const std::string& db_path)
    : db_path_(db_path), owns_db_(true) {
    store::EnsureCjkFts5TokenizerAutoExtension();
}

CortrixStoreSqlite::CortrixStoreSqlite(const std::string& db_path, OpenOptions options)
    : db_path_(db_path), owns_db_(true), opts_(options) {
    store::EnsureCjkFts5TokenizerAutoExtension();
}

// D-I1.bis: borrowed-connection view, single-threaded contexts ONLY (F05
// load-time tooling + tests; see header). We do NOT own the conn — Open()
// skips sqlite3_open, Close()/dtor skip sqlite3_close. db_path_ is a label
// only (for logs). PRAGMAs were already applied by the conn's owner.
CortrixStoreSqlite::CortrixStoreSqlite(sqlite3* external_conn)
    : db_path_("<external-conn>"), db_(external_conn), owns_db_(false) {
    // The borrowed handle may predate the auto-extension; register on it directly.
    if (db_ != nullptr) (void)store::RegisterCjkFts5Tokenizer(db_);
}

// Testing seam (F23 §4.5, SetFailNextOps): consume one pending fault, if any.
// Production leaves fail_next_ops_ at 0, making this a single relaxed load.
bool CortrixStoreSqlite::TryConsumeOpFault() {
    int pending = fail_next_ops_.load(std::memory_order_relaxed);
    while (pending > 0) {
        if (fail_next_ops_.compare_exchange_weak(pending, pending - 1,
                                                 std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

CortrixStoreSqlite::~CortrixStoreSqlite() {
    Close();
}

int CortrixStoreSqlite::Open() {
    std::lock_guard<std::mutex> lock(mu_);

    if (owns_db_) {
        if (db_) return 0;  // already open (owns mode)

        // Use FULLMUTEX for defense-in-depth: both app-level mu_ and SQLite's
        // internal mutex protect concurrent access.  Avoids heap corruption seen
        // when many CortrixStoreSqlite instances are created/destroyed rapidly
        // in the same process (e.g., unit-test runners).  (SEG-001)
        int rc = sqlite3_open_v2(db_path_.c_str(), &db_,
                                 SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                                 nullptr);
        if (rc != SQLITE_OK) {
            const std::string error = db_ ? sqlite3_errmsg(db_) : "unknown SQLite error";
            CORTRIX_LOG_ERROR("store", "Failed to open SQLite: {} ({})", db_path_, error);
            // sqlite3_open_v2 may return a non-null handle on failure. It still
            // owns allocations and must be closed before the pointer is cleared.
            if (db_) sqlite3_close(db_);
            db_ = nullptr;
            return -1;
        }

        if (ExecutePragma() != 0) {
            CORTRIX_LOG_WARN("store", "PRAGMA setup had issues for {}", db_path_);
        }
    } else {
        // D-I1 external-conn mode: the handle was injected at construction and is
        // owned by the F05 SqliteConn (PRAGMAs already applied there, F05 §7.3).
        // A null handle here is a wiring bug.
        if (!db_) {
            CORTRIX_LOG_ERROR("store", "External-conn store Open() with null handle");
            return -1;
        }
    }

    // [D3.5-B] Per-Unit schema: production units are migrated ONCE at F05 load
    // time (F09SchemaProvider via SchemaMigrator::MigrateUnit), so the per-facade
    // production connection passes run_schema_ddl=false (D-I1.bis). The standalone
    // owns-db path has no migrator and still builds the framework schema here
    // (same kPerUnitFrameworkDdl source → byte-identical schema).
    if (owns_db_ && opts_.run_schema_ddl && CreateTables() != 0) {
        CORTRIX_LOG_ERROR("store", "Failed to create tables for {}", db_path_);
        sqlite3_close(db_);
        db_ = nullptr;
        return -1;
    }

    // RecoverCrashedDocs (processing→pending reset + delete partial blocks) is a
    // one-shot *startup* recovery — per-request it would be unsafe (a concurrent
    // request mid-processing a doc would be mis-detected as crashed and rolled
    // back). Production runs it ONCE at F05 load time (single-threaded, before
    // any request; namespace_pool assembly step 8b, D-I1.bis), so the per-facade
    // connection passes run_crash_recovery=false. Standalone keeps it in Open().
    if (owns_db_ && opts_.run_crash_recovery) {
        RecoverCrashedDocs();
    }

    return 0;
}

int CortrixStoreSqlite::Close() {
    std::lock_guard<std::mutex> lock(mu_);
    if (owns_db_ && db_) {
        sqlite3_close(db_);
    }
    // External mode: just drop the borrowed pointer; the F05 SqliteConn owns the
    // handle and closes it when the bundle is released.
    db_ = nullptr;
    return 0;
}

// D3.5 F03/F07: hand back the underlying connection (owned or borrowed) for the
// SPC write path's enrichment persistence. No lock: the caller uses it sequentially
// inside the per-NS F25 write (same discipline as the §9.4 rollback callback, which
// also captures and uses the bare handle); returning the pointer races with nothing.
sqlite3* CortrixStoreSqlite::db_handle() { return db_; }

CortrixStoreSqlite::ColumnProbe CortrixStoreSqlite::DeletedFromStatusColumnLocked() {
    if (has_deleted_from_status_.has_value()) {
        return *has_deleted_from_status_ ? ColumnProbe::kPresent : ColumnProbe::kAbsent;
    }
    if (db_ == nullptr) return ColumnProbe::kUnknown;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "PRAGMA table_info(documents)", -1, &stmt, nullptr) !=
        SQLITE_OK) {
        return ColumnProbe::kUnknown;
    }
    bool present = false;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const unsigned char* name = sqlite3_column_text(stmt, 1);
        if (name != nullptr &&
            std::string(reinterpret_cast<const char*>(name)) == "deleted_from_status") {
            present = true;
            break;
        }
    }
    sqlite3_finalize(stmt);
    if (!present && rc != SQLITE_DONE) return ColumnProbe::kUnknown;  // not cached
    has_deleted_from_status_ = present;
    return present ? ColumnProbe::kPresent : ColumnProbe::kAbsent;
}

int CortrixStoreSqlite::doc_retire_older_versions(const std::string& keep_doc_id,
                                                  int64_t now_ms, int64_t* retired) {
    if (retired) *retired = 0;
    if (TryConsumeOpFault()) return -1;  // testing seam (SetFailNextOps)
    std::lock_guard<std::mutex> lock(mu_);
    return RetireOlderVersionsLocked(keep_doc_id, now_ms, retired);
}

int CortrixStoreSqlite::RetireOlderVersionsLocked(const std::string& keep_doc_id,
                                                  int64_t now_ms, int64_t* retired) {
    // Every live row of the keep row's source that sorts before it in the order the
    // source lookup uses (created_at, then doc_id). Newer rows are left alone, so a
    // version that finishes late never retires one uploaded after it. Only the two
    // producers whose repeated source is a new version of the same document retire:
    // a keep row of any other type matches nothing.
    const bool marker = DeletedFromStatusColumnLocked() == ColumnProbe::kPresent;
    const std::string sql =
        std::string("UPDATE documents SET ") +
        (marker ? "deleted_from_status = status, " : "") +
        "status = 'deleted', deleted_at = ?1, "
        "updated_at = strftime('%Y-%m-%dT%H:%M:%fZ','now') "
        "WHERE doc_id IN ("
        "  SELECT d.doc_id FROM documents d JOIN documents k ON k.doc_id = ?2"
        "    AND k.source_type IN ('http_upload', 'watch_dir')"
        "  WHERE d.source_type = k.source_type AND d.source_path = k.source_path"
        "    AND d.status != 'deleted'"
        "    AND (d.created_at < k.created_at"
        "         OR (d.created_at = k.created_at AND d.doc_id < k.doc_id))) "
        "RETURNING doc_id";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_retire_older_versions prepare: {}",
                          sqlite3_errmsg(db_));
        return -1;
    }
    sqlite3_bind_int64(stmt, 1, now_ms);
    sqlite3_bind_text(stmt, 2, keep_doc_id.c_str(), -1, SQLITE_TRANSIENT);
    int64_t n = 0;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) ++n;
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        CORTRIX_LOG_ERROR("store", "doc_retire_older_versions step: {}",
                          sqlite3_errmsg(db_));
        return -1;
    }
    if (retired) *retired = n;
    return 0;
}

int CortrixStoreSqlite::doc_publish_version(const std::string& doc_id, int64_t now_ms,
                                            int64_t* retired, const std::string& ready_message) {
    if (retired) *retired = 0;
    if (TryConsumeOpFault()) return -1;  // testing seam (SetFailNextOps)
    std::lock_guard<std::mutex> lock(mu_);

    // The ready write and the retirement commit together or not at all, so a failure
    // or a crash never leaves two ready versions of one source. A BEGIN that fails
    // (after the busy timeout, or inside a transaction someone else left open) leaves
    // any such transaction alone.
    char* err = nullptr;
    if (sqlite3_exec(db_, "BEGIN IMMEDIATE", nullptr, nullptr, &err) != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_publish_version BEGIN: {}", err ? err : "unknown");
        sqlite3_free(err);
        return -1;
    }
    // Some errors end the transaction themselves; roll back only one still open.
    auto rollback = [this] {
        if (sqlite3_get_autocommit(db_) == 0) {
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        }
    };
    // The ready message (a caveat such as a page-limit warning) commits with the
    // status, so no reader sees the document ready without it.
    const int urc = UpdateStatusLocked(doc_id, DocStatus::kReady, ready_message);
    if (urc != 0) {
        rollback();
        return urc;  // -2: missing or deleted, -1: error; nothing is applied either way
    }
    int64_t n = 0;
    if (RetireOlderVersionsLocked(doc_id, now_ms, &n) != 0) {
        rollback();
        return -1;
    }
    if (sqlite3_exec(db_, "COMMIT", nullptr, nullptr, &err) != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_publish_version COMMIT: {}", err ? err : "unknown");
        sqlite3_free(err);
        rollback();
        return -1;
    }
    if (retired) *retired = n;
    return 0;
}

int CortrixStoreSqlite::doc_withdraw_version(const std::string& doc_id, int64_t now_ms,
                                             const std::string& error_message) {
    if (TryConsumeOpFault()) return -1;  // testing seam (SetFailNextOps)
    std::lock_guard<std::mutex> lock(mu_);

    // Inside a transaction someone else left open, this change would be lost with that
    // transaction while the caller acts on it.
    if (sqlite3_get_autocommit(db_) == 0) {
        CORTRIX_LOG_ERROR("store", "doc_withdraw_version: the connection is inside a "
                                   "transaction");
        return -1;
    }
    // One statement, so its checks and its write run under the same write lock: the row
    // is a version of an uploaded or watched file that is neither deleted nor ready, and
    // a version of its source that sorts before it (as in the retirement) is live.
    // RETURNING says whether the row changed; it counts once the statement has finished.
    const bool marker = DeletedFromStatusColumnLocked() == ColumnProbe::kPresent;
    const std::string sql =
        std::string("UPDATE documents SET ") +
        (marker ? "deleted_from_status = status, " : "") +
        "status = 'deleted', deleted_at = ?2, error_message = ?3, "
        "updated_at = strftime('%Y-%m-%dT%H:%M:%fZ','now') "
        "WHERE doc_id = ?1 AND status NOT IN ('deleted', 'ready')"
        "  AND source_type IN ('http_upload', 'watch_dir')"
        "  AND EXISTS (SELECT 1 FROM documents d"
        "    WHERE d.source_type = documents.source_type"
        "      AND d.source_path = documents.source_path"
        "      AND d.doc_id != documents.doc_id AND d.status != 'deleted'"
        "      AND (d.created_at < documents.created_at"
        "           OR (d.created_at = documents.created_at"
        "               AND d.doc_id < documents.doc_id))) "
        "RETURNING doc_id";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_withdraw_version prepare: {}", sqlite3_errmsg(db_));
        return -1;
    }
    sqlite3_bind_text(stmt, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, now_ms);
    sqlite3_bind_text(stmt, 3, error_message.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    const bool withdrawn = (rc == SQLITE_ROW);
    if (withdrawn) rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        CORTRIX_LOG_ERROR("store", "doc_withdraw_version step: {}", sqlite3_errmsg(db_));
        return -1;
    }
    return withdrawn ? 0 : -2;
}

int CortrixStoreSqlite::doc_restore_unless_superseded(const std::string& doc_id) {
    if (TryConsumeOpFault()) return -1;  // testing seam (SetFailNextOps)
    std::lock_guard<std::mutex> lock(mu_);

    // doc_restore's write, guarded in the same statement on no other row of the source
    // being live. The check and the write run under one write lock, so a version that
    // another connection commits either refuses this restore or comes after it.
    const bool marker = DeletedFromStatusColumnLocked() == ColumnProbe::kPresent;
    const std::string sql =
        std::string("UPDATE documents SET status = 'ready', deleted_at = NULL, ") +
        (marker ? "deleted_from_status = NULL, " : "") +
        "updated_at = strftime('%Y-%m-%dT%H:%M:%fZ','now') "
        "WHERE doc_id = ?1 AND status = 'deleted'"
        "  AND NOT EXISTS (SELECT 1 FROM documents o"
        "    WHERE o.source_type = documents.source_type"
        "      AND o.source_path = documents.source_path"
        "      AND o.doc_id != documents.doc_id AND o.status != 'deleted') "
        "RETURNING doc_id";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_restore_unless_superseded prepare: {}",
                          sqlite3_errmsg(db_));
        return -1;
    }
    sqlite3_bind_text(stmt, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    const bool restored = (rc == SQLITE_ROW);
    if (restored) rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        CORTRIX_LOG_ERROR("store", "doc_restore_unless_superseded step: {}",
                          sqlite3_errmsg(db_));
        return -1;
    }
    return restored ? 0 : -2;
}

int CortrixStoreSqlite::doc_get_deleted_from_status(const std::string& doc_id,
                                                    std::optional<std::string>* out) {
    if (out) out->reset();
    if (TryConsumeOpFault()) return -1;  // testing seam (SetFailNextOps)
    std::lock_guard<std::mutex> lock(mu_);

    switch (DeletedFromStatusColumnLocked()) {
        case ColumnProbe::kUnknown:
            return -1;  // cannot tell; the caller refuses rather than guesses
        case ColumnProbe::kAbsent:
            return 0;   // a store created before the column records nothing
        case ColumnProbe::kPresent:
            break;
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT deleted_from_status FROM documents WHERE doc_id = ?",
                           -1, &stmt, nullptr) != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_get_deleted_from_status prepare: {}",
                          sqlite3_errmsg(db_));
        return -1;
    }
    sqlite3_bind_text(stmt, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(stmt);
    int result = -1;
    if (rc == SQLITE_ROW) {
        const unsigned char* v = sqlite3_column_text(stmt, 0);
        if (v != nullptr && out) *out = std::string(reinterpret_cast<const char*>(v));
        result = 0;
    } else if (rc == SQLITE_DONE) {
        result = -2;
    }
    sqlite3_finalize(stmt);
    return result;
}

int CortrixStoreSqlite::doc_get_deleted_at(const std::string& doc_id,
                                           std::optional<int64_t>* out) {
    if (out) out->reset();
    if (TryConsumeOpFault()) return -1;  // testing seam (SetFailNextOps)
    std::lock_guard<std::mutex> lock(mu_);

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT deleted_at FROM documents WHERE doc_id = ?", -1,
                           &stmt, nullptr) != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_get_deleted_at prepare: {}", sqlite3_errmsg(db_));
        return -1;
    }
    sqlite3_bind_text(stmt, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(stmt);
    int result = -1;
    if (rc == SQLITE_ROW) {
        if (sqlite3_column_type(stmt, 0) != SQLITE_NULL && out) {
            *out = static_cast<int64_t>(sqlite3_column_int64(stmt, 0));
        }
        result = 0;
    } else if (rc == SQLITE_DONE) {
        result = -2;
    }
    sqlite3_finalize(stmt);
    return result;
}

void CortrixStoreSqlite::EnsureScoreColumnCacheLocked() {
    if (score_columns_checked_) return;
    has_enriched_score_ = ColumnExists(db_, "blocks", "enriched_score");
    has_semantic_score_ = ColumnExists(db_, "blocks", "semantic_score");
    score_columns_checked_ = true;
}

ScoreSignals CortrixStoreSqlite::LoadBlockScoreSignalsLocked(uint64_t block_id) {
    ScoreSignals signals;
    EnsureScoreColumnCacheLocked();
    if (db_ == nullptr || (!has_enriched_score_ && !has_semantic_score_)) return signals;

    std::string cols;
    if (has_enriched_score_) cols += "enriched_score";
    if (has_semantic_score_) {
        if (!cols.empty()) cols += ", ";
        cols += "semantic_score";
    }

    const std::string sql = "SELECT " + cols + " FROM blocks WHERE block_id = ?1 LIMIT 1";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        return signals;
    }
    sqlite3_bind_int64(stmt, 1, id::ToSqliteInt(block_id));
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        int col = 0;
        if (has_enriched_score_) {
            if (sqlite3_column_type(stmt, col) != SQLITE_NULL) {
                signals.enriched_score = static_cast<float>(sqlite3_column_double(stmt, col));
            }
            ++col;
        }
        if (has_semantic_score_) {
            if (sqlite3_column_type(stmt, col) != SQLITE_NULL) {
                signals.semantic_score = static_cast<float>(sqlite3_column_double(stmt, col));
            }
            ++col;
        }
    }
    sqlite3_finalize(stmt);
    return signals;
}

int CortrixStoreSqlite::ExecutePragma() {
    const char* pragmas[] = {
        // busy_timeout FIRST: it only guards statements that run AFTER it. A
        // fresh db's WAL conversion takes an exclusive lock, so concurrent
        // first-opens (per-facade connections, D-I1.bis) would fail immediately
        // with "database is locked" if journal_mode ran before the timeout.
        "PRAGMA busy_timeout = 5000",
        // auto_vacuum BEFORE journal_mode: the setting only takes effect if it
        // runs before the database file is initialized, and on a fresh db the
        // WAL conversion writes the header. With auto_vacuum last (the old
        // order) the pragma was silently a no-op and every store db ended up
        // auto_vacuum=NONE. Existing dbs keep NONE (changing them needs a full
        // VACUUM, deliberately not done at open).
        "PRAGMA auto_vacuum = INCREMENTAL",
        "PRAGMA journal_mode = WAL",
        "PRAGMA synchronous = NORMAL",
        "PRAGMA cache_size = -8000",
        "PRAGMA mmap_size = 268435456",
        "PRAGMA foreign_keys = ON",
    };
    for (const char* sql : pragmas) {
        char* err = nullptr;
        int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &err);
        if (rc != SQLITE_OK) {
            CORTRIX_LOG_WARN("store", "PRAGMA failed: {} - {}", sql, err ? err : "unknown");
            sqlite3_free(err);
        }
    }
    return 0;
}

int CortrixStoreSqlite::CreateTables() {
    // [D3.5-B] Single DDL SoT shared with F09SchemaProvider (production MigrateUnit
    // path). This method now serves only the standalone owns-db path (see Open()).
    const char* ddl = store::kPerUnitFrameworkDdl;

    char* err = nullptr;
    int rc = sqlite3_exec(db_, ddl, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "DDL failed: {}", err ? err : "unknown");
        sqlite3_free(err);
        return -1;
    }
    // [A unified-blocks] Standalone fidelity: production builds the blocks child
    // columns (child_id/parent_id/token_count/parent_offset) + parents table via
    // F34SchemaProvider in MigrateUnit; the owns-db path has no migrator, so apply
    // the same store-layer provider here so block_insert/block_get (which carry the
    // A columns) match production. F35/F40 columns (contextualized/sparse_vec) are
    // not carried by CortrixBlock/block_insert, so they are intentionally not applied
    // here (added in production MigrateUnit; would be a store→spc/retrieval layering
    // violation to apply from the store).
    store::F34SchemaProvider f34;
    if (Status s = f34.Migrate(db_, 0, 1); !s.ok()) {
        CORTRIX_LOG_ERROR("store", "F34 schema (standalone): {}", s.message());
        return -1;
    }
    return 0;
}

// --- Document CRUD ---

int CortrixStoreSqlite::doc_create(CortrixDoc& doc) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    // D-I6: mint the doc_id ULID at the app layer (no rowid). The INSERT carries
    // doc_id explicitly, appended last so existing bind indices stay unchanged.
    if (doc.doc_id.empty()) doc.doc_id = id::GenerateUlid();

    const char* sql = R"SQL(
        INSERT INTO documents (source_type, source_path, source_ref, content_hash,
            file_size, mime_type, status, error_message, processing_level, block_count,
            chunk_strategy, processed_at, cdc_schema, cdc_position, cdc_last_sync,
            title, language, metadata_json, doc_id)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
    )SQL";

    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_create prepare: {}", sqlite3_errmsg(db_));
        return -1;
    }

    sqlite3_bind_text(stmt, 1, doc.source_type.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, doc.source_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, doc.source_ref.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, doc.content_hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 5, doc.file_size);
    sqlite3_bind_text(stmt, 6, doc.mime_type.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 7, DocStatusStr(doc.status), -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 8, doc.error_message.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 9, doc.processing_level);
    sqlite3_bind_int64(stmt, 10, doc.block_count);
    sqlite3_bind_text(stmt, 11, doc.chunk_strategy.c_str(), -1, SQLITE_TRANSIENT);
    if (doc.processed_at.empty()) {
        sqlite3_bind_null(stmt, 12);
    } else {
        sqlite3_bind_text(stmt, 12, doc.processed_at.c_str(), -1, SQLITE_TRANSIENT);
    }
    // CDC fields (13-15): bind NULL if empty
    if (doc.cdc_schema.empty()) {
        sqlite3_bind_null(stmt, 13);
    } else {
        sqlite3_bind_text(stmt, 13, doc.cdc_schema.c_str(), -1, SQLITE_TRANSIENT);
    }
    if (doc.cdc_position.empty()) {
        sqlite3_bind_null(stmt, 14);
    } else {
        sqlite3_bind_text(stmt, 14, doc.cdc_position.c_str(), -1, SQLITE_TRANSIENT);
    }
    if (doc.cdc_last_sync.empty()) {
        sqlite3_bind_null(stmt, 15);
    } else {
        sqlite3_bind_text(stmt, 15, doc.cdc_last_sync.c_str(), -1, SQLITE_TRANSIENT);
    }
    sqlite3_bind_text(stmt, 16, doc.title.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 17, doc.language.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 18, doc.metadata_json.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 19, doc.doc_id.c_str(), -1, SQLITE_TRANSIENT);  // D-I6 ULID

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        CORTRIX_LOG_ERROR("store", "doc_create step: {}", sqlite3_errmsg(db_));
        sqlite3_finalize(stmt);
        return -1;
    }

    // doc.doc_id was minted above (TEXT PK — no last_insert_rowid).
    sqlite3_finalize(stmt);

    // Read back created_at and updated_at
    const char* read_sql = "SELECT created_at, updated_at FROM documents WHERE doc_id = ?";
    sqlite3_stmt* read_stmt = nullptr;
    rc = sqlite3_prepare_v2(db_, read_sql, -1, &read_stmt, nullptr);
    if (rc == SQLITE_OK) {
        sqlite3_bind_text(read_stmt, 1, doc.doc_id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(read_stmt) == SQLITE_ROW) {
            doc.created_at = ColText(read_stmt, 0);
            doc.updated_at = ColText(read_stmt, 1);
        }
        sqlite3_finalize(read_stmt);
    }

    return 0;
}

int CortrixStoreSqlite::doc_get(const std::string& doc_id, CortrixDoc& doc) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    const char* sql = R"SQL(
        SELECT doc_id, source_type, source_path, source_ref, content_hash,
               file_size, mime_type, status, error_message, processing_level,
               block_count, chunk_strategy, created_at, updated_at, processed_at,
               cdc_schema, cdc_position, cdc_last_sync,
               title, language, metadata_json
        FROM documents WHERE doc_id = ?
    )SQL";

    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_get prepare: {}", sqlite3_errmsg(db_));
        return -1;
    }

    sqlite3_bind_text(stmt, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        ReadDocFromStmt(stmt, doc);
        sqlite3_finalize(stmt);
        return 0;
    }

    sqlite3_finalize(stmt);
    return -2;  // not found
}

int CortrixStoreSqlite::doc_set_title_if_unset(const std::string& doc_id,
                                               const std::string& title) {
    if (TryConsumeOpFault()) return -1;  // testing seam
    if (title.empty()) return -2;
    std::lock_guard<std::mutex> lock(mu_);

    sqlite3_stmt* sel = nullptr;
    if (sqlite3_prepare_v2(db_,
            "SELECT COALESCE(title, ''), COALESCE(source_path, '') FROM documents "
            "WHERE doc_id = ?", -1, &sel, nullptr) != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_set_title_if_unset prepare: {}", sqlite3_errmsg(db_));
        return -1;
    }
    sqlite3_bind_text(sel, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT);
    const int src = sqlite3_step(sel);
    if (src != SQLITE_ROW) {
        sqlite3_finalize(sel);
        return src == SQLITE_DONE ? -2 : -1;
    }
    const std::string stored = ColText(sel, 0);
    const std::string source_path = ColText(sel, 1);
    sqlite3_finalize(sel);
    if (!RealDocTitle(stored, source_path).empty()) return -2;

    // Compare-and-set on the value just read: a write from another connection in
    // between leaves the row alone.
    sqlite3_stmt* upd = nullptr;
    if (sqlite3_prepare_v2(db_,
            "UPDATE documents SET title = ? WHERE doc_id = ? AND COALESCE(title, '') = ?",
            -1, &upd, nullptr) != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_set_title_if_unset prepare: {}", sqlite3_errmsg(db_));
        return -1;
    }
    sqlite3_bind_text(upd, 1, title.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(upd, 2, doc_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(upd, 3, stored.c_str(), -1, SQLITE_TRANSIENT);
    const int urc = sqlite3_step(upd);
    sqlite3_finalize(upd);
    if (urc != SQLITE_DONE) {
        CORTRIX_LOG_ERROR("store", "doc_set_title_if_unset step: {}", sqlite3_errmsg(db_));
        return -1;
    }
    return sqlite3_changes(db_) > 0 ? 0 : -2;
}

int CortrixStoreSqlite::doc_summary_blocks_get(const std::vector<std::string>& doc_ids,
                                               std::vector<DocSummaryRow>* out) {
    if (!out) return -1;
    out->clear();
    if (TryConsumeOpFault()) return -1;  // testing seam
    std::lock_guard<std::mutex> lock(mu_);

    constexpr size_t kBatch = 200;
    for (size_t at = 0; at < doc_ids.size(); at += kBatch) {
        const size_t n = std::min(kBatch, doc_ids.size() - at);
        std::string sql =
            "SELECT doc_id, block_id, COALESCE(content_text, ''), COALESCE(metadata_json, '') "
            "FROM blocks WHERE block_type = 17 AND doc_id IN (?";
        for (size_t i = 1; i < n; ++i) sql += ",?";
        sql += ") ORDER BY doc_id, block_id";

        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            CORTRIX_LOG_ERROR("store", "doc_summary_blocks_get prepare: {}", sqlite3_errmsg(db_));
            out->clear();
            return -1;
        }
        for (size_t i = 0; i < n; ++i) {
            sqlite3_bind_text(stmt, static_cast<int>(i + 1), doc_ids[at + i].c_str(), -1,
                              SQLITE_TRANSIENT);
        }
        int rc;
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            DocSummaryRow row;
            row.doc_id = ColText(stmt, 0);
            row.block_id = static_cast<uint64_t>(sqlite3_column_int64(stmt, 1));
            row.content_text = ColText(stmt, 2);
            row.metadata_json = ColText(stmt, 3);
            out->push_back(std::move(row));
        }
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) {
            CORTRIX_LOG_ERROR("store", "doc_summary_blocks_get step failed");
            out->clear();
            return -1;
        }
    }
    return 0;
}

int CortrixStoreSqlite::doc_update_status(const std::string& doc_id, DocStatus status,
                                          const std::string& error_message) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);
    return UpdateStatusLocked(doc_id, status, error_message);
}

int CortrixStoreSqlite::UpdateStatusLocked(const std::string& doc_id, DocStatus status,
                                           const std::string& error_message) {
    // A soft-deleted row stays deleted: a status write from a task that was still
    // running when its document was deleted, or retired by a newer version, must
    // not bring it back. RETURNING says whether this statement changed the row; the
    // row is returned before the autocommit commits, so the outcome counts only once
    // the statement has finished (SQLITE_DONE).
    const char* sql = R"SQL(
        UPDATE documents SET status = ?, error_message = ?,
               updated_at = strftime('%Y-%m-%dT%H:%M:%fZ','now')
        WHERE doc_id = ? AND status != 'deleted'
        RETURNING doc_id
    )SQL";

    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_update_status prepare: {}", sqlite3_errmsg(db_));
        return -1;
    }

    sqlite3_bind_text(stmt, 1, DocStatusStr(status), -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, error_message.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, doc_id.c_str(), -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(stmt);
    const bool updated = (rc == SQLITE_ROW);
    if (updated) rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        CORTRIX_LOG_ERROR("store", "doc_update_status step: {}", sqlite3_errmsg(db_));
        return -1;
    }

    return updated ? 0 : -2;  // -2: not found, or soft-deleted
}

int CortrixStoreSqlite::doc_delete(const std::string& doc_id) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    char* err = nullptr;
    int begin_rc = sqlite3_exec(db_, "BEGIN TRANSACTION", nullptr, nullptr, &err);
    if (begin_rc != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_delete BEGIN TRANSACTION failed: {}", err ? err : "unknown");
        sqlite3_free(err);
        return -1;
    }
    sqlite3_free(err);

    // Delete blocks (triggers will clean up FTS5). (R2-M4) Check every rc: a failed
    // prepare/step must ROLLBACK and report failure, not be silently swallowed.
    const char* del_blocks = "DELETE FROM blocks WHERE doc_id = ?";
    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(db_, del_blocks, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_delete prepare(blocks) failed: {}", sqlite3_errmsg(db_));
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        return -1;
    }
    sqlite3_bind_text(stmt, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT);
    int step_rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (step_rc != SQLITE_DONE) {
        CORTRIX_LOG_ERROR("store", "doc_delete DELETE blocks failed: {}", sqlite3_errmsg(db_));
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        return -1;
    }

    // Delete document
    const char* del_doc = "DELETE FROM documents WHERE doc_id = ?";
    rc = sqlite3_prepare_v2(db_, del_doc, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_delete prepare(document) failed: {}", sqlite3_errmsg(db_));
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        return -1;
    }
    sqlite3_bind_text(stmt, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT);
    step_rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (step_rc != SQLITE_DONE) {
        CORTRIX_LOG_ERROR("store", "doc_delete DELETE document failed: {}", sqlite3_errmsg(db_));
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        return -1;
    }

    int changes = sqlite3_changes(db_);

    // (R2-M4) A failed COMMIT must surface as an error, not a silent success: roll back
    // and return -1 so the caller never treats a partial/lost delete as done.
    err = nullptr;
    int commit_rc = sqlite3_exec(db_, "COMMIT", nullptr, nullptr, &err);
    if (commit_rc != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_delete COMMIT failed: {}", err ? err : "unknown");
        sqlite3_free(err);
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        return -1;
    }
    sqlite3_free(err);

    return (changes == 0) ? -2 : 0;
}

int CortrixStoreSqlite::doc_delete_by_source_prefix(const std::string& source_path_prefix,
                                                    int64_t* deleted_blocks) {
    if (deleted_blocks) *deleted_blocks = 0;
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    if (source_path_prefix.empty()) return 0;  // refuse to clear the whole NS
    std::lock_guard<std::mutex> lock(mu_);

    // Escape LIKE wildcards in the caller-supplied prefix so a '%' / '_' inside a
    // source URI is matched literally (ESCAPE '\'); then append '%' for the prefix.
    std::string like_pattern;
    like_pattern.reserve(source_path_prefix.size() + 1);
    for (char c : source_path_prefix) {
        if (c == '%' || c == '_' || c == '\\') like_pattern.push_back('\\');
        like_pattern.push_back(c);
    }
    like_pattern.push_back('%');

    char* err = nullptr;
    if (sqlite3_exec(db_, "BEGIN TRANSACTION", nullptr, nullptr, &err) != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_delete_by_source_prefix BEGIN failed: {}",
                          err ? err : "unknown");
        sqlite3_free(err);
        return -1;
    }
    sqlite3_free(err);

    // The set of doc_ids to clear (this table's prior import).
    const char* sel_docs =
        "SELECT doc_id FROM documents WHERE source_path LIKE ? ESCAPE '\\'";
    // Count the blocks about to be removed (for the audit / progress record).
    const char* count_blocks =
        "SELECT COUNT(*) FROM blocks WHERE doc_id IN "
        "(SELECT doc_id FROM documents WHERE source_path LIKE ? ESCAPE '\\')";
    // Delete blocks (FTS cleaned by the blocks_ad trigger) then the documents.
    const char* del_blocks =
        "DELETE FROM blocks WHERE doc_id IN "
        "(SELECT doc_id FROM documents WHERE source_path LIKE ? ESCAPE '\\')";
    const char* del_docs =
        "DELETE FROM documents WHERE source_path LIKE ? ESCAPE '\\'";

    auto bind_and_step = [&](const char* sql, int64_t* out_count) -> bool {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
        sqlite3_bind_text(stmt, 1, like_pattern.c_str(), -1, SQLITE_TRANSIENT);
        int step = sqlite3_step(stmt);
        if (out_count && step == SQLITE_ROW) *out_count = sqlite3_column_int64(stmt, 0);
        sqlite3_finalize(stmt);
        return true;
    };

    int64_t block_count = 0;
    (void)sel_docs;  // documented set; the count + deletes embed the same subquery
    if (!bind_and_step(count_blocks, &block_count) ||
        !bind_and_step(del_blocks, nullptr) ||
        !bind_and_step(del_docs, nullptr)) {
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        return -1;
    }

    err = nullptr;
    if (sqlite3_exec(db_, "COMMIT", nullptr, nullptr, &err) != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_delete_by_source_prefix COMMIT failed: {}",
                          err ? err : "unknown");
        sqlite3_free(err);
        return -1;
    }
    sqlite3_free(err);
    if (deleted_blocks) *deleted_blocks = block_count;
    return 0;
}

int CortrixStoreSqlite::doc_soft_delete(const std::string& doc_id, int64_t now_ms) {
    // OPEN-2 Stage 1: mark the doc 'deleted' + stamp deleted_at. Idempotent on an
    // already-deleted doc (it stays deleted; deleted_at refreshes are harmless).
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    // With deleted_from_status present, record the status the row had; a repeat
    // keeps the first value (every right-hand side reads the row as it was before
    // this statement). A store without the column, or whose probe failed, keeps
    // today's statement, and its rows later restore without the incomplete check.
    const char* sql_with_marker = R"SQL(
        UPDATE documents SET
               deleted_from_status = CASE WHEN status = 'deleted'
                                          THEN deleted_from_status ELSE status END,
               status = 'deleted', deleted_at = ?,
               updated_at = strftime('%Y-%m-%dT%H:%M:%fZ','now')
        WHERE doc_id = ?
    )SQL";
    const char* sql_plain = R"SQL(
        UPDATE documents SET status = 'deleted', deleted_at = ?,
               updated_at = strftime('%Y-%m-%dT%H:%M:%fZ','now')
        WHERE doc_id = ?
    )SQL";
    const char* sql = DeletedFromStatusColumnLocked() == ColumnProbe::kPresent
                          ? sql_with_marker
                          : sql_plain;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_soft_delete prepare: {}", sqlite3_errmsg(db_));
        return -1;
    }
    sqlite3_bind_int64(stmt, 1, now_ms);
    sqlite3_bind_text(stmt, 2, doc_id.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        CORTRIX_LOG_ERROR("store", "doc_soft_delete step: {}", sqlite3_errmsg(db_));
        return -1;
    }
    return (sqlite3_changes(db_) == 0) ? -2 : 0;
}

int CortrixStoreSqlite::doc_restore(const std::string& doc_id) {
    // OPEN-2 Stage 1 reversal: clear deleted_at + flip 'deleted' back to 'ready'.
    // Guarded on status='deleted' so it only restores a soft-deleted doc (a live
    // doc is untouched → -2 "nothing to restore").
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    const char* sql_with_marker = R"SQL(
        UPDATE documents SET status = 'ready', deleted_at = NULL,
               deleted_from_status = NULL,
               updated_at = strftime('%Y-%m-%dT%H:%M:%fZ','now')
        WHERE doc_id = ? AND status = 'deleted'
    )SQL";
    const char* sql_plain = R"SQL(
        UPDATE documents SET status = 'ready', deleted_at = NULL,
               updated_at = strftime('%Y-%m-%dT%H:%M:%fZ','now')
        WHERE doc_id = ? AND status = 'deleted'
    )SQL";
    const char* sql = DeletedFromStatusColumnLocked() == ColumnProbe::kPresent
                          ? sql_with_marker
                          : sql_plain;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "doc_restore prepare: {}", sqlite3_errmsg(db_));
        return -1;
    }
    sqlite3_bind_text(stmt, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        CORTRIX_LOG_ERROR("store", "doc_restore step: {}", sqlite3_errmsg(db_));
        return -1;
    }
    return (sqlite3_changes(db_) == 0) ? -2 : 0;
}

int CortrixStoreSqlite::doc_list_deleted_before(int64_t cutoff_ms,
                                                std::vector<CortrixDoc>& out) {
    // OPEN-2 Stage 2 candidates: soft-deleted docs whose retention window has
    // elapsed (deleted_at <= cutoff). cutoff = now - soft_delete_retention_days;
    // an immediate-purge sweep passes a future cutoff to catch every deleted doc.
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    const char* sql = R"SQL(
        SELECT doc_id, source_type, source_path, source_ref, content_hash,
               file_size, mime_type, status, error_message, processing_level,
               block_count, chunk_strategy, created_at, updated_at, processed_at,
               cdc_schema, cdc_position, cdc_last_sync,
               title, language, metadata_json
        FROM documents
        WHERE status = 'deleted' AND deleted_at IS NOT NULL AND deleted_at <= ?
    )SQL";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return -1;
    sqlite3_bind_int64(stmt, 1, cutoff_ms);
    out.clear();
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        CortrixDoc doc;
        ReadDocFromStmt(stmt, doc);
        out.push_back(std::move(doc));
    }
    sqlite3_finalize(stmt);
    return 0;
}

int CortrixStoreSqlite::doc_list_by_status(DocStatus status,
                                            std::vector<CortrixDoc>& out) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    const char* sql = R"SQL(
        SELECT doc_id, source_type, source_path, source_ref, content_hash,
               file_size, mime_type, status, error_message, processing_level,
               block_count, chunk_strategy, created_at, updated_at, processed_at,
               cdc_schema, cdc_position, cdc_last_sync,
               title, language, metadata_json
        FROM documents WHERE status = ?
    )SQL";

    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return -1;

    sqlite3_bind_text(stmt, 1, DocStatusStr(status), -1, SQLITE_STATIC);

    out.clear();
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        CortrixDoc doc;
        ReadDocFromStmt(stmt, doc);
        out.push_back(std::move(doc));
    }

    sqlite3_finalize(stmt);
    return 0;
}

int CortrixStoreSqlite::doc_find_by_source(const std::string& source_type,
                                            const std::string& source_path,
                                            CortrixDoc& doc) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    const char* sql = R"SQL(
        SELECT doc_id, source_type, source_path, source_ref, content_hash,
               file_size, mime_type, status, error_message, processing_level,
               block_count, chunk_strategy, created_at, updated_at, processed_at,
               cdc_schema, cdc_position, cdc_last_sync,
               title, language, metadata_json
        FROM documents
        WHERE source_type = ? AND source_path = ? AND status != 'deleted'
        ORDER BY created_at DESC, doc_id DESC LIMIT 1
    )SQL";

    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return -1;

    sqlite3_bind_text(stmt, 1, source_type.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, source_path.c_str(), -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        ReadDocFromStmt(stmt, doc);
        sqlite3_finalize(stmt);
        return 0;
    }

    sqlite3_finalize(stmt);
    return -2;
}

int CortrixStoreSqlite::doc_find_by_hash(const std::string& content_hash,
                                          CortrixDoc& doc) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    if (content_hash.empty()) return -2;

    const char* sql = R"SQL(
        SELECT doc_id, source_type, source_path, source_ref, content_hash,
               file_size, mime_type, status, error_message, processing_level,
               block_count, chunk_strategy, created_at, updated_at, processed_at,
               cdc_schema, cdc_position, cdc_last_sync,
               title, language, metadata_json
        FROM documents WHERE content_hash = ? LIMIT 1
    )SQL";

    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return -1;

    sqlite3_bind_text(stmt, 1, content_hash.c_str(), -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        ReadDocFromStmt(stmt, doc);
        sqlite3_finalize(stmt);
        return 0;
    }

    sqlite3_finalize(stmt);
    return -2;
}

int CortrixStoreSqlite::doc_count(int64_t* count) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    // The synthetic memory document only anchors memory blocks; it is not a user document.
    const char* sql = "SELECT COUNT(*) FROM documents WHERE doc_id <> ?";
    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return -1;
    sqlite3_bind_text(stmt, 1, kMemoryDocId, -1, SQLITE_STATIC);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        *count = sqlite3_column_int64(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return (rc == SQLITE_ROW) ? 0 : -1;
}

// --- Block CRUD ---

int CortrixStoreSqlite::block_insert(CortrixBlock& block) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    // D3.5 wire⑤: the business layer (BlockAssembler / SPC) provides a real uint64
    // block_id = HashChildIdToBlockId(child_id). When non-zero we INSERT it
    // explicitly; a zero id (test / legacy callers) falls back to the SQLite rowid,
    // mirroring the dual-mode store ctor (D-I1). uint64 ↔ int64 is bit-preserving
    // (id::ToSqliteInt), matching the FTS5 content_rowid='block_id' triggers.
    const bool explicit_id = (block.block_id != 0);

    // [A unified-blocks] +5 columns: child_id/parent_id/token_count/parent_offset
    // (F34, NULL for non-child rows) + metadata_json (F09-framework shared JSONB).
    const char* sql = explicit_id ? R"SQL(
        INSERT INTO blocks (block_id, doc_id, chunk_index, block_type, processing_level,
                            hnsw_node_id, content_hash, data, content_text,
                            child_id, parent_id, token_count, parent_offset, metadata_json)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
    )SQL" : R"SQL(
        INSERT INTO blocks (doc_id, chunk_index, block_type, processing_level,
                            hnsw_node_id, content_hash, data, content_text,
                            child_id, parent_id, token_count, parent_offset, metadata_json)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
    )SQL";

    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "block_insert prepare: {}", sqlite3_errmsg(db_));
        return -1;
    }

    int col = 1;
    if (explicit_id) {
        sqlite3_bind_int64(stmt, col++, id::ToSqliteInt(block.block_id));
    }
    sqlite3_bind_text(stmt, col++, block.doc_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, col++, block.chunk_index);
    sqlite3_bind_int(stmt, col++, block.block_type);
    sqlite3_bind_int(stmt, col++, block.processing_level);
    if (block.hnsw_node_id >= 0) {
        sqlite3_bind_int64(stmt, col++, block.hnsw_node_id);
    } else {
        sqlite3_bind_null(stmt, col++);
    }
    if (!block.content_hash.empty()) {
        // Design D2: content_hash is BLOB (SHA-256 first 16 bytes)
        sqlite3_bind_blob(stmt, col++, block.content_hash.data(),
                          static_cast<int>(block.content_hash.size()), SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(stmt, col++);
    }
    sqlite3_bind_blob(stmt, col++, block.data.data(),
                      static_cast<int>(block.data.size()), SQLITE_TRANSIENT);
    if (!block.content_text.empty()) {
        sqlite3_bind_text(stmt, col++, block.content_text.c_str(), -1, SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(stmt, col++);
    }
    // [A unified-blocks] child_id / parent_id / token_count / parent_offset / metadata_json.
    // Empty string / -1 sentinel → SQL NULL (a non-child block leaves these unset).
    if (!block.child_id.empty()) {
        sqlite3_bind_text(stmt, col++, block.child_id.c_str(), -1, SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(stmt, col++);
    }
    if (!block.parent_id.empty()) {
        sqlite3_bind_text(stmt, col++, block.parent_id.c_str(), -1, SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(stmt, col++);
    }
    if (block.token_count >= 0) {
        sqlite3_bind_int64(stmt, col++, block.token_count);
    } else {
        sqlite3_bind_null(stmt, col++);
    }
    if (block.parent_offset >= 0) {
        sqlite3_bind_int64(stmt, col++, block.parent_offset);
    } else {
        sqlite3_bind_null(stmt, col++);
    }
    if (!block.metadata_json.empty()) {
        sqlite3_bind_text(stmt, col++, block.metadata_json.c_str(), -1, SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(stmt, col++);
    }

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        CORTRIX_LOG_ERROR("store", "block_insert step: {}", sqlite3_errmsg(db_));
        sqlite3_finalize(stmt);
        return -1;
    }

    if (!explicit_id) {
        block.block_id = sqlite3_last_insert_rowid(db_);  // rowid fallback (test/legacy)
    }
    sqlite3_finalize(stmt);
    return 0;
}

int CortrixStoreSqlite::block_get(uint64_t block_id, CortrixBlock& block) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    const char* sql = R"SQL(
        SELECT block_id, doc_id, chunk_index, block_type, processing_level,
               hnsw_node_id, content_hash, data, content_text,
               child_id, parent_id, token_count, parent_offset, metadata_json
        FROM blocks WHERE block_id = ?
    )SQL";

    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return -1;

    sqlite3_bind_int64(stmt, 1, block_id);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        block.block_id = sqlite3_column_int64(stmt, 0);
        block.doc_id = ColText(stmt, 1);
        block.chunk_index = sqlite3_column_int(stmt, 2);
        block.block_type = sqlite3_column_int(stmt, 3);
        block.processing_level = sqlite3_column_int(stmt, 4);
        block.hnsw_node_id = sqlite3_column_type(stmt, 5) == SQLITE_NULL
                                 ? -1
                                 : sqlite3_column_int64(stmt, 5);
        // content_hash stored as BLOB (SHA-256 first 16 bytes)
        {
            const void* hash_blob = sqlite3_column_blob(stmt, 6);
            int hash_len = sqlite3_column_bytes(stmt, 6);
            if (hash_blob && hash_len > 0) {
                block.content_hash.assign(reinterpret_cast<const char*>(hash_blob), hash_len);
            }
        }

        const void* blob = sqlite3_column_blob(stmt, 7);
        int blob_len = sqlite3_column_bytes(stmt, 7);
        if (blob && blob_len > 0) {
            block.data.assign(reinterpret_cast<const uint8_t*>(blob),
                              reinterpret_cast<const uint8_t*>(blob) + blob_len);
        }
        block.content_text = ColText(stmt, 8);
        // [A unified-blocks] child_id / parent_id / token_count / parent_offset / metadata_json.
        block.child_id = ColText(stmt, 9);
        block.parent_id = ColText(stmt, 10);
        block.token_count = sqlite3_column_type(stmt, 11) == SQLITE_NULL
                                ? -1 : sqlite3_column_int64(stmt, 11);
        block.parent_offset = sqlite3_column_type(stmt, 12) == SQLITE_NULL
                                  ? -1 : sqlite3_column_int64(stmt, 12);
        block.metadata_json = ColText(stmt, 13);

        sqlite3_finalize(stmt);
        block.score_signals = LoadBlockScoreSignalsLocked(block.block_id);
        return 0;
    }

    sqlite3_finalize(stmt);
    return -2;
}

int CortrixStoreSqlite::block_get_by_doc(const std::string& doc_id,
                                          std::vector<CortrixBlock>& out) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    const char* sql = R"SQL(
        SELECT block_id, doc_id, chunk_index, block_type, processing_level,
               hnsw_node_id, content_hash, data, content_text,
               child_id, parent_id, token_count, parent_offset, metadata_json
        FROM blocks WHERE doc_id = ? ORDER BY chunk_index ASC
    )SQL";

    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return -1;

    sqlite3_bind_text(stmt, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT);

    out.clear();
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        CortrixBlock b;
        b.block_id = sqlite3_column_int64(stmt, 0);
        b.doc_id = ColText(stmt, 1);
        b.chunk_index = sqlite3_column_int(stmt, 2);
        b.block_type = sqlite3_column_int(stmt, 3);
        b.processing_level = sqlite3_column_int(stmt, 4);
        b.hnsw_node_id = sqlite3_column_type(stmt, 5) == SQLITE_NULL
                              ? -1
                              : sqlite3_column_int64(stmt, 5);
        // content_hash stored as BLOB
        {
            const void* hash_blob = sqlite3_column_blob(stmt, 6);
            int hash_len = sqlite3_column_bytes(stmt, 6);
            if (hash_blob && hash_len > 0) {
                b.content_hash.assign(reinterpret_cast<const char*>(hash_blob), hash_len);
            }
        }

        const void* blob = sqlite3_column_blob(stmt, 7);
        int blob_len = sqlite3_column_bytes(stmt, 7);
        if (blob && blob_len > 0) {
            b.data.assign(reinterpret_cast<const uint8_t*>(blob),
                          reinterpret_cast<const uint8_t*>(blob) + blob_len);
        }
        b.content_text = ColText(stmt, 8);
        // [A unified-blocks] child_id / parent_id / token_count / parent_offset / metadata_json.
        b.child_id = ColText(stmt, 9);
        b.parent_id = ColText(stmt, 10);
        b.token_count = sqlite3_column_type(stmt, 11) == SQLITE_NULL
                            ? -1 : sqlite3_column_int64(stmt, 11);
        b.parent_offset = sqlite3_column_type(stmt, 12) == SQLITE_NULL
                              ? -1 : sqlite3_column_int64(stmt, 12);
        b.metadata_json = ColText(stmt, 13);

        out.push_back(std::move(b));
    }

    sqlite3_finalize(stmt);
    for (auto& b : out) {
        b.score_signals = LoadBlockScoreSignalsLocked(b.block_id);
    }
    return 0;
}

int CortrixStoreSqlite::block_delete_by_doc(const std::string& doc_id) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    const char* sql = "DELETE FROM blocks WHERE doc_id = ?";
    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return -1;

    sqlite3_bind_text(stmt, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    return (rc == SQLITE_DONE) ? 0 : -1;
}

int CortrixStoreSqlite::block_count(int64_t* count) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    const char* sql = "SELECT COUNT(*) FROM blocks";
    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return -1;

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        *count = sqlite3_column_int64(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return (rc == SQLITE_ROW) ? 0 : -1;
}

int CortrixStoreSqlite::block_count_by_doc(const std::string& doc_id, int64_t* count) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    const char* sql = "SELECT COUNT(*) FROM blocks WHERE doc_id = ?";
    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return -1;

    sqlite3_bind_text(stmt, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        *count = sqlite3_column_int64(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return (rc == SQLITE_ROW) ? 0 : -1;
}

int CortrixStoreSqlite::child_block_count_by_doc(const std::string& doc_id, int64_t* count) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    // Only child blocks: a non-empty child_id is what makes a row a retrievable text
    // unit. Deliberately NOT a bare COUNT(*) — that would also count the F08 metadata
    // block and, once enrichment runs, the hype-question and doc-summary blocks, so the
    // same document would report different coverage with and without an LLM configured.
    const char* sql =
        "SELECT COUNT(*) FROM blocks WHERE doc_id = ? AND child_id IS NOT NULL "
        "AND child_id <> ''";
    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return -1;

    sqlite3_bind_text(stmt, 1, doc_id.c_str(), -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        *count = sqlite3_column_int64(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return (rc == SQLITE_ROW) ? 0 : -1;
}

// --- Parent CRUD (F34 `parents` table; A unified-blocks) ---

int CortrixStoreSqlite::parent_insert(CortrixParent& parent) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    // The `parents` table is created standalone by F34SchemaProvider in CreateTables()
    // and in production by F34SchemaProvider@MigrateUnit, so its 11 written columns
    // exist on both paths. The 3 D8 hotness columns are left to their DDL DEFAULTs
    // (V1.0 does not write them). No BEGIN/COMMIT here: a single INSERT autocommits
    // standalone, and the F25 PWL wraps it in the SPC write transaction (ARCH §3.2).
    const char* sql = R"SQL(
        INSERT INTO parents (parent_id, doc_id, namespace_id, parent_text, token_count,
                             page_start, page_end, byte_offset_start, byte_offset_end,
                             metadata_json, created_at)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
    )SQL";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "parent_insert prepare: {}", sqlite3_errmsg(db_));
        return -1;
    }

    int col = 1;
    sqlite3_bind_text(stmt, col++, parent.parent_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, col++, parent.doc_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, col++, parent.namespace_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, col++, parent.parent_text.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, col++, parent.token_count);
    sqlite3_bind_int64(stmt, col++, parent.page_start);
    sqlite3_bind_int64(stmt, col++, parent.page_end);
    sqlite3_bind_int64(stmt, col++, parent.byte_offset_start);
    sqlite3_bind_int64(stmt, col++, parent.byte_offset_end);
    // metadata_json is NOT NULL in the DDL → always bind text (empty string allowed).
    sqlite3_bind_text(stmt, col++, parent.metadata_json.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, col++, parent.created_at);

    int rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        // UNIQUE/PK(parent_id) violation → already exists (-3), else generic error.
        int ext = sqlite3_extended_errcode(db_);
        CORTRIX_LOG_ERROR("store", "parent_insert step: {}", sqlite3_errmsg(db_));
        sqlite3_finalize(stmt);
        return (ext == SQLITE_CONSTRAINT_PRIMARYKEY || ext == SQLITE_CONSTRAINT_UNIQUE)
                   ? -3 : -1;
    }
    sqlite3_finalize(stmt);
    return 0;
}

int CortrixStoreSqlite::parent_get(const std::string& parent_id, CortrixParent& out) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    const char* sql = R"SQL(
        SELECT parent_id, doc_id, namespace_id, parent_text, token_count,
               page_start, page_end, byte_offset_start, byte_offset_end,
               metadata_json, created_at
        FROM parents WHERE parent_id = ?
    )SQL";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return -1;

    sqlite3_bind_text(stmt, 1, parent_id.c_str(), -1, SQLITE_TRANSIENT);

    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        out.parent_id         = ColText(stmt, 0);
        out.doc_id            = ColText(stmt, 1);
        out.namespace_id      = ColText(stmt, 2);
        out.parent_text       = ColText(stmt, 3);
        out.token_count       = sqlite3_column_int64(stmt, 4);
        out.page_start        = sqlite3_column_int64(stmt, 5);
        out.page_end          = sqlite3_column_int64(stmt, 6);
        out.byte_offset_start = sqlite3_column_int64(stmt, 7);
        out.byte_offset_end   = sqlite3_column_int64(stmt, 8);
        out.metadata_json     = ColText(stmt, 9);
        out.created_at        = sqlite3_column_int64(stmt, 10);
        sqlite3_finalize(stmt);
        return 0;
    }
    sqlite3_finalize(stmt);
    return -2;
}

// --- blocks_fts query builder (cortrix_cjk tokenizer) ---

namespace {

// True if a non-CJK stretch carries a letter or digit worth searching for. ASCII uses
// isalnum; non-ASCII code points count unless they are general punctuation, CJK
// symbols/punctuation, or fullwidth/halfwidth forms that are not alphanumerics.
bool SegmentHasWordChar(const std::string& seg) {
    const char* p = seg.data();
    const char* end = p + seg.size();
    while (p < end) {
        uint32_t cp = 0;
        size_t len = store::DecodeUtf8(p, end, &cp);
        p += len;
        if (cp == 0xFFFFFFFFu) {
            // Invalid byte: same as SanitizeFts5Query, bytes above 127 are content.
            if (static_cast<unsigned char>(p[-1]) > 127) return true;
            continue;
        }
        if (cp < 0x80) {
            if (std::isalnum(static_cast<int>(cp))) return true;
            continue;
        }
        if (cp >= 0x2000 && cp <= 0x206F) continue;
        if (cp >= 0x3000 && cp <= 0x303F) continue;
        if (cp >= 0xFF00 && cp <= 0xFF65) {
            const bool full_alnum = (cp >= 0xFF10 && cp <= 0xFF19) ||
                                    (cp >= 0xFF21 && cp <= 0xFF3A) ||
                                    (cp >= 0xFF41 && cp <= 0xFF5A);
            if (!full_alnum) continue;
        }
        return true;
    }
    return false;
}

std::string QuoteFtsPhrase(const std::string& text) {
    std::string out;
    out.reserve(text.size() + 4);
    out += '"';
    for (char c : text) {
        if (c == '"') out += '"';
        out += c;
    }
    out += '"';
    return out;
}

}  // namespace

std::string BuildBlocksFtsQuery(const std::string& raw_query) {
    // Without CJK text this is exactly the unicode61-era query.
    bool has_cjk = false;
    {
        const char* p = raw_query.data();
        const char* end = p + raw_query.size();
        while (p < end) {
            uint32_t cp = 0;
            p += store::DecodeUtf8(p, end, &cp);
            if (store::IsCjkCodePoint(cp)) {
                has_cjk = true;
                break;
            }
        }
    }
    if (!has_cjk) return SanitizeFts5Query(raw_query);

    // Phrases in first-seen order; `seen` keeps the de-duplication linear, since
    // this runs under the store mutex and the query length is caller-controlled.
    std::vector<std::string> phrases;
    std::unordered_set<std::string> seen;
    auto add = [&phrases, &seen](std::string phrase) {
        if (seen.insert(phrase).second) phrases.push_back(std::move(phrase));
    };

    size_t i = 0;
    const size_t n = raw_query.size();
    auto is_space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
    while (i < n) {
        while (i < n && is_space(raw_query[i])) ++i;
        if (i >= n) break;
        size_t start = i;
        while (i < n && !is_space(raw_query[i])) ++i;
        const std::string token = raw_query.substr(start, i - start);

        // Same filter as SanitizeFts5Query: drop tokens with no letter, digit or
        // non-ASCII byte (pure FTS5 syntax characters).
        bool has_alnum = false;
        for (char c : token) {
            if (std::isalnum(static_cast<unsigned char>(c)) ||
                static_cast<unsigned char>(c) > 127) {
                has_alnum = true;
                break;
            }
        }
        if (!has_alnum) continue;

        // Split into CJK runs and other stretches.
        const char* base = token.data();
        const char* end = base + token.size();
        const char* cur = base;
        std::string other;
        std::vector<std::string> run;  // one entry per CJK character
        auto flush_other = [&]() {
            if (!other.empty() && SegmentHasWordChar(other)) add(QuoteFtsPhrase(other));
            other.clear();
        };
        auto flush_run = [&]() {
            if (run.size() == 1) {
                add(QuoteFtsPhrase(run[0]));
            } else {
                for (size_t k = 0; k + 1 < run.size(); ++k) {
                    add(QuoteFtsPhrase(run[k] + run[k + 1]));
                }
            }
            run.clear();
        };
        while (cur < end) {
            uint32_t cp = 0;
            size_t len = store::DecodeUtf8(cur, end, &cp);
            if (store::IsCjkCodePoint(cp)) {
                flush_other();
                run.emplace_back(cur, len);
            } else {
                if (!run.empty()) flush_run();
                other.append(cur, len);
            }
            cur += len;
        }
        if (!run.empty()) flush_run();
        flush_other();
    }

    std::string out;
    for (size_t k = 0; k < phrases.size(); ++k) {
        if (k > 0) out += " OR ";
        out += phrases[k];
    }
    return out;
}

// --- FTS5 Search ---

int CortrixStoreSqlite::search_fulltext(const std::string& query, int top_k,
                                         std::vector<SearchResult>& results) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    std::lock_guard<std::mutex> lock(mu_);

    // Sanitize query to prevent FTS5 operator injection (M-SEC-001); CJK runs become
    // character bigrams to match the blocks_fts cortrix_cjk tokenizer.
    std::string sanitized = BuildBlocksFtsQuery(query);
    if (sanitized.empty()) {
        results.clear();
        return 0;  // empty/whitespace-only query returns no results
    }

    // [OPEN-2] Join documents to exclude the blocks of hidden docs (soft-deleted, or
    // a version of a file that another version of it should answer for;
    // store::HiddenDocPredicate): such a doc is invisible to retrieval at the SQL
    // level, so BM25/FTS never surfaces it. The served query route drops a hidden
    // document's hits from its other routes before fusion
    // (live_single_unit_executor.cpp, LoadHiddenDocIds).
    const std::string sql =
        "SELECT b.block_id, b.doc_id, rank, b.content_text "
        "FROM blocks_fts "
        "JOIN blocks b ON b.block_id = blocks_fts.rowid "
        "JOIN documents d ON d.doc_id = b.doc_id "
        "WHERE blocks_fts MATCH ? AND NOT " + store::HiddenDocPredicate("d") + " "
        "ORDER BY rank "
        "LIMIT ?";

    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        CORTRIX_LOG_ERROR("store", "search_fulltext prepare: {}", sqlite3_errmsg(db_));
        return -1;
    }

    sqlite3_bind_text(stmt, 1, sanitized.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, top_k);

    results.clear();
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        SearchResult r;
        r.block_id = sqlite3_column_int64(stmt, 0);
        r.doc_id = ColText(stmt, 1);
        r.score = sqlite3_column_double(stmt, 2);
        r.content_text = ColText(stmt, 3);
        results.push_back(std::move(r));
    }

    sqlite3_finalize(stmt);
    return 0;
}

int CortrixStoreSqlite::search_metadata(const std::string& /*filter*/, int /*top_k*/,
                                         std::vector<SearchResult>& /*results*/) {
    if (TryConsumeOpFault()) return -1;  // testing seam (F23 §4.5)
    return -1;  // MVP: not implemented
}

// --- Crash Recovery ---

int CortrixStoreSqlite::RecoverCrashedDocs() {
    // Phase 1: Find docs stuck in 'processing' → clean blocks, reset to pending
    const char* find_processing_sql =
        "SELECT doc_id FROM documents WHERE status = 'processing'";
    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(db_, find_processing_sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return -1;

    std::vector<std::string> processing_ids;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        processing_ids.push_back(ColText(stmt, 0));
    }
    sqlite3_finalize(stmt);

    // Delete residual blocks for processing docs and reset status to pending
    for (const std::string& id : processing_ids) {
        const char* del_sql = "DELETE FROM blocks WHERE doc_id = ?";
        sqlite3_stmt* del_stmt = nullptr;
        rc = sqlite3_prepare_v2(db_, del_sql, -1, &del_stmt, nullptr);
        if (rc == SQLITE_OK) {
            sqlite3_bind_text(del_stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(del_stmt);
            sqlite3_finalize(del_stmt);
        }
    }

    if (!processing_ids.empty()) {
        const char* reset_sql =
            "UPDATE documents SET status = 'pending', "
            "updated_at = strftime('%Y-%m-%dT%H:%M:%fZ','now') "
            "WHERE status = 'processing'";
        char* err = nullptr;
        sqlite3_exec(db_, reset_sql, nullptr, nullptr, &err);
        if (err) { sqlite3_free(err); }
    }

    // Phase 2: Find docs stuck in 'deleting' → complete the cascade delete
    // Per D5 design: if crash during deletion, complete the delete on recovery
    const char* find_deleting_sql =
        "SELECT doc_id FROM documents WHERE status = 'deleting'";
    stmt = nullptr;
    rc = sqlite3_prepare_v2(db_, find_deleting_sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return -1;

    std::vector<std::string> deleting_ids;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        deleting_ids.push_back(ColText(stmt, 0));
    }
    sqlite3_finalize(stmt);

    // Complete cascade delete for docs that were mid-deletion
    for (const std::string& id : deleting_ids) {
        // Delete blocks first
        const char* del_blocks_sql = "DELETE FROM blocks WHERE doc_id = ?";
        sqlite3_stmt* del_stmt = nullptr;
        rc = sqlite3_prepare_v2(db_, del_blocks_sql, -1, &del_stmt, nullptr);
        if (rc == SQLITE_OK) {
            sqlite3_bind_text(del_stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(del_stmt);
            sqlite3_finalize(del_stmt);
        }

        // Delete the document itself
        const char* del_doc_sql = "DELETE FROM documents WHERE doc_id = ?";
        del_stmt = nullptr;
        rc = sqlite3_prepare_v2(db_, del_doc_sql, -1, &del_stmt, nullptr);
        if (rc == SQLITE_OK) {
            sqlite3_bind_text(del_stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(del_stmt);
            sqlite3_finalize(del_stmt);
        }
    }

    int total_recovered = static_cast<int>(processing_ids.size() + deleting_ids.size());
    if (total_recovered > 0) {
        CORTRIX_LOG_WARN("store", "Recovered {} crashed documents ({} processing, {} deleting)",
                        total_recovered, processing_ids.size(), deleting_ids.size());
    }
    return 0;
}

}  // namespace cortrix
