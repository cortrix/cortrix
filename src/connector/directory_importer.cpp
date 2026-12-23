#include <cstdint>
#include "cortrix/connector/directory_importer.h"
#include "cortrix/connector/file_utils.h"
#include "cortrix/logging/logging.h"
#include "cortrix/resource/namespace_facade.h"  // D3.5 wire⑤c: per-op NamespaceFacade
#include <filesystem>
#include <chrono>
#include <unordered_map>

namespace cortrix {

static const char* kModule = "DirImporter";

// --- ImportStats ---

std::string ImportStats::ToString() const {
    return fmt::format(
        "total={} imported={} updated={} skipped_unchanged={} "
        "skipped_filtered={} skipped_error={} deleted={} elapsed={:.2f}s",
        total_files, imported, updated, skipped_unchanged,
        skipped_filtered, skipped_error, deleted, elapsed_s);
}

// --- DirectoryImporter ---

DirectoryImporter::DirectoryImporter(const WatchDirConfig& config,
                                     cortrix::resource::INamespacePool& pool,
                                     SPCManager& spc_mgr)
    : config_(config), pool_(pool), spc_mgr_(spc_mgr) {
    // F21: build the file filter at construction. The filter depends only on
    // config_ (fixed for this importer's lifetime), so it must be ready even
    // before Start() — DirWatcherRegistry may fan events into HandleFileEvents()
    // before an initial scan (e.g. when subscribed with autostart=false).
    FilterConfig fc;
    fc.ignore_patterns = config_.ignore_patterns;
    fc.allowed_extensions = config_.allowed_extensions;
    filter_ = std::make_unique<FileFilter>(fc);
}

DirectoryImporter::~DirectoryImporter() {
    Stop();
}

Status DirectoryImporter::Start() {
    if (config_.data_dir.empty()) {
        CORTRIX_LOG_INFO(kModule, "no data_dir configured, directory import disabled");
        return Status::Ok();
    }

    namespace fs = std::filesystem;
    std::error_code ec;

    if (!fs::exists(config_.data_dir, ec)) {
        return Status::NotFound("data_dir not found: " + config_.data_dir);
    }
    if (!fs::is_directory(config_.data_dir, ec)) {
        return Status::InvalidArgument("data_dir is not a directory: " + config_.data_dir);
    }

    // Resolve to absolute path
    auto abs_path = fs::canonical(config_.data_dir, ec);
    if (ec) {
        return Status::Internal("failed to resolve data_dir: " + ec.message());
    }
    config_.data_dir = abs_path.string();

    // filter_ is built in the constructor (config-only dependency); no need to
    // recreate it here.

    // Initial scan
    auto scan_status = InitialScan();
    if (!scan_status.ok()) {
        return scan_status;
    }

    // F21: OS watcher creation removed — DirWatcherRegistry owns a single
    // FileWatcher per directory and fans events out to every subscribed
    // namespace's importer via HandleFileEvents(). The importer is "active"
    // once its initial scan has completed and is ready to process events.
    running_ = true;
    CORTRIX_LOG_INFO(kModule, "importer ready for ns={} dir={}",
                    config_.namespace_name, config_.data_dir);

    return Status::Ok();
}

void DirectoryImporter::Stop() {
    // F21: no OS watcher to stop here (owned by DirWatcherRegistry). Idempotent.
    running_ = false;
}

ImportStats DirectoryImporter::GetStats() const {
    std::lock_guard<std::mutex> lock(stats_mu_);
    return stats_;
}

bool DirectoryImporter::IsWatching() const {
    return running_.load();
}

Status DirectoryImporter::InitialScan() {
    namespace fs = std::filesystem;

    auto start_time = std::chrono::steady_clock::now();
    CORTRIX_LOG_INFO(kModule, "starting initial scan: {}", config_.data_dir);

    std::vector<std::string> files_to_process;
    int64_t total_files = 0;
    int64_t skipped_filtered = 0;

    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(
             config_.data_dir,
             fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); ) {

        if (ec) {
            CORTRIX_LOG_WARN(kModule, "directory scan error: {}", ec.message());
            ec.clear();
            ++it;
            continue;
        }

        const auto& entry = *it;

        if (entry.is_directory(ec)) {
            std::string dir_name = entry.path().filename().string();
            if (!config_.recursive || !filter_->ShouldTraverse(dir_name)) {
                it.disable_recursion_pending();
            }
            ++it;
            continue;
        }

        if (!entry.is_regular_file(ec)) {
            ++it;
            continue;
        }

        total_files++;
        std::string path = entry.path().string();

        if (!filter_->ShouldImport(path)) {
            skipped_filtered++;
            ++it;
            continue;
        }

        files_to_process.push_back(path);
        ++it;
    }

    {
        std::lock_guard<std::mutex> lock(stats_mu_);
        stats_.total_files = total_files;
        stats_.skipped_filtered = skipped_filtered;
    }

    CORTRIX_LOG_INFO(kModule, "scan found {} files, {} to process, {} filtered",
                    total_files, files_to_process.size(), skipped_filtered);

    // Process files in batches
    int64_t processed = 0;
    int consecutive_errors = 0;
    for (const auto& file_path : files_to_process) {
        auto status = ProcessFile(file_path);
        processed++;

        if (!status.ok()) {
            consecutive_errors++;
            if (config_.error_threshold > 0 &&
                consecutive_errors >= config_.error_threshold) {
                CORTRIX_LOG_ERROR(kModule,
                    "error_threshold ({}) reached after {} consecutive errors, aborting scan",
                    config_.error_threshold, consecutive_errors);
                break;
            }
        } else {
            consecutive_errors = 0;
        }

        if (config_.scan_batch_size > 0 &&
            processed % config_.scan_batch_size == 0) {
            std::lock_guard<std::mutex> lock(stats_mu_);
            CORTRIX_LOG_INFO(kModule, "scan progress: {}/{} processed, {} imported, {} skipped",
                            processed, files_to_process.size(),
                            stats_.imported, stats_.skipped_unchanged);
        }
    }

    auto end_time = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(stats_mu_);
        stats_.elapsed_s = std::chrono::duration<double>(end_time - start_time).count();
    }

    // After processing existing files, clean up docs whose files were deleted
    // while the server was offline (FSEvents would have missed those deletions).
    CleanupStaleDocs();

    auto final_stats = GetStats();
    CORTRIX_LOG_INFO(kModule, "initial scan complete: {}", final_stats.ToString());

    return Status::Ok();
}

void DirectoryImporter::CleanupStaleDocs() {
    cortrix::resource::NamespaceFacade facade(pool_, config_.namespace_name);
    cortrix::Status acq = facade.Acquire();
    if (!acq.ok()) return;

    // Normalize prefix: no trailing slash
    std::string prefix = config_.data_dir;
    while (!prefix.empty() && prefix.back() == '/') prefix.pop_back();

    // Collect all watch_dir docs under this data_dir from the DB
    std::vector<CortrixDoc> candidates;
    for (auto status : {DocStatus::kReady, DocStatus::kPending,
                        DocStatus::kProcessing, DocStatus::kError, DocStatus::kStale}) {
        std::vector<CortrixDoc> batch;
        facade.store().doc_list_by_status(status, batch);
        for (auto& d : batch) {
            if (d.source_type != "watch_dir") continue;
            if (d.source_path == prefix ||
                d.source_path.substr(0, prefix.size() + 1) == prefix + "/") {
                candidates.push_back(std::move(d));
            }
        }
    }

    namespace fs = std::filesystem;
    int64_t removed = 0;
    for (const auto& doc : candidates) {
        std::error_code ec;
        if (!fs::exists(doc.source_path, ec)) {
            HandleFileDeletion(doc.source_path);
            removed++;
        }
    }

    if (removed > 0) {
        CORTRIX_LOG_INFO(kModule, "stale doc cleanup: {} file(s) removed from DB (deleted while offline): {}",
                        removed, config_.data_dir);
    }
}

Status DirectoryImporter::ProcessFile(const std::string& file_path) {
    // D5 edge case #5: resolve symlinks to canonical path to avoid duplicates
    std::string resolved = ResolvePath(file_path);
    if (resolved.empty()) {
        CORTRIX_LOG_WARN(kModule, "failed to resolve path: {}", file_path);
        std::lock_guard<std::mutex> lock(stats_mu_);
        stats_.skipped_error++;
        return Status::Internal("path resolution failed");
    }
    const std::string& effective_path = resolved;

    // Acquire the namespace bundle for the lifetime of this operation (the
    // façade's store() view is valid only while the façade lives).
    cortrix::resource::NamespaceFacade facade(pool_, config_.namespace_name);
    cortrix::Status acq = facade.Acquire();
    if (!acq.ok()) {
        CORTRIX_LOG_ERROR(kModule, "namespace acquire failed: {}: {}",
                          config_.namespace_name, acq.message());
        std::lock_guard<std::mutex> lock(stats_mu_);
        stats_.skipped_error++;
        return Status::NotFound("namespace not found");
    }

    // Compute file hash
    std::string content_hash;
    int rc = ComputeFileHash(effective_path, content_hash);
    if (rc != 0) {
        CORTRIX_LOG_WARN(kModule, "failed to compute hash for: {}", effective_path);
        std::lock_guard<std::mutex> lock(stats_mu_);
        stats_.skipped_error++;
        return Status::Internal("hash computation failed");
    }

    // Check if document already exists (using resolved path for dedup)
    CortrixDoc existing_doc;
    rc = facade.store().doc_find_by_source("watch_dir", effective_path, existing_doc);

    if (rc == -2) {
        // New file - create document and enqueue SPC
        CortrixDoc doc = MakeWatchedDocument(effective_path, content_hash);
        const std::string mime_type = doc.mime_type;

        rc = facade.store().doc_create(doc);
        if (rc != 0) {
            CORTRIX_LOG_WARN(kModule, "doc_create failed for: {}", effective_path);
            std::lock_guard<std::mutex> lock(stats_mu_);
            stats_.skipped_error++;
            return Status::Internal("doc_create failed");
        }

        // Enqueue SPC task
        auto task = std::make_shared<SPCTask>();
        task->doc_id = doc.doc_id;
        task->namespace_name = config_.namespace_name;
        task->source_path = effective_path;
        task->source_type = "watch_dir";
        task->content_hash = content_hash;
        task->mime_type = mime_type;
        task->priority = SPCPriority::kP2;  // batch import = low priority
        task->is_update = false;

        auto submit_status = spc_mgr_.Submit(task);
        if (!submit_status.ok()) {
            CORTRIX_LOG_WARN(kModule, "SPC submit failed for doc_id={}: {}",
                            doc.doc_id, submit_status.message());
        }

        std::lock_guard<std::mutex> lock(stats_mu_);
        stats_.imported++;
        return Status::Ok();

    } else if (rc == 0) {
        // Existing document - check for content change
        if (existing_doc.content_hash == content_hash) {
            // Hash unchanged. A version that is pending, failed, or left processing, and
            // that no task will process (the server stopped mid-import, a run failed, or
            // a task ended without marking it ready), never finished: it is processed
            // again. While a task for it is queued or running, that task will.
            const bool unfinished = existing_doc.status == DocStatus::kPending ||
                                    existing_doc.status == DocStatus::kError ||
                                    existing_doc.status == DocStatus::kProcessing;
            if (unfinished && spc_mgr_.HasActiveTask(existing_doc.doc_id)) {
                CORTRIX_LOG_DEBUG(kModule, "file unchanged, its version will be processed: {}",
                                  effective_path);
                std::lock_guard<std::mutex> lock(stats_mu_);
                stats_.skipped_unchanged++;
                return Status::Ok();
            }
            // A version that already holds blocks stored an attempt that was never
            // published. Processing it again in place would collide with its
            // document-level metadata block, or store a second copy of its blocks, so it
            // gets a new version below instead, as changed content does. The count is
            // read after the active check, so no task can add blocks under it; a count
            // that cannot be read is taken to mean blocks.
            int64_t stored_blocks = 0;
            const bool holds_attempt =
                unfinished &&
                (facade.store().block_count_by_doc(existing_doc.doc_id, &stored_blocks) != 0 ||
                 stored_blocks > 0);
            if (unfinished && !holds_attempt) {
                CORTRIX_LOG_INFO(kModule, "re-enqueue unprocessed doc: doc_id={}, status={}, path={}",
                                existing_doc.doc_id,
                                existing_doc.status == DocStatus::kPending ? "pending"
                                : existing_doc.status == DocStatus::kError ? "error"
                                                                           : "processing",
                                effective_path);
                // Cancel first, in case a task for this path is queued after the check
                // above: processing the same content twice only adds a second copy.
                spc_mgr_.CancelQueuedVersions(config_.namespace_name, "watch_dir",
                                              effective_path);
                auto task = std::make_shared<SPCTask>();
                task->doc_id = existing_doc.doc_id;
                task->namespace_name = config_.namespace_name;
                task->source_path = effective_path;
                task->source_type = "watch_dir";
                task->content_hash = content_hash;
                task->mime_type = existing_doc.mime_type;
                task->priority = SPCPriority::kP2;
                task->is_update = false;
                spc_mgr_.Submit(task);

                std::lock_guard<std::mutex> lock(stats_mu_);
                stats_.imported++;
                return Status::Ok();
            }

            if (!unfinished) {
                CORTRIX_LOG_DEBUG(kModule, "file unchanged: {}", effective_path);
                std::lock_guard<std::mutex> lock(stats_mu_);
                stats_.skipped_unchanged++;
                return Status::Ok();
            }
            CORTRIX_LOG_INFO(kModule,
                             "unfinished version holds a stored attempt, so a new version "
                             "replaces it: doc_id={}, path={}",
                             existing_doc.doc_id, effective_path);
        }

        // A new version, created exactly as a new file is: for changed content, and
        // for unchanged content whose unfinished version holds a stored attempt. The
        // version that answers queries keeps doing so until the new one is ready,
        // which then retires every older version. Reprocessing the previous row in
        // place would store a second set of chunks next to the first.
        spc_mgr_.CancelQueuedVersions(config_.namespace_name, "watch_dir", effective_path);

        CortrixDoc version = MakeWatchedDocument(effective_path, content_hash);
        rc = facade.store().doc_create(version);
        if (rc != 0) {
            CORTRIX_LOG_WARN(kModule, "doc_create failed for new version of: {}",
                             effective_path);
            std::lock_guard<std::mutex> lock(stats_mu_);
            stats_.skipped_error++;
            return Status::Internal("doc_create failed");
        }

        auto task = std::make_shared<SPCTask>();
        task->doc_id = version.doc_id;
        task->namespace_name = config_.namespace_name;
        task->source_path = effective_path;
        task->source_type = "watch_dir";
        task->content_hash = content_hash;
        task->mime_type = version.mime_type;  // re-detected: the format may have changed
        task->priority = SPCPriority::kP1;  // watch change = medium priority
        task->is_update = true;
        task->old_doc_id = existing_doc.doc_id;

        auto submit_status = spc_mgr_.Submit(task);
        if (!submit_status.ok()) {
            CORTRIX_LOG_WARN(kModule, "SPC submit failed for update doc_id={}: {}",
                            version.doc_id, submit_status.message());
        }

        std::lock_guard<std::mutex> lock(stats_mu_);
        stats_.updated++;
        return Status::Ok();
    }

    // Other error from doc_find_by_source
    CORTRIX_LOG_WARN(kModule, "doc_find_by_source error for: {}", effective_path);
    std::lock_guard<std::mutex> lock(stats_mu_);
    stats_.skipped_error++;
    return Status::Internal("doc_find_by_source failed");
}

void DirectoryImporter::HandleFileEvents(const std::vector<FileEvent>& events) {
    // Event merging: deduplicate by path
    std::unordered_map<std::string, FileEventType> merged;

    for (const auto& ev : events) {
        if (ev.is_directory) continue;
        if (!filter_->ShouldImport(ev.path)) continue;

        auto it = merged.find(ev.path);
        if (it == merged.end()) {
            merged[ev.path] = ev.type;
        } else {
            // Merge logic
            auto prev = it->second;
            auto curr = ev.type;

            if (prev == FileEventType::kCreated && curr == FileEventType::kDeleted) {
                merged.erase(it);  // temp file, ignore
            } else if (prev == FileEventType::kCreated && curr == FileEventType::kModified) {
                // keep as Created
            } else if (prev == FileEventType::kModified && curr == FileEventType::kModified) {
                // keep latest Modified
            } else if (prev == FileEventType::kModified && curr == FileEventType::kDeleted) {
                it->second = FileEventType::kDeleted;
            } else {
                it->second = curr;
            }
        }
    }

    // Process merged events
    for (const auto& [path, type] : merged) {
        if (type == FileEventType::kCreated || type == FileEventType::kModified) {
            ProcessFile(path);
        } else if (type == FileEventType::kDeleted) {
            HandleFileDeletion(path);
        }
    }
}

CortrixDoc DirectoryImporter::MakeWatchedDocument(const std::string& effective_path,
                                                  const std::string& content_hash) const {
    CortrixDoc doc;
    doc.source_type = "watch_dir";
    doc.source_path = effective_path;
    doc.source_ref = config_.data_dir;
    doc.content_hash = content_hash;
    doc.file_size = GetFileSize(effective_path);
    doc.mime_type = DetectMimeType(effective_path);
    doc.status = DocStatus::kPending;
    // No caller title: the parser's own title is stored after parsing, if it finds one.
    doc.processing_level = 3;
    return doc;
}

Status DirectoryImporter::HandleFileDeletion(const std::string& file_path) {
    cortrix::resource::NamespaceFacade facade(pool_, config_.namespace_name);
    cortrix::Status acq = facade.Acquire();
    if (!acq.ok()) {
        return Status::NotFound("namespace not found");
    }

    // A file can have several live versions (a newer one still being processed), so
    // every live row of the path is removed: the lookup only returns live rows, and
    // each pass hard-deletes the one it found. Rows already retired are left for the
    // collector.
    int removed = 0;
    std::string last_removed;
    for (;;) {
        CortrixDoc doc;
        int rc = facade.store().doc_find_by_source("watch_dir", file_path, doc);
        if (rc == -2) break;
        if (rc != 0) {
            return Status::Internal("doc_find_by_source failed");
        }
        if (doc.doc_id == last_removed) {
            // doc_delete reported success but the row is still there; do not loop.
            return Status::Internal("doc_delete left the row in place during cascade");
        }

        // Cancel any in-flight SPC tasks, once per file: the cancel matches by path,
        // so it covers the queued task of every version.
        if (removed == 0) {
            spc_mgr_.CancelQueuedVersions(config_.namespace_name, "watch_dir", file_path);
        }

        // Per D5 design: set Document status to 'deleting' before cascade
        int urc = facade.store().doc_update_status(doc.doc_id, DocStatus::kDeleting);
        if (urc != 0) {
            CORTRIX_LOG_WARN(kModule, "failed to set kDeleting for doc_id={}", doc.doc_id);
            // Continue with best-effort cascade despite status update failure
        }

        // Cascade delete: blocks (vector index entries) + document. The vector index key
        // is block_id; MarkDelete is idempotent (a missing id returns Ok), so we
        // delete every block unconditionally — no hnsw_node_id guard needed.
        std::vector<CortrixBlock> blocks;
        facade.store().block_get_by_doc(doc.doc_id, blocks);

        int hnsw_errors = 0;
        for (const auto& block : blocks) {
            cortrix::Status vrc = facade.vec_index().MarkDelete(block.block_id);
            if (!vrc.ok()) {
                CORTRIX_LOG_WARN(kModule, "vector MarkDelete failed for block_id={}: {}",
                                 block.block_id, vrc.message());
                hnsw_errors++;
            }
        }

        // Delete document (cascades to blocks via SQLite)
        int drc = facade.store().doc_delete(doc.doc_id);
        if (drc != 0) {
            CORTRIX_LOG_ERROR(kModule, "doc_delete failed for doc_id={}, cascade incomplete", doc.doc_id);
            return Status::Internal("doc_delete failed during cascade");
        }

        // Defensive blob cleanup (watch_dir typically has no blob)
        facade.blob().del(config_.namespace_name, doc.doc_id);

        CORTRIX_LOG_INFO(kModule, "file deleted, cascade cleanup: doc_id={}, path={}",
                        doc.doc_id, file_path);
        last_removed = doc.doc_id;
        ++removed;
    }

    if (removed == 0) {
        CORTRIX_LOG_DEBUG(kModule, "no document for deleted file: {}", file_path);
        return Status::Ok();
    }
    {
        std::lock_guard<std::mutex> lock(stats_mu_);
        stats_.deleted++;  // one per file, however many versions it had
    }

    return Status::Ok();
}

int DirectoryImporter::DeleteAllDocs() {
    cortrix::resource::NamespaceFacade facade(pool_, config_.namespace_name);
    cortrix::Status acq = facade.Acquire();
    if (!acq.ok()) {
        CORTRIX_LOG_WARN(kModule, "DeleteAllDocs: namespace acquire failed: {}: {}",
                         config_.namespace_name, acq.message());
        return -1;
    }

    // Normalize prefix: no trailing slash
    std::string prefix = config_.data_dir;
    while (!prefix.empty() && prefix.back() == '/') prefix.pop_back();

    // Collect all docs across all statuses, filter by watch_dir + path prefix
    std::vector<CortrixDoc> candidates;
    for (auto status : {DocStatus::kReady, DocStatus::kPending,
                        DocStatus::kProcessing, DocStatus::kError, DocStatus::kStale}) {
        std::vector<CortrixDoc> batch;
        facade.store().doc_list_by_status(status, batch);
        for (auto& d : batch) {
            if (d.source_type != "watch_dir") continue;
            if (d.source_path == prefix ||
                d.source_path.substr(0, prefix.size() + 1) == prefix + "/") {
                candidates.push_back(std::move(d));
            }
        }
    }

    int deleted = 0;
    for (const auto& doc : candidates) {
        Status s = HandleFileDeletion(doc.source_path);
        if (s.ok()) {
            deleted++;
        } else {
            CORTRIX_LOG_WARN(kModule, "DeleteAllDocs: failed path={}: {}", doc.source_path, s.message());
        }
    }

    CORTRIX_LOG_INFO(kModule, "DeleteAllDocs: {} doc(s) removed from {}", deleted, config_.data_dir);
    return deleted;
}

}  // namespace cortrix
