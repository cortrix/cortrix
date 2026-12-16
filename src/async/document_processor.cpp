#include "cortrix/async/document_processor.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include "cortrix/async/f42_error.h"
#include "cortrix/spc/parser.h"
#include "cortrix/spc/parser_errors.h"
#include "cortrix/spc/spc_manager.h"
#include "cortrix/spc/spc_router.h"
#include "cortrix/spc/spc_task.h"

namespace cortrix::async {

namespace {
// Size in bytes of the file the task parsed; 0 when there is none or it can't be read.
int64_t FileSizeOrZero(const std::string& path) {
    if (path.empty()) return 0;
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    return ec ? 0 : static_cast<int64_t>(size);
}
}  // namespace

DocumentProcessor::DocumentProcessor(TaskManager* mgr,
                                     spc::DocumentParserFactory* factory,
                                     const IGlobalConfig* config,
                                     CancelChecker cancel_checker,
                                     cortrix::SPCManager* spc_mgr,
                                     std::string managed_input_dir)
    : mgr_(mgr),
      factory_(factory),
      config_(config),
      cancel_checker_(std::move(cancel_checker)),
      finalizer_(mgr, std::move(managed_input_dir)),
      spc_mgr_(spc_mgr) {
    if (!cancel_checker_) {
        // Default: poll the persisted cancel_requested flag via the manager.
        cancel_checker_ = [this](const std::string& task_id) {
            auto t = mgr_->GetTask(task_id);
            return t.ok() && t.value().cancel_requested;
        };
    }
}

int DocumentProcessor::AsyncMaxPages() const {
    if (config_) {
        auto r = config_->GetInt("f42.async_max_pages");
        if (r.ok()) return r.value();
    }
    return kDefaultAsyncMaxPages;
}

Status DocumentProcessor::ProcessTask(const TaskInfo& task) {
    // F42 §6.bis metrics — record the terminal outcome + end-to-end duration,
    // keyed on the task's task_type. The /metrics endpoint wiring is D3.5; the
    // recorder + these feed points are the D3 piece.
    const auto t_start = std::chrono::steady_clock::now();

    // Local progress accumulator mirrored into the tasks table each page.
    TaskInfo prog = task;
    prog.current_phase = task_phase::kParsing;  // topic 5 — only the parse phase is wired in D3
    prog.failed_pages.clear();

    spc::ParserOptions opts;
    opts.max_pages = AsyncMaxPages();  // topic 1.3 — async-path page cap (default 2000)

    // topic 3.1 B — chunk-index checkpoint: before processing each page, observe
    // the cancel flag and unwind if it is set. topic 5 — persist per-page progress.
    opts.on_page_progress = [this, &prog](int page, int total, bool ok) {
        if (cancel_checker_ && cancel_checker_(prog.task_id)) {
            throw CancellationException(prog.task_id);
        }
        prog.processed_pages = page;
        prog.total_pages = total;
        if (!ok) prog.failed_pages.push_back(page);
        prog.progress_pct = total > 0 ? 100.0f * static_cast<float>(page) /
                                            static_cast<float>(total)
                                      : 0.0f;
        // ETA: remaining pages × observed per-page time is wired in S3/D3.5 with a
        // real clock; D3 records -1 (unknown) until the streaming driver exists.
        prog.eta_seconds = -1;
        Status s = mgr_->UpdateProgress(prog);
        if (!s.ok()) {
            spdlog::warn("F42 progress persist failed for {}: {}", prog.task_id,
                         s.message());
        }
    };

    spc::ParsedDoc result;
    try {
        result = factory_->ParseDocument(task.filepath, opts);
    } catch (const CancellationException&) {
        // topic 3.3 A — F06 subprocess is not force-killed; the current page
        // finished naturally and the checkpoint threw. Finalize as cancelled.
        // DEFERRED → D3.5: if a downstream F25 BeginWrite had already landed
        // chunks, invoke RollbackCallback here (nothing is written in D3, so the
        // cancel is clean).
        return finalizer_.Cancel(task, t_start);
    }

    if (!result.ok()) {
        // Map the F06 ParserErrorCode → CX_ERR_PARSE_FAILED + GEN-Agent structured_data
        // (topic 5 error persistence); the finalizer persists via MarkFailed + metric.
        nlohmann::json sd = {
            {"task_id", task.task_id},
            {"page_number", result.failed_pages.empty() ? -1 : result.failed_pages.front()},
            {"parser_error", result.error_msg},
            // The parser's own code and structured context (for a double failure,
            // errors[] with each parser's reason).
            {"parser_code", ParserErrorCodeString(result.status)},
            {"parser_detail", result.structured_data},
        };
        return finalizer_.Fail(task, F42ErrorCodeString(F42ErrorCode::kParseFailed),
                               result.error_msg, sd, t_start);
    }

    // Re-check cancel after parsing, before declaring completion: a cancel that
    // arrived on the last page (so the checkpoint didn't fire again) still wins.
    if (cancel_checker_ && cancel_checker_(task.task_id)) {
        return finalizer_.Cancel(task, t_start);
    }

    // [Plan B · F42 §4.1.2] If wired to SPC, hand the parsed doc to the shared post-parse
    // stages (Chunk→F08 META→F03 enrich→embed→assemble→F25 write) via SPCManager; else
    // (standalone D3) finalize parse-only with the task's content-hash-derived doc_id.
    if (spc_mgr_) {
        SPCTask spc_task;
        spc_task.doc_id = task.doc_id;
        spc_task.namespace_name = task.namespace_id;
        // source_path is the document's identity/display name on the row (the list
        // surfaces it as "filename"), NOT the parse input — parsing already ran on
        // task.filepath above. Use the caller's original filename so batch-ingested
        // docs show their real name (mirroring upload_handler), instead of the internal
        // batch_tmp materialize path. Fall back to filepath if no filename was given.
        spc_task.source_path = task.filename.empty() ? task.filepath : task.filename;
        // The parser read the materialized copy (minted name); index the caller's name.
        spc_task.original_filename = task.filename;
        spc_task.content_hash = task.content_hash;
        spc_task.processing_level = 3;  // L3 full processing for async large docs
        spc_task.source_type = "file";
        // The row's type and size, as an uploaded file's row records them: the type
        // from the file name (SPCRouter::InferMimeType, the upload path's fallback) and
        // the size of the parsed file. Async TaskInfo carries no MIME type.
        // SPCRouter::InferBlockType tells image scans from files only, and
        // InferMimeType gives image names the same image types.
        spc_task.mime_type =
            SPCRouter::InferMimeType(task.filename.empty() ? task.filepath : task.filename);
        spc_task.file_size = FileSizeOrZero(task.filepath);
        // Carry caller-supplied document metadata (e.g. an external corpus id) so it
        // round-trips to query results (post_filter reads documents.metadata_json).
        spc_task.metadata_json = task.metadata_json;
        // §4.1.2 ② — the sync call leaves SPCTask.cancelled false; post-parse mid-flight
        // cancel is Phase 2 (cancel's main checkpoint is the F06 per-page parse above).
        int rc = spc_mgr_->ProcessParsedDoc(result, spc_task);
        if (rc != 0) {
            // A stage that knows why it failed sets its own code (a deleted document,
            // for example); every other failure keeps the generic one.
            const std::string code = spc_task.error_code.empty() ? "CX_ERR_SPC_PROCESS_FAILED"
                                                                 : spc_task.error_code;
            return finalizer_.Fail(task, code, spc_task.error_message,
                                   {{"doc_id", task.doc_id}}, t_start);
        }
    }
    return finalizer_.Complete(task, task.doc_id, t_start);
}

}  // namespace cortrix::async
