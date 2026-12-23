#pragma once
#include <string>
#include <vector>
#include <cstdint>
#include <optional>
#include "cortrix/common/data_types.h"

// Opaque SQLite handle (forward-declared C type) — see CortrixStore::db_handle().
struct sqlite3;

namespace cortrix {

/// One document-summary block (block_type 17) as the document list reads it: the
/// text and the metadata column, never the block's data blob.
struct DocSummaryRow {
    std::string doc_id;
    uint64_t block_id = 0;
    std::string content_text;
    std::string metadata_json;
};

/// doc_id of the synthetic document that owns a namespace's memory blocks: the
/// blocks table references documents(doc_id), so every memory block points at it.
/// It is not a user document, and doc_count() leaves it out.
inline constexpr const char* kMemoryDocId = "__cortrix_memory__";

/// Metadata + full-text search vtable interface.
/// Return value convention: 0 = success, -1 = generic error, -2 = not found, -3 = already exists
class CortrixStore {
public:
    virtual ~CortrixStore() = default;

    // ---- Lifecycle ----
    virtual int Open() = 0;
    virtual int Close() = 0;

    // ---- Document CRUD ----
    virtual int doc_create(CortrixDoc& doc) = 0;
    virtual int doc_get(const std::string& doc_id, CortrixDoc& doc) = 0;
    virtual int doc_update_status(const std::string& doc_id, DocStatus status,
                                   const std::string& error_message = "") = 0;
    virtual int doc_delete(const std::string& doc_id) = 0;
    /// Store `title` on a document that has no real title yet (see RealDocTitle), and
    /// never overwrite one that has. The check and the write are one step, so a title
    /// written in between is kept. 0 written / -2 nothing written (no such row, or it
    /// already has a real title) / -1 error. Default returns -1 so lightweight fakes
    /// need not override.
    virtual int doc_set_title_if_unset(const std::string& doc_id, const std::string& title) {
        (void)doc_id; (void)title; return -1;
    }
    /// The document-summary blocks (block_type 17) of the given documents: one row per
    /// block, in block_id order, without the data blob. 0 ok / -1 error. Default returns
    /// -1 so lightweight fakes need not override.
    virtual int doc_summary_blocks_get(const std::vector<std::string>& doc_ids,
                                       std::vector<DocSummaryRow>* out) {
        (void)doc_ids; (void)out; return -1;
    }
    // [F16a D3 · P2c] Full-overwrite import cleanup: delete every document whose
    // source_path begins with `source_path_prefix` (LIKE 'prefix%', uses
    // idx_doc_source) together with its blocks (FTS cleaned via the blocks_ad
    // trigger), in one transaction. Writes the count of blocks removed to
    // *deleted_blocks (0 if none / null arg ignored). The prefix MUST end at a
    // table boundary so "users/" never matches "users2/" (R6). 0 on success, -1 on
    // a store error. Default returns -1 so lightweight fakes need not override.
    virtual int doc_delete_by_source_prefix(const std::string& source_path_prefix,
                                            int64_t* deleted_blocks) {
        (void)source_path_prefix;
        if (deleted_blocks) *deleted_blocks = 0;
        return -1;
    }

    // ---- OPEN-2 three-stage GC (default impls return -1 so lightweight fakes
    //      need not override; CortrixStoreSqlite implements them). ----
    /// Stage 1 soft delete: set status='deleted' + deleted_at=now_ms, recording the
    /// status the row had (a repeat keeps the first). 0 ok / -2 not found.
    /// Soft deletion records that status only here, in doc_retire_older_versions and
    /// in doc_withdraw_version; doc_update_status(kDeleted) and doc_create with
    /// kDeleted record none.
    virtual int doc_soft_delete(const std::string& doc_id, int64_t now_ms) {
        (void)doc_id; (void)now_ms; return -1;
    }
    /// Stage 1 reversal (restore): clear deleted_at + set status='ready' (only if the
    /// doc is currently 'deleted'). 0 ok / -2 not found or not soft-deleted.
    virtual int doc_restore(const std::string& doc_id) { (void)doc_id; return -1; }
    /// Retire the older versions of keep_doc_id's source: soft-delete every live row
    /// with the same source_type and source_path that sorts before it (created_at,
    /// then doc_id), recording each row's status. Newer rows are never touched, and
    /// only a keep row of type http_upload or watch_dir retires anything.
    /// *retired = rows retired by this call. 0 ok / -1 error.
    virtual int doc_retire_older_versions(const std::string& keep_doc_id, int64_t now_ms,
                                          int64_t* retired) {
        (void)keep_doc_id; (void)now_ms;
        if (retired) *retired = 0;
        return -1;
    }
    /// Mark a version ready and retire the older versions of its source (as
    /// doc_retire_older_versions does) together. The SQLite store does both in one
    /// transaction: 0 both applied / -2 the row is missing or deleted, nothing
    /// applied / -1 error, nothing applied. *retired is set only on 0.
    /// This default runs the existing calls one after another, so it can return -1
    /// with the ready write already applied.
    /// `ready_message` is stored with the ready status (empty = none): a caveat the
    /// document API reports as a warning, written in the same step as ready.
    virtual int doc_publish_version(const std::string& doc_id, int64_t now_ms,
                                    int64_t* retired, const std::string& ready_message = "") {
        if (retired) *retired = 0;
        const int rc = doc_update_status(doc_id, DocStatus::kReady, ready_message);
        if (rc != 0) return rc;
        CortrixDoc row;
        if (doc_get(doc_id, row) != 0) return -1;
        if (row.source_type != "http_upload" && row.source_type != "watch_dir") return 0;
        return doc_retire_older_versions(doc_id, now_ms, retired) == 0 ? 0 : -1;
    }
    /// Soft-delete a version of an uploaded or watched file whose publication failed,
    /// recording its status and error_message, but only while it is neither deleted
    /// nor ready and an older live version of its source exists. One statement in the
    /// SQLite store, refused (-1) while the connection is inside a transaction.
    /// 0 withdrawn / -2 not withdrawn / -1 error. This default withdraws nothing.
    virtual int doc_withdraw_version(const std::string& doc_id, int64_t now_ms,
                                     const std::string& error_message) {
        (void)doc_id; (void)now_ms; (void)error_message;
        return -2;
    }
    /// Restore a soft-deleted row (as doc_restore does) only while no other row of its
    /// source is live. One statement in the SQLite store: 0 restored / -2 nothing
    /// changed (no row, a row that is not deleted, or a live row of its source) /
    /// -1 error. This default checks first and then restores, so it is not atomic.
    virtual int doc_restore_unless_superseded(const std::string& doc_id) {
        CortrixDoc row;
        const int got = doc_get(doc_id, row);
        if (got != 0) return got == -2 ? -2 : -1;
        if (row.status != DocStatus::kDeleted) return -2;
        CortrixDoc live;
        const int lrc = doc_find_by_source(row.source_type, row.source_path, live);
        if (lrc == 0) return -2;
        if (lrc != -2) return -1;
        return doc_restore(doc_id);
    }
    /// The status a soft-deleted row had when it was deleted. nullopt means unknown:
    /// a row deleted before the store recorded it, or a backend that does not record
    /// it (the default). 0 ok / -1 error / -2 no such row.
    virtual int doc_get_deleted_from_status(const std::string& doc_id,
                                            std::optional<std::string>* out) {
        (void)doc_id;
        if (out) out->reset();
        return 0;
    }
    /// When the row was soft-deleted (deleted_at, ms). nullopt for a live row, or for a
    /// backend that does not record it (the default). 0 ok / -1 error / -2 no such row.
    virtual int doc_get_deleted_at(const std::string& doc_id, std::optional<int64_t>* out) {
        (void)doc_id;
        if (out) out->reset();
        return 0;
    }
    /// Stage 2 candidates: soft-deleted docs whose deleted_at <= cutoff_ms. 0 ok.
    virtual int doc_list_deleted_before(int64_t cutoff_ms, std::vector<CortrixDoc>& out) {
        (void)cutoff_ms; (void)out; return -1;
    }
    virtual int doc_list_by_status(DocStatus status,
                                    std::vector<CortrixDoc>& out) = 0;
    virtual int doc_find_by_source(const std::string& source_type,
                                    const std::string& source_path,
                                    CortrixDoc& doc) = 0;
    virtual int doc_find_by_hash(const std::string& content_hash,
                                  CortrixDoc& doc) = 0;
    /// Number of documents, not counting the synthetic memory document (kMemoryDocId).
    virtual int doc_count(int64_t* count) = 0;

    // ---- Block CRUD ----
    virtual int block_insert(CortrixBlock& block) = 0;
    virtual int block_get(uint64_t block_id, CortrixBlock& block) = 0;
    virtual int block_get_by_doc(const std::string& doc_id,
                                  std::vector<CortrixBlock>& out) = 0;
    virtual int block_delete_by_doc(const std::string& doc_id) = 0;
    virtual int block_count(int64_t* count) = 0;
    // Count blocks for a specific document (default impl returns 0)
    virtual int block_count_by_doc(const std::string& doc_id, int64_t* count) {
        (void)doc_id; *count = 0; return 0;
    }
    // Count only the CHILD blocks of a document — the retrievable text units.
    //
    // Distinct from block_count_by_doc on purpose: that one is a bare COUNT(*) over
    // `blocks`, so it also counts the F08 metadata block and, once enrichment runs,
    // the hype-question and doc-summary blocks. Using it as a coverage denominator
    // would make the SAME document report different coverage on an LLM-enabled and
    // an LLM-free deployment, which is the one property a coverage number must not
    // have. A child block is identified by a non-empty child_id.
    // Default impl returns 0 so the lightweight test fakes need not override.
    virtual int child_block_count_by_doc(const std::string& doc_id, int64_t* count) {
        (void)doc_id;
        *count = 0;
        return 0;
    }

    // ---- Parent CRUD (F34 `parents` table; A unified-blocks) ----
    // parents is a per-Unit table KEPT under A (child chunks moved to `blocks`). The
    // SPC write path inserts parents on the SAME store.db handle inside the SAME F25
    // transaction as the doc's child-blocks (ARCH §3.2 atomic write), so the write
    // lives on this unified store rather than a second handle/wrapper. Default impls
    // return -1 (not implemented) so the many lightweight test fakes/stubs need not
    // override. Return convention: 0 ok, -1 error, -2 not found, -3 already exists.
    virtual int parent_insert(CortrixParent& parent) { (void)parent; return -1; }
    virtual int parent_get(const std::string& parent_id, CortrixParent& out) {
        (void)parent_id; (void)out; return -1;
    }

    // ---- Full-text search (FTS5) ----
    virtual int search_fulltext(const std::string& query, int top_k,
                                 std::vector<SearchResult>& results) = 0;

    // ---- Metadata filter (Phase 1) ----
    // MVP returns -1 (not implemented), Query Engine does post-filter in memory.
    virtual int search_metadata(const std::string& filter, int top_k,
                                 std::vector<SearchResult>& results) = 0;

    // ---- Raw SQLite handle (D3.5 F03/F07 enrichment persistence) ----
    // The SPC ingest write persists per-block enrichment — F03 enriched_score +
    // entities (enricher_store.h), later F07 semantic_score — by calling the free
    // functions over this underlying handle, inside the same F25 logical write as
    // block_insert. Only the SQLite-backed store returns a real handle; every other
    // impl (test fakes, future backends) returns nullptr and the caller skips the
    // enrichment write (the core block row is already persisted via block_insert).
    // sqlite3 is an opaque forward-declared C type, so exposing it pulls no
    // strong-typed Feature dependency into the store interface (β layering kept).
    virtual sqlite3* db_handle() { return nullptr; }
};

}  // namespace cortrix
