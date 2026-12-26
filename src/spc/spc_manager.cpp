#include <cstdint>
#include "cortrix/spc/parser_factory.h"
#include "cortrix/spc/spc_manager.h"
#include "cortrix/spc/spc_pipeline.h"
#include "cortrix/resource/namespace_facade.h"  // D3.5 wire⑤: per-task NamespaceFacade
#include <algorithm>
#include <cctype>
#include <chrono>
#include <fstream>
#include <cstdio>
#include <string>
#include <utility>

namespace cortrix {

namespace {

std::string UploadTempPath(const std::string& doc_id, const std::string& filename) {
    const auto separator = filename.find_last_of("/\\");
    const auto last_component = separator == std::string::npos
        ? filename : filename.substr(separator + 1);
    // Keep extension-only names such as .md recognizable to the parser.
    const auto extension = spc::DocumentParserFactory::ExtractExtension("_" + last_component);
    std::string path = "/tmp/cortrix_spc_" + doc_id;
    if (!extension.empty() && extension.size() <= 16 &&
        std::all_of(extension.begin(), extension.end(), [](unsigned char c) {
            return std::isalnum(c) != 0;
        })) {
        path += "." + extension;
    }
    return path;
}

// Ends one running task for doc_id when it goes out of scope, however the work ends.
class RunningTaskGuard {
public:
    RunningTaskGuard(SPCTaskQueue& queue, std::string doc_id)
        : queue_(queue), doc_id_(std::move(doc_id)) {}
    ~RunningTaskGuard() { queue_.FinishTask(doc_id_); }
    RunningTaskGuard(const RunningTaskGuard&) = delete;
    RunningTaskGuard& operator=(const RunningTaskGuard&) = delete;

private:
    SPCTaskQueue& queue_;
    std::string doc_id_;
};

}  // namespace

SPCManager::SPCManager(const SPCConfig& config,
                       resource::INamespacePool& pool,
                       std::unique_ptr<SPCPipeline> pipeline)
    : config_(config),
      pool_(&pool),
      pipeline_(std::move(pipeline)),
      queue_(config.max_queue_size) {}

SPCManager::~SPCManager() {
    Stop();
}

Status SPCManager::Submit(std::shared_ptr<SPCTask> task) {
    if (!running_.load()) {
        return Status::Unavailable("SPCManager not running");
    }

    // [D3.5 wire · gap②] Disk pressure gate (F24 §6, F24-4 decision A): at CRIT
    // refuse NEW task admission. Catch-all for the non-HTTP ingest paths (watcher /
    // CDC submit directly here); the HTTP upload route already rejected earlier with
    // the full Agent-friendly 507 body, before doc/blob were written.
    if (write_reject_probe_ && write_reject_probe_()) {
        return Status::Unavailable(
            "CX_ERR_DISK_FULL: disk usage critical, new writes rejected");
    }

    // Assign task ID
    task->task_id = next_task_id_.fetch_add(1);
    task->created_at_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    int rc = queue_.Push(std::move(task));
    if (rc != 0) {
        return Status::Unavailable("SPC task queue full");
    }
    return Status::Ok();
}

int SPCManager::CancelQueuedVersions(const std::string& namespace_name,
                                      const std::string& source_type,
                                      const std::string& source_path) {
    return queue_.CancelQueuedVersions(namespace_name, source_type, source_path);
}

bool SPCManager::HasQueuedTask(const std::string& doc_id) const {
    return queue_.HasQueuedTask(doc_id);
}

bool SPCManager::HasActiveTask(const std::string& doc_id) const {
    // Queued first, then running: a task moves from one to the other under the
    // queue's lock and never back, so this order cannot miss it in between.
    return HasQueuedTask(doc_id) || queue_.IsRunning(doc_id);
}

int SPCManager::ProcessParsedDoc(spc::ParsedDoc& parsed, SPCTask& task) {
    // This work does not come through the queue, so it counts itself as running for
    // its doc_id until it returns (HasActiveTask).
    queue_.BeginRunning(task.doc_id);
    RunningTaskGuard running(queue_, task.doc_id);

    // Per-task façade over the F05 pool, mirroring WorkerLoop — but the F42 async path has
    // already parsed (F06 in DocumentProcessor), so no blob→temp extraction is needed here.
    resource::NamespaceFacade facade(*pool_, task.namespace_name);
    Status acq = facade.Acquire();
    if (!acq.ok()) {
        task.stage = SPCStage::kError;
        task.error_message =
            "namespace acquire failed: " + task.namespace_name + ": " + acq.message();
        return -1;
    }
    // The F42 async path (DocumentProcessor → here) carries a doc_id that has NO
    // documents row yet — unlike the upload path, where upload_handler creates the doc
    // before enqueuing. The post-parse stages (F25 write) insert blocks that
    // FK→documents(doc_id), so the row must exist first or block_insert fails with
    // CX_ERR_SPC_PROCESS_FAILED. Create it from the task (doc_get guard keeps this
    // idempotent / avoids a duplicate-PK INSERT), mirroring upload_handler.
    CortrixDoc existing;
    if (facade.store().doc_get(task.doc_id, existing) != 0) {
        CortrixDoc doc;
        doc.doc_id = task.doc_id;
        doc.source_type = task.source_type.empty() ? "file" : task.source_type;
        doc.source_path = task.source_path;
        doc.content_hash = task.content_hash;
        doc.mime_type = task.mime_type;
        doc.file_size = task.file_size;
        doc.processing_level = task.processing_level;
        doc.status = DocStatus::kProcessing;
        // Persist caller-supplied document metadata onto the row, mirroring
        // upload_handler (doc.metadata_json = req.metadata_json). The F42 async batch
        // path dropped this, so user metadata (e.g. an external corpus id) survived
        // only inside the F08 META block and never round-tripped to query results
        // (post_filter reads documents.metadata_json). System/block metadata still wins
        // on key collision via post_filter's doc→block overlay.
        doc.metadata_json = task.metadata_json;
        if (facade.store().doc_create(doc) != 0) {
            task.stage = SPCStage::kError;
            task.error_message = "doc_create failed for doc_id=" + task.doc_id;
            facade.store().doc_update_status(task.doc_id, DocStatus::kError,
                                             task.error_message);
            return -1;
        }
    } else if (existing.status == DocStatus::kDeleted) {
        // A re-submission of a deleted document's id is refused before any
        // processing: going on would bring the row back with a second set of chunks
        // next to the first, and the delete is the caller's latest intent.
        task.stage = SPCStage::kError;
        task.error_message = "document " + task.doc_id +
                             " is deleted; restore it with POST /api/v1/gc/restore or "
                             "submit it under a new doc_id";
        task.error_code = "CX_ERR_DOC_DELETED";
        return -1;
    } else {
        facade.store().doc_update_status(task.doc_id, DocStatus::kProcessing);
    }
    int rc = pipeline_->ProcessParsed(parsed, task, facade);
    if (rc != 0 && task.stage == SPCStage::kError) {
        facade.store().doc_update_status(task.doc_id, DocStatus::kError, task.error_message);
    }
    return rc;
}

void SPCManager::SetDocSummaryEnqueue(
    std::function<void(const async::SubmitRequest&)> fn) {
    if (pipeline_) pipeline_->SetDocSummaryEnqueue(std::move(fn));
}

void SPCManager::SetMemoryBlockWriteHook(std::function<void(const SPCTask&)> fn) {
    if (pipeline_) pipeline_->SetMemoryBlockWriteHook(std::move(fn));
}

void SPCManager::SetEnricherChain(cortrix::spc::EnricherChain* chain) {
    if (pipeline_) pipeline_->SetEnricherChain(chain);
}

void SPCManager::SetSparseIndexRegistry(
    cortrix::retrieval::SparseIndexRegistry* registry) {
    if (pipeline_) pipeline_->SetSparseIndexRegistry(registry);
}

void SPCManager::SetCleaningConfigResolver(
    std::function<cortrix::spc::CleaningConfig(const std::string& ns_id)> fn) {
    if (pipeline_) pipeline_->SetCleaningConfigResolver(std::move(fn));
}

void SPCManager::SetWriteRejectProbe(std::function<bool()> probe) {
    write_reject_probe_ = std::move(probe);
}

void SPCManager::Start() {
    if (running_.exchange(true)) return;  // Already running

    int worker_count = std::max(1, config_.worker_count);
    for (int i = 0; i < worker_count; ++i) {
        workers_.emplace_back(&SPCManager::WorkerLoop, this);
    }
}

void SPCManager::Stop() {
    if (!running_.exchange(false)) return;  // Already stopped

    queue_.Stop();
    for (auto& w : workers_) {
        if (w.joinable()) w.join();
    }
    workers_.clear();
}

std::vector<std::shared_ptr<SPCTask>> SPCManager::DrainRemainingTasks() {
    Stop();  // idempotent; joins workers so no concurrent Pop touches the queue
    return queue_.DrainRemaining();
}

size_t SPCManager::QueueSize() const {
    return queue_.Size();
}

SPCStage SPCManager::GetTaskStage(int64_t task_id) const {
    (void)task_id;
    // MVP: No task tracking map. Return kQueued as default.
    // In Phase 2, maintain a map of task_id -> SPCTask* for status lookup.
    return SPCStage::kQueued;
}

void SPCManager::WorkerLoop() {
    while (running_.load()) {
        auto task = queue_.Pop();
        if (!task) {
            if (!running_.load()) break;
            continue;
        }
        // Pop counted the task as running; it stays so until this iteration ends,
        // after the error write, on every path below.
        RunningTaskGuard running(queue_, task->doc_id);

        if (task->cancelled.load()) continue;

        // Per-task façade over the F05 pool (D-I5a per-request Acquire/Release):
        // the destructor releases the bundle when this iteration ends.
        resource::NamespaceFacade facade(*pool_, task->namespace_name);
        Status acq = facade.Acquire();
        if (!acq.ok()) {
            task->stage = SPCStage::kError;
            task->error_message =
                "namespace acquire failed: " + task->namespace_name + ": " + acq.message();
            continue;
        }

        // Update doc status to processing. The write refuses a deleted row, and a task
        // whose document was deleted while it waited is not processed: its blocks
        // would only be left for the collector to remove.
        if (facade.store().doc_update_status(task->doc_id, DocStatus::kProcessing) == -2) {
            CortrixDoc row;
            if (facade.store().doc_get(task->doc_id, row) == 0 &&
                row.status == DocStatus::kDeleted) {
                task->stage = SPCStage::kError;
                task->error_message = "document deleted before processing";
                task->error_code = "CX_ERR_DOC_DELETED";
                continue;
            }
        }

        // For HTTP uploads, extract blob to temp file so the parser can read it
        std::string original_source_path = task->source_path;
        std::string temp_path;
        if (task->source_type == "http_upload") {
            std::vector<uint8_t> blob_data;
            int brc = facade.blob().load(task->namespace_name, task->doc_id, blob_data);
            if (brc != 0 || blob_data.empty()) {
                task->stage = SPCStage::kError;
                task->error_message = "blob load failed for doc_id=" + task->doc_id;
                facade.store().doc_update_status(task->doc_id, DocStatus::kError,
                                                 task->error_message);
                continue;
            }
            // Index the uploaded file's own name, not the temp copy's.
            if (task->original_filename.empty()) task->original_filename = task->source_path;
            // Keep the upload name out of the temp path because it may contain
            // path separators or exceed the filesystem's name limit.
            temp_path = UploadTempPath(task->doc_id, task->source_path);
            std::ofstream ofs(temp_path, std::ios::binary);
            if (!ofs.is_open()) {
                task->stage = SPCStage::kError;
                task->error_message = "cannot create temp file: " + temp_path;
                facade.store().doc_update_status(task->doc_id, DocStatus::kError,
                                                 task->error_message);
                continue;
            }
            ofs.write(reinterpret_cast<const char*>(blob_data.data()), blob_data.size());
            ofs.close();
            task->source_path = temp_path;
        }

        // Execute pipeline
        int rc = pipeline_->Process(*task, facade);

        // Clean up temp file
        if (!temp_path.empty()) {
            std::remove(temp_path.c_str());
            task->source_path = original_source_path;
        }

        if (rc != 0 && task->stage == SPCStage::kError) {
            // Update doc status to error
            facade.store().doc_update_status(task->doc_id, DocStatus::kError,
                                             task->error_message);
        }
    }
}

}  // namespace cortrix
