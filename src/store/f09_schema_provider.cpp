#include "cortrix/store/f09_schema_provider.h"

#include <sqlite3.h>

#include <chrono>
#include <cstdint>
#include <string>

#include "cortrix/logging/logging.h"
#include "cortrix/store/fts5_cjk_tokenizer.h"
#include "cortrix/store/per_unit_schema_ddl.h"

namespace cortrix::store {

namespace {

Status ExecOrFail(sqlite3* db, const char* sql, const char* what) {
    char* err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::string msg = err ? err : "unknown";
        sqlite3_free(err);
        return Status::Internal(std::string("CX_ERR_SCHEMA_MIGRATION_FAILED: ") + what +
                                ": " + msg);
    }
    return Status::Ok();
}

// Rows the rebuild reads. -1 when the count itself fails; the rebuild then reports
// the real error.
int64_t CountBlocks(sqlite3* db) {
    sqlite3_stmt* stmt = nullptr;
    int64_t n = -1;
    if (sqlite3_prepare_v2(db, "SELECT count(*) FROM blocks", -1, &stmt, nullptr) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW) {
        n = sqlite3_column_int64(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return n;
}

// How the rebuild's log lines name the store: the label the caller gave (the
// namespace id on the pool's load path), else the database file.
std::string DescribeStore(sqlite3* db, const std::string& label) {
    if (!label.empty()) return "namespace '" + label + "'";
    const char* file = sqlite3_db_filename(db, "main");
    if (file != nullptr && file[0] != '\0') return std::string("store ") + file;
    return "an in-memory store";
}

}  // namespace

Status F09SchemaProvider::Migrate(sqlite3* db, int from_ver, int to_ver) {
    // [D3.5-B] F09 owns the per-Unit framework schema (documents / blocks /
    // blocks_fts + indices + triggers), created from the single DDL SoT
    // kPerUnitFrameworkDdl (idempotent CREATE IF NOT EXISTS). Runs inside the
    // SchemaMigrator txn on the production MigrateUnit path; the same DDL is
    // reused by CortrixStoreSqlite::Open for the standalone owns-db path.
    //
    // Version history:
    //   1  documents / blocks / blocks_fts (tokenizer unicode61) + indices + triggers.
    //   2  blocks_fts uses the cortrix_cjk tokenizer (CJK character bigrams, see
    //      fts5_cjk_tokenizer.h). A v1 store rebuilds blocks_fts from blocks.
    if (from_ver == to_ver) {
        return Status::Ok();  // already current
    }
    const bool fresh = (from_ver == 0 && to_ver == 2);
    const bool rebuild = (from_ver == 1 && to_ver == 2);
    if (!fresh && !rebuild) {
        return Status::InvalidArgument(
            "CX_ERR_SCHEMA_VERSION_MISMATCH: F09 unsupported migration " +
            std::to_string(from_ver) + " -> " + std::to_string(to_ver));
    }

    // The connection may not have been opened through the auto-extension (tests and
    // tools call sqlite3_open directly), and blocks_fts needs the tokenizer for
    // both the CREATE and the rebuild.
    if (Status st = RegisterCjkFts5Tokenizer(db); !st.ok()) {
        return Status::Internal("CX_ERR_SCHEMA_MIGRATION_FAILED: F09 tokenizer: " +
                                st.message());
    }

    // Version 1 exists in two shapes: stores created before documents gained
    // deleted_from_status lack the column, and there is no step that adds it. The
    // store probes for the column before any statement that names it.
    if (fresh) {
        return ExecOrFail(db, kPerUnitFrameworkDdl, "F09 per-unit framework DDL");
    }

    // 1 -> 2: replace the unicode61 index with the cortrix_cjk one and re-index
    // every block from the source rows. Only blocks_fts is touched: documents,
    // blocks, their indices and the three triggers are left as they are (the
    // triggers are defined on blocks and refer to blocks_fts by name, so they
    // survive the DROP). Runs in the migrator's transaction, so a failure leaves
    // the v1 index in place.
    //
    // The namespace is not served until this returns and the time grows with the
    // store, so say when it starts and when it ends: a silent start on a large
    // store is indistinguishable from a hung one.
    const std::string store = DescribeStore(db, store_label_);
    const int64_t passages = CountBlocks(db);
    CORTRIX_LOG_INFO("store",
                     "rebuilding the full-text index of {} with the cortrix_cjk tokenizer: "
                     "{} passages; it is not served until this finishes",
                     store, passages);
    const auto started = std::chrono::steady_clock::now();
    Status st = ExecOrFail(db, "DROP TABLE IF EXISTS blocks_fts", "F09 drop blocks_fts");
    if (!st.ok()) return st;
    st = ExecOrFail(db, kBlocksFtsDdl, "F09 create blocks_fts");
    if (!st.ok()) return st;
    st = ExecOrFail(db, "INSERT INTO blocks_fts(blocks_fts) VALUES('rebuild')",
                    "F09 rebuild blocks_fts");
    if (!st.ok()) return st;
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count();
    CORTRIX_LOG_INFO("store", "rebuilt the full-text index of {}: {} passages in {} ms", store,
                     passages, elapsed_ms);
    return Status::Ok();
}

}  // namespace cortrix::store
