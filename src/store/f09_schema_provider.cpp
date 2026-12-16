#include "cortrix/store/f09_schema_provider.h"

#include <sqlite3.h>

#include <string>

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
    Status st = ExecOrFail(db, "DROP TABLE IF EXISTS blocks_fts", "F09 drop blocks_fts");
    if (!st.ok()) return st;
    st = ExecOrFail(db, kBlocksFtsDdl, "F09 create blocks_fts");
    if (!st.ok()) return st;
    return ExecOrFail(db, "INSERT INTO blocks_fts(blocks_fts) VALUES('rebuild')",
                      "F09 rebuild blocks_fts");
}

}  // namespace cortrix::store
