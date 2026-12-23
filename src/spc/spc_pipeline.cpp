#include <filesystem>
#include <cstdint>
#include "cortrix/spc/spc_pipeline.h"
#include "cortrix/common/doc_title.h"  // RealDocTitle / FilenameStem

#include <algorithm>
#include <nlohmann/json.hpp>
#include <chrono>
#include <optional>
#include <thread>
#include <utility>
#include <unordered_map>
#include <unordered_set>

#include "cortrix/common/utf8_utils.h"
#include "cortrix/spc/parser_factory.h"          // F06 cortrix::spc::DocumentParserFactory
#include "cortrix/spc/parser.h"                   // ParsedDoc / ParserOptions / DocumentMetadata
#include "cortrix/spc/onnx_embedder.h"
#include "cortrix/spc/block_assembler.h"
#include "cortrix/spc/spc_router.h"
#include "cortrix/chunker/parent_child_chunker.h" // F34 ParentChildChunker
#include "cortrix/chunker/i_chunker.h"            // ChunkerInput / ChunkerOutput
#include "cortrix/doc_summary/doc_fts5_index.h"   // F41 doc-level FTS5 product write hook
#include "cortrix/metadata/metadata_types.h"      // F08 GeneratorInput / MetadataBlock
#include "cortrix/spc/data_cleaner.h"              // F10 DataCleaner / spc::Block / ShouldSkipIndex
#include "cortrix/spc/index_gates.h"               // the ingest's index gates, shared with the audit and the backfill
#include "cortrix/spc_enricher.h"                  // F03 ISpcEnricher / CreateEnricher / EnrichResult
#include "cortrix/spc/enricher_chain.h"            // I1 EnricherChain (F03→F35→F38 fail-soft serial)
#include "cortrix/spc/hype_block.h"                // I3 BuildHypeQuestionBlock / FillHypeEmbedding (F38)
#include "cortrix/spc_enricher/enricher_store.h"   // F03 WriteEnrichment (enriched_score + entities persist)
#include "cortrix/spc_enricher/enrich_state_store.h"  // §3.7 enrich_state coverage rows
#include "cortrix/spc/contextual_store.h"          // I2 WriteContextualized (F35 contextualized_* cols)
#include "cortrix/retrieval/sparse_codec.h"        // Q4 F40 SparseVector
#include "cortrix/retrieval/sparse_index_registry.h"  // Q4 F40 per-NS index registry
#include "cortrix/retrieval/sparse_retriever.h"    // Q4 F40 ISparseRetriever::Add
#include "cortrix/retrieval/sparse_vec_store.h"    // Q4 F40 WriteSparseVec (blocks.sparse_vec)
#include "cortrix/scoring/score_map.h"             // F07 ScoringInput (parser/enricher/anomaly signals)
#include "cortrix/scoring/scoring_store.h"          // F07 WriteScore (semantic_score persist)
#include "cortrix/resource/namespace_facade.h"    // D3.5 wire⑤: Process over the façade
#include "cortrix/store/write_coordinator.h"      // C2: BeginWrite/Commit/Rollback
#include "cortrix/store/iindex.h"                 // M3: AddPoints
#include "cortrix/id/hash.h"                      // block_id = HashChildIdToBlockId (memory block)
#include "cortrix/id/ulid.h"                      // child_id ULID (memory block)
#include "cortrix/async/task_info.h"          // ⑤c SubmitRequest + kTaskDocSummary
#include "cortrix/common/block_types.h"
#include "cortrix/common/block_header.h"
#include "cortrix/logging/logging.h"

namespace cortrix {

namespace {

// Serialize a F06 DocumentMetadata into the JSON shape the parents/children rows
// carry (mirrors sqlite_parent_chunk_store.cpp MetaToJson, so the per-parent /
// per-child metadata_json round-trips with the F06 SoT field names). F03/F08
// enrich this same blob per-parent (NER/Summary).
std::string MetaToJson(const cortrix::spc::DocumentMetadata& m) {
    nlohmann::json j;
    j["filename"] = m.filename;
    j["doc_title"] = m.doc_title;
    j["mime_type"] = m.mime_type;
    j["file_size_bytes"] = m.file_size_bytes;
    j["page_count"] = m.page_count;
    if (m.page_count_total >= 0) j["page_count_total"] = m.page_count_total;
    if (m.pages_truncated) j["pages_truncated"] = true;
    j["doc_language"] = m.doc_language;
    j["upload_timestamp"] = m.upload_timestamp;
    j["parse_time_ms"] = m.parse_time_ms;
    return j.dump();
}

std::string JsonToFtsText(const nlohmann::json& v) {
    if (v.is_null() || v.is_discarded()) return "";
    if (v.is_string()) return v.get<std::string>();
    if (v.is_array()) {
        std::string out;
        for (const auto& item : v) {
            if (!out.empty()) out += " ";
            out += item.is_string() ? item.get<std::string>() : item.dump();
        }
        return out;
    }
    return v.dump();
}

cortrix::doc_summary::DocFtsRow DocFtsRowFromDerivedColumns(const nlohmann::json& cols) {
    cortrix::doc_summary::DocFtsRow row;
    if (cols.contains("doc_id")) row.doc_id = JsonToFtsText(cols["doc_id"]);
    if (cols.contains("filename")) row.filename = JsonToFtsText(cols["filename"]);
    if (cols.contains("doc_title")) row.doc_title = JsonToFtsText(cols["doc_title"]);
    if (cols.contains("topics_rule_extracted")) {
        row.topics_rule_extracted = JsonToFtsText(cols["topics_rule_extracted"]);
    }
    if (cols.contains("authors")) row.authors = JsonToFtsText(cols["authors"]);
    return row;
}

// Convert a chunker ParentChunk → storage CortrixParent (its DocumentMetadata
// serialized into the opaque metadata_json; the non-persisted child_ids dropped),
// so the store interface stays free of chunker / parser / id-strong-type deps.
CortrixParent ToCortrixParent(const cortrix::chunker::ParentChunk& p) {
    CortrixParent out;
    out.parent_id = p.parent_id;
    out.doc_id = p.doc_id;
    out.namespace_id = p.namespace_id;
    out.parent_text = p.parent_text;
    out.token_count = static_cast<int64_t>(p.token_count);
    out.page_start = static_cast<int64_t>(p.page_start);
    out.page_end = static_cast<int64_t>(p.page_end);
    out.byte_offset_start = static_cast<int64_t>(p.byte_offset_start);
    out.byte_offset_end = static_cast<int64_t>(p.byte_offset_end);
    out.metadata_json = MetaToJson(p.metadata);
    out.created_at = p.created_at;
    return out;
}

// Map an ISpcEnricher::Name() / EnrichResult.enricher_name (e.g. "LlmEnricher") to
// F07 ScoreMap::EnricherLevel's short token ("llm"/"contextual"/"hype"). V1's only
// real SPC-chain enricher is LlmEnricher; Null/unknown → "" (enricher_level 0). F35
// (contextual) / F38 (hype) map here when they join the chain (D3.5+).
std::string F07EnricherToken(const std::string& enricher_name) {
    if (enricher_name == "LlmEnricher") return "llm";
    if (enricher_name == "ContextualRetrievalEnricher") return "contextual";
    if (enricher_name == "HyPEEnricher") return "hype";
    return "";
}

// The task failure a withdrawn version reports. The API has no withdrawn state: the
// version reads as deleted.
constexpr const char* kWithdrawnMessage =
    "could not mark this version ready, so it was deleted and the earlier version is "
    "unchanged; add the document again";

// The task failure a version reports when it could not be marked ready and was not
// withdrawn.
constexpr const char* kUnpublishedMessage =
    "could not mark this version ready; any earlier version stays in place, and the "
    "next upload of this file, or its next change or event, replaces it";

// A ready write that failed is tried again this many times, for a document whose task
// has no version to withdraw. Each try already waits the store's lock wait, so the
// pause between tries is short.
constexpr int kReadyWriteRetries = 3;
constexpr std::chrono::milliseconds kReadyWriteRetryPause{100};

}  // namespace

SPCPipeline::SPCPipeline(cortrix::spc::DocumentParserFactory& parser_factory,
                         cortrix::chunker::ParentChildChunker& chunker,
                         OnnxEmbedder& embedder,
                         BlockAssembler& assembler,
                         cortrix::spc::ISpcEnricher& enricher)
    : parser_factory_(parser_factory),
      chunker_(chunker),
      embedder_(embedder),
      assembler_(assembler),
      enricher_(enricher) {}

int SPCPipeline::MarkDocumentReady(SPCTask& task, resource::NamespaceFacade& facade) {
    CortrixStore& store = facade.store();
    // A version that reaches ready retires the older versions of its source, for the
    // two producers whose repeated source is a new version of the same document. The
    // store does both in one transaction, and reads the source from the row: while an
    // upload is processed, its task's source_path holds a temporary path.
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    int64_t retired = 0;
    // A caveat (task.ready_warning, e.g. pages past the page limit) is written with
    // the ready status in the same transaction as the version retirement.
    int rc = store.doc_publish_version(task.doc_id, now_ms, &retired, task.ready_warning);
    // A new version of an uploaded or watched file that cannot be marked ready is
    // withdrawn below. A task of any other type has no such step, so its write is
    // tried again first: the usual cause is a database another writer kept busy past
    // the store's lock wait, and that passes. On the SQLite store a failed write
    // applied nothing.
    const bool versioned =
        task.source_type == "http_upload" || task.source_type == "watch_dir";
    for (int retry = 0; rc == -1 && !versioned && retry < kReadyWriteRetries; ++retry) {
        std::this_thread::sleep_for(kReadyWriteRetryPause);
        rc = store.doc_publish_version(task.doc_id, now_ms, &retired, task.ready_warning);
    }
    if (rc == 0) return 0;
    if (rc == -2) {
        // The write refuses a deleted row. A row that is there and deleted was
        // deleted, or retired by a newer version, while this task ran. A row that is
        // gone, or live again after a restore, keeps the exit's usual outcome.
        CortrixDoc row;
        const int got = store.doc_get(task.doc_id, row);
        if (got == 0 && row.status == DocStatus::kDeleted) {
            task.stage = SPCStage::kError;
            task.error_message = "document deleted or superseded during processing";
            task.error_code = "CX_ERR_DOC_DELETED";
            return -1;
        }
        if (got == -1) {
            CORTRIX_LOG_WARN("spc", "ready write: cannot read doc_id={}", task.doc_id);
        }
        return 0;
    }
    // The version could not be marked ready. A new version of an uploaded or watched
    // file is then deleted while an earlier version of the file is live, so the two are
    // never served together. The task's type decides: a task of another type, such as
    // a batch task that reuses the id of an uploaded row, never deletes it. Once its
    // retries have failed too, it keeps today's outcome (logged, done, the row left
    // processing until restart recovery).
    if (versioned) {
        const int wrc = store.doc_withdraw_version(task.doc_id, now_ms, kWithdrawnMessage);
        if (wrc == 0) {
            CORTRIX_LOG_WARN("spc",
                             "ready write failed for doc_id={} ns={} rc={}: the version was "
                             "withdrawn",
                             task.doc_id, facade.namespace_id(), rc);
            task.stage = SPCStage::kError;
            task.error_message = kWithdrawnMessage;
            return -1;
        }
        CORTRIX_LOG_WARN("spc",
                         "ready write failed for doc_id={} ns={} rc={}; not withdrawn "
                         "(rc={})",
                         task.doc_id, facade.namespace_id(), rc, wrc);
        // Not withdrawn: there is no earlier version to protect, the withdraw failed
        // too, or the row changed meanwhile. Read it again to tell which.
        CortrixDoc row;
        const int got = store.doc_get(task.doc_id, row);
        if (got == 0 && row.status == DocStatus::kDeleted) {
            task.stage = SPCStage::kError;
            task.error_message = "document deleted or superseded during processing";
            task.error_code = "CX_ERR_DOC_DELETED";
            return -1;
        }
        // On the SQLite store a failed publication applied nothing, so a ready row was
        // published by another task.
        if (got == 0 && row.status == DocStatus::kReady) return 0;
        // Otherwise the version reports the failure, so nothing reads it as done. It
        // stays unpublished; while another version of the file should answer queries
        // it is hidden from retrieval, and the next upload of the file, or its next
        // change or event, replaces it. A read that fails also lands here: doc_get
        // answers a failed read as not found.
        task.stage = SPCStage::kError;
        task.error_message = kUnpublishedMessage;
        return -1;
    }
    CORTRIX_LOG_WARN("spc", "ready write failed for doc_id={} ns={} rc={} after {} tries",
                     task.doc_id, facade.namespace_id(), rc, kReadyWriteRetries + 1);
    return 0;
}

int SPCPipeline::Process(SPCTask& task, resource::NamespaceFacade& facade) {
    // Stage 1: Route
    CortrixBlockType block_type = static_cast<CortrixBlockType>(
        SPCRouter::InferBlockType(task.mime_type));
    bool is_memory = (task.source_type == "memory_session");

    // Determine processing level from task (D3: L0 skip, L1 metadata only,
    // L2 chunked, L3 full vector).
    uint8_t level = task.processing_level;

    // L0: Skip entirely — no processing.
    if (level == 0) {
        task.stage = SPCStage::kDone;
        if (MarkDocumentReady(task, facade) != 0) return -1;
        return 0;
    }

    // --- Memory-session fast path (Inc 4-3 item 6) ---
    // MemoryWriter puts Q+A text in content_hash and metadata in metadata_json.
    // BYPASS parse + chunker: assemble ONE flat block via the assembler's flat
    // Assemble() (memory has no parent), embed it, write via the unified F25 flow.
    if (is_memory) {
        if (task.cancelled.load()) {
            task.stage = SPCStage::kCancelled;
            return -1;
        }
        const std::string& text = task.content_hash;  // Q+A: "query\n---\nresponse"
        if (text.empty()) {
            if (MarkDocumentReady(task, facade) != 0) return -1;
            task.stage = SPCStage::kDone;
            return 0;
        }

        task.stage = SPCStage::kEmbedding;
        EmbeddingResult emb;
        std::vector<EmbeddingResult> embeddings;
        Status es = embedder_.EmbedBatch({text}, &embeddings);
        if (!es.ok()) {
            task.stage = SPCStage::kError;
            task.error_message = "embedding failed: " + es.message();
            return -1;
        }
        if (!embeddings.empty()) emb = embeddings[0];

        task.stage = SPCStage::kAssembling;
        ChunkResult chunk;
        chunk.text = text;
        chunk.chunk_index = 0;
        CortrixBlock block = assembler_.Assemble(
            task.doc_id, chunk, emb, kBlockMemory, /*processing_level=*/3,
            task.metadata_json);
        // The flat Assemble() writes metadata only into the BLOB payload. Retrieval's
        // PostFilter reads the blocks row's metadata_json, and the memory searcher's
        // scope filter drops a row without user_id, so carry it on the row too.
        block.metadata_json = task.metadata_json;
        if (memory_block_write_hook_) memory_block_write_hook_(task);

        std::vector<std::pair<const float*, uint64_t>> vec_points;
        if (!emb.vector.empty()) {
            vec_points.push_back({emb.vector.data(), block.block_id});
        }

        store::TxnHandle txn;
        Status bw = facade.write_coordinator().BeginWrite(
            task.doc_id, {block.block_id}, /*writes_blob=*/false, &txn);
        if (!bw.ok()) {
            task.stage = SPCStage::kError;
            task.error_message = "BeginWrite (memory): " + bw.message();
            return -1;
        }
        if (!vec_points.empty()) {
            Status av = facade.vec_index().AddPoints(vec_points);
            if (!av.ok()) {
                facade.write_coordinator().Rollback(txn);
                task.stage = SPCStage::kError;
                task.error_message = "AddPoints: " + av.message();
                return -1;
            }
        }
        if (facade.store().block_insert(block) != 0) {
            facade.write_coordinator().Rollback(txn);
            task.stage = SPCStage::kError;
            task.error_message = "block_insert failed for memory block";
            return -1;
        }
        Status cm = facade.write_coordinator().Commit(txn);
        if (!cm.ok()) {
            task.stage = SPCStage::kError;
            task.error_message = "Commit (memory): " + cm.message();
            return -1;
        }
        if (MarkDocumentReady(task, facade) != 0) return -1;
        task.stage = SPCStage::kDone;
        return 0;
    }

    // L1: Metadata only — produce 1 block with metadata, no parse/chunk/embed.
    // Wrapped in a WriteCoordinator txn (C2) for crash consistency; no vector and
    // no blob → writes_blob=false. (Inc 4-3 item 7: L1 unchanged.)
    if (level == 1) {
        if (task.cancelled.load()) {
            task.stage = SPCStage::kCancelled;
            return -1;
        }
        task.stage = SPCStage::kAssembling;

        // Create a single metadata-only block (no text, no vector).
        CortrixBlock block;
        block.doc_id = task.doc_id;
        block.chunk_index = 0;
        block.block_type = static_cast<int>(block_type);
        block.processing_level = 1;
        block.block_id = id::HashChildIdToBlockId(id::GenerateUlid());  // real id (wire⑤)
        block.data = BlockBuild(
            block_type, kLevelL1, "", task.metadata_json, "", 0, 0);

        store::TxnHandle txn;
        Status bw = facade.write_coordinator().BeginWrite(
            task.doc_id, {block.block_id}, /*writes_blob=*/false, &txn);
        if (!bw.ok()) {
            task.stage = SPCStage::kError;
            task.error_message = "BeginWrite (L1): " + bw.message();
            return -1;
        }
        int rc = facade.store().block_insert(block);
        if (rc != 0) {
            facade.write_coordinator().Rollback(txn);
            task.stage = SPCStage::kError;
            task.error_message = "block_insert failed for L1 metadata block";
            return -1;
        }
        Status cm = facade.write_coordinator().Commit(txn);
        if (!cm.ok()) {
            task.stage = SPCStage::kError;
            task.error_message = "Commit (L1): " + cm.message();
            return -1;
        }

        if (MarkDocumentReady(task, facade) != 0) return -1;
        task.stage = SPCStage::kDone;
        return 0;
    }

    // Stage 2: Parse (F06 structured parser — owns scan detection / OCR / fallback
    // internally; DECISION X). (Inc 4-3 item 2.)
    if (task.cancelled.load()) {
        task.stage = SPCStage::kCancelled;
        return -1;
    }
    task.stage = SPCStage::kParsing;

    // ParserOptions defaults (file-size limits / OCR fallback on); the page limit is
    // spc.max_pages, the same one the async upload path applies. A per-task / NS
    // override merge is a separate D3.5 item.
    cortrix::spc::ParserOptions opts;
    opts.max_pages = max_pages_;
    cortrix::spc::ParsedDoc d = parser_factory_.ParseDocument(task.source_path, opts);
    if (!d.ok()) {
        task.stage = SPCStage::kError;
        task.error_message = "parse failed: " + d.error_msg;
        return -1;
    }

    // [Plan B · F42 §4.1.2] Hand the parsed doc to the post-parse stages. The F42 async
    // path reaches the same stages via ProcessParsed() directly (parse done by F06).
    return ProcessParsed(d, task, facade);
}

int SPCPipeline::ProcessParsed(cortrix::spc::ParsedDoc& d, SPCTask& task,
                               resource::NamespaceFacade& facade) {
    // Re-derive the Stage-1 routing locals the post-parse stages read (Process computed
    // these before Stage 2; ProcessParsed is also reached directly from the F42 async path).
    uint8_t level = task.processing_level;
    CortrixBlockType block_type = static_cast<CortrixBlockType>(
        SPCRouter::InferBlockType(task.mime_type));

    // Stage 3: Chunk (F34 parent-child). (Inc 4-3 item 3.)
    if (task.cancelled.load()) {
        task.stage = SPCStage::kCancelled;
        return -1;
    }
    task.stage = SPCStage::kChunking;

    // Index the caller's file name, not the temporary copy the parser read (both
    // upload paths parse a server-side file with a minted name). The title follows
    // when the parser only derived it from that copy's name.
    if (!task.original_filename.empty()) {
        const std::string original =
            std::filesystem::path(task.original_filename).filename().string();
        const std::string parsed_stem = std::filesystem::path(d.metadata.filename).stem().string();
        if (!d.metadata.doc_title.empty() && d.metadata.doc_title == parsed_stem) {
            d.metadata.doc_title = std::filesystem::path(original).stem().string();
        }
        if (!original.empty()) d.metadata.filename = original;
    }

    // The document's real title: the caller's, else the one the parser found in the
    // content, stored now (before chunking, so an empty document gets it too) and never
    // over a title the caller gave. A failed read or write only costs the title.
    std::string real_title;
    {
        CortrixDoc row;
        if (facade.store().doc_get(task.doc_id, row) == 0) {
            real_title = RealDocTitle(row.title, row.source_path);
            const std::string content_title = RealDocTitle(d.metadata.content_title, "");
            if (real_title.empty() && !content_title.empty()) {
                const int trc = facade.store().doc_set_title_if_unset(task.doc_id, content_title);
                if (trc == 0) {
                    real_title = content_title;
                } else if (trc == -2) {
                    CortrixDoc again;
                    if (facade.store().doc_get(task.doc_id, again) == 0) {
                        real_title = RealDocTitle(again.title, again.source_path);
                    }
                } else {
                    CORTRIX_LOG_WARN("spc", "document title not stored for doc_id={}: rc={}",
                                     task.doc_id, trc);
                }
            }
        } else {
            CORTRIX_LOG_WARN("spc", "document row unreadable, title skipped: doc_id={}",
                             task.doc_id);
        }
    }

    // Pages past the page limit were dropped by the parser: index what was kept and
    // publish the document ready with a warning that says so. A paragraph that runs
    // past the limit without usable per-page spans was kept whole, so the warning
    // names that exception rather than claim every later page is gone.
    if (d.metadata.pages_truncated) {
        const int limit = d.metadata.max_pages_applied;
        task.ready_warning =
            "CX_WARN_PAGES_TRUNCATED: indexed the first " + std::to_string(limit) + " of " +
            (d.metadata.page_count_total >= 0 ? std::to_string(d.metadata.page_count_total)
                                              : std::string("more")) +
            " pages; pages past the page limit (spc.max_pages = " + std::to_string(limit) +
            ") were not indexed";
        const int whole = d.metadata.paragraphs_kept_whole_past_limit;
        if (whole > 0) {
            const bool one = whole == 1;
            task.ready_warning += ", except part of " + std::to_string(whole) +
                                  (one ? " paragraph that continues" : " paragraphs that continue") +
                                  " past page " + std::to_string(limit) +
                                  ": the parser gave no usable per-page spans to cut " +
                                  (one ? "it" : "them") + " at the page break, so " +
                                  (one ? "it was" : "they were") + " kept whole";
        }
    }

    cortrix::chunker::ChunkerInput in;
    in.doc_id = task.doc_id;
    in.namespace_id = facade.namespace_id();
    in.pages = std::move(d.pages);
    in.metadata = d.metadata;

    auto chunked = chunker_.Chunk(in);
    if (!chunked.ok()) {
        // Empty document is not a hard failure for the pipeline: mark ready with 0
        // blocks (mirror the MVP empty-text handling). Other chunk errors → error.
        const std::string& msg = chunked.status().message();
        if (msg.find("EMPTY_DOCUMENT") != std::string::npos ||
            msg.find("empty") != std::string::npos) {
            if (MarkDocumentReady(task, facade) != 0) return -1;
            task.stage = SPCStage::kDone;
            OnDocumentWritten(task.doc_id, facade.namespace_id());
            return 0;
        }
        task.stage = SPCStage::kError;
        task.error_message = "chunk failed: " + msg;
        return -1;
    }
    cortrix::chunker::ChunkerOutput& out = chunked.value();

    // Both empty → ready with 0 blocks (mirror existing empty-text handling).
    if (out.parents.empty() && out.children.empty()) {
        if (MarkDocumentReady(task, facade) != 0) return -1;
        task.stage = SPCStage::kDone;
        OnDocumentWritten(task.doc_id, facade.namespace_id());
        return 0;
    }

    // Stage 3.5: F08 document-level Metadata Block GENERATION (D6 lock F06→F34→F08;
    // ARCH §2.3 SoT — F08 runs after chunk, before enrich/embed). Generate ONLY here;
    // the META block is embedded in Stage 4 and assembled into the write set after the
    // child loop. In the same successful F08 branch, derive the F41 doc-level FTS5
    // row from the exact F08 fields so benchmark/query doc fallback observes the
    // same document identity. META gen is non-fatal (a truly empty doc logs + skips;
    // parents/children stay valid). One META per doc is enforced by idx_blocks_meta_doc
    // (F34SchemaProvider).
    std::optional<cortrix::metadata::MetadataBlock> meta_mb;
    std::optional<cortrix::doc_summary::DocFtsRow> doc_fts5_row;
    {
        cortrix::metadata::GeneratorInput gin;
        gin.doc_id = task.doc_id;
        gin.namespace_id = facade.namespace_id();
        gin.doc_metadata = in.metadata;
        gin.document_title = real_title;
        gin.file_info.source_uri = task.source_path;
        gin.file_info.upload_time_ms = in.metadata.upload_timestamp;
        gin.stats.page_count = in.metadata.page_count;
        gin.stats.chunk_count = static_cast<int>(out.children.size());
        gin.stats.parent_count = static_cast<int>(out.parents.size());
        gin.stats.child_count = static_cast<int>(out.children.size());
        gin.stats.processing_time_ms = in.metadata.parse_time_ms;
        gin.stats.parser_name = d.parser_name;
        gin.stats.chunker_name = "parent-child";
        gin.stats.parse_status = d.failed_pages.empty() ? "ok" : "partial";
        if (!task.metadata_json.empty()) {
            nlohmann::json cm =
                nlohmann::json::parse(task.metadata_json, nullptr, /*allow_exceptions=*/false);
            if (!cm.is_discarded() && cm.is_object()) gin.custom_metadata = std::move(cm);
        }
        auto gres = meta_generator_.Generate(gin);
        if (!gres.ok()) {
            CORTRIX_LOG_WARN("spc", "F08 metadata gen skipped for doc_id={}: {}",
                             task.doc_id, gres.status().message());
        } else {
            meta_mb = std::move(gres.value().block);
            doc_fts5_row = DocFtsRowFromDerivedColumns(
                cortrix::metadata::RuleBasedMetadataGenerator::DeriveDocFts5Columns(gin));
        }
    }

    // Stage 3.6: enrich (ISpcEnricher chain; ARCH §2.3 SoT — after F08, before embed,
    // so F35 contextual-retrieval can re-embed enriched text). Build a ChunkContext per
    // child (text + F06 doc_meta + prev/next neighbors), enrich, and stash each result by
    // child_id. F03 summary → child metadata_json at assembly; enriched_score + entities +
    // F35 contextualized_* persist in the write phase. Enrich needs no embedding, so it
    // precedes Stage 4. Runs for L2/L3 alike (both produce children).
    //
    // [I1 · GS-2] When the enricher chain is installed (bootstrap, F03→F35→F38 fail-soft
    // serial) it supersedes the single ctor enricher_: EnrichChunks() returns one merged
    // EnrichResult per child (F03 entities/summary + F35 contextualized_*) PLUS the F38
    // hype_question side channel. Unset / no chain member available → the single-enricher
    // path (backward compatible). NullEnricher short-circuits → the maps stay empty.
    std::unordered_map<std::string, cortrix::spc::EnrichResult> enrich_by_child;
    // [I3] F38 hype questions per source child (the write phase builds block_type=16 Blocks).
    std::unordered_map<std::string, std::vector<cortrix::spc::HypeQuestion>> hype_by_child;
    // [addendum §3.7] Per-child enrichment debt for the enrich_state coverage SoT:
    // csv of owed-but-missing chain tokens (canonical f03,f35,f38 order) + the first
    // error detail. Filled by the enrich branches below (and the hype-embed drop
    // path); the write phase persists one enrich_state row per enriched-eligible
    // child so a fail-soft skip can never again be silent.
    std::unordered_map<std::string, std::string> enrich_failed_by_child;
    std::unordered_map<std::string, std::string> enrich_error_by_child;
    bool enrich_stage_ran = false;
    const bool use_chain = enricher_chain_ && enricher_chain_->AnyAvailable();
    if ((use_chain || enricher_.IsAvailable()) && !out.children.empty()) {
        if (task.cancelled.load()) {
            task.stage = SPCStage::kCancelled;
            return -1;
        }
        std::vector<cortrix::spc::ChunkContext> ctxs;
        ctxs.reserve(out.children.size());
        for (size_t i = 0; i < out.children.size(); ++i) {
            cortrix::spc::ChunkContext c;
            c.chunk_text = out.children[i].child_text;
            c.chunk_index = static_cast<int>(out.children[i].chunk_index);
            c.doc_metadata = &in.metadata;  // F06 SoT; `in` is function-scope → outlives this call
            c.prev_chunk_text = (i == 0) ? "" : out.children[i - 1].child_text;
            c.next_chunk_text =
                (i + 1 == out.children.size()) ? "" : out.children[i + 1].child_text;
            ctxs.push_back(std::move(c));
        }

        if (use_chain) {
            // [I3] Real chunk→parent binding: resolve each child's parent_text from the
            // in-memory parents (F38 reconcile 2 — parent_text is optional context). The
            // source_child_id / source_parent_id provenance is stamped on each generated
            // hype question (F38-4).
            std::unordered_map<std::string, const std::string*> parent_text_by_id;
            for (const auto& p : out.parents) parent_text_by_id[p.parent_id] = &p.parent_text;
            std::vector<std::string> parent_texts(out.children.size());
            std::vector<std::string> src_child_ids(out.children.size());
            std::vector<std::string> src_parent_ids(out.children.size());
            for (size_t i = 0; i < out.children.size(); ++i) {
                const auto& ch = out.children[i];
                src_child_ids[i] = ch.child_id;
                src_parent_ids[i] = ch.parent_id;
                auto pit = parent_text_by_id.find(ch.parent_id);
                if (pit != parent_text_by_id.end() && pit->second) parent_texts[i] = *pit->second;
            }
            std::vector<cortrix::spc::ChunkChainResult> chain_res =
                enricher_chain_->EnrichChunks(ctxs, parent_texts, src_child_ids, src_parent_ids);
            enrich_stage_ran = true;
            for (size_t i = 0; i < chain_res.size() && i < out.children.size(); ++i) {
                const std::string& cid = out.children[i].child_id;
                // Member-aware debt detection. F38/F03 report failure through the
                // step status; F35 fail-softs with status==0 and records its outcome
                // in contextualized_status (2 == failed), so the step status alone
                // would miss it.
                bool f03_failed = false, f35_failed = false, f38_failed = false;
                std::string first_err;
                for (const auto& st : chain_res[i].steps) {
                    if (st.skipped) continue;
                    if (st.status == 0) {
                        // F35 fail-soft carries its cause in error_code with
                        // status==0 (see enricher_chain); harvest it so the debt
                        // row records why instead of a blank last_error (D12).
                        if (first_err.empty() && !st.error_code.empty()) first_err = st.error_code;
                        continue;
                    }
                    if (st.name == "hype") f38_failed = true;
                    else if (st.name == "f35_contextual_retrieval") f35_failed = true;
                    else f03_failed = true;  // the F03 head slot (LlmEnricher / …)
                    if (first_err.empty() && !st.error_code.empty()) first_err = st.error_code;
                }
                if (chain_res[i].merged.contextualized_status == 2) f35_failed = true;
                std::string owed;
                auto owe = [&owed](const char* tok) {
                    if (!owed.empty()) owed += ",";
                    owed += tok;
                };
                if (f03_failed) owe("f03");
                if (f35_failed) owe("f35");
                if (f38_failed) owe("f38");
                if (!owed.empty()) {
                    if (first_err.empty()) first_err = "enrichment degraded (fail-soft)";
                    enrich_failed_by_child[cid] = std::move(owed);
                    enrich_error_by_child[cid] = std::move(first_err);
                }
                enrich_by_child.emplace(cid, std::move(chain_res[i].merged));
                if (!chain_res[i].hype_questions.empty()) {
                    hype_by_child.emplace(cid, std::move(chain_res[i].hype_questions));
                }
            }
        } else {
            // Single-enricher path (backward compatible). EnrichBatch returns one result per
            // context, aligned by index; re-key by child_id so the write phase attaches each
            // result to its block regardless of F10 dedup reordering.
            std::vector<cortrix::spc::EnrichResult> eres = enricher_.EnrichBatch(ctxs);
            enrich_stage_ran = true;
            for (size_t i = 0; i < eres.size() && i < out.children.size(); ++i) {
                if (eres[i].status != 0) {
                    // Single-enricher path owes exactly the f03 slot on failure.
                    enrich_failed_by_child[out.children[i].child_id] = "f03";
                    enrich_error_by_child[out.children[i].child_id] = eres[i].error_msg;
                }
                enrich_by_child.emplace(out.children[i].child_id, std::move(eres[i]));
            }
        }
    }

    // Stage 4: Embed children (L3 only; L2 skips embedding). (Inc 4-3 item 4.)
    // [Q4 · F40] When the sparse registry is wired, use EmbedBatchWithSparse so the
    // single BGE-M3 pass yields BOTH the dense embedding (unchanged downstream) AND
    // the SPLADE sparse vector per child (persisted + indexed in the write phase).
    // sparse_by_child holds the per-child SparseVector, keyed by child_id.
    std::vector<EmbeddingResult> embeddings;
    std::unordered_map<std::string, cortrix::retrieval::SparseVector> sparse_by_child;
    if (level >= 3 && !out.children.empty()) {
        if (task.cancelled.load()) {
            task.stage = SPCStage::kCancelled;
            return -1;
        }
        task.stage = SPCStage::kEmbedding;

        std::vector<std::string> child_texts;
        child_texts.reserve(out.children.size());
        for (const auto& c : out.children) child_texts.push_back(c.child_text);

        if (sparse_registry_ != nullptr) {
            std::vector<EmbedWithSparseResult> sp_results;
            Status embed_status =
                embedder_.EmbedBatchWithSparse(child_texts, &sp_results);
            if (!embed_status.ok()) {
                task.stage = SPCStage::kError;
                task.error_message = "embedding failed: " + embed_status.message();
                return -1;
            }
            embeddings.reserve(sp_results.size());
            for (std::size_t i = 0; i < sp_results.size(); ++i) {
                EmbeddingResult er;
                er.vector = std::move(sp_results[i].dense);
                er.dim = static_cast<int>(er.vector.size());
                embeddings.push_back(std::move(er));
                if (i < out.children.size() && !sp_results[i].sparse.empty()) {
                    cortrix::retrieval::SparseVector sv;
                    sv.terms = std::move(sp_results[i].sparse);
                    sparse_by_child[out.children[i].child_id] = std::move(sv);
                }
            }
        } else {
            Status embed_status = embedder_.EmbedBatch(child_texts, &embeddings);
            if (!embed_status.ok()) {
                task.stage = SPCStage::kError;
                task.error_message = "embedding failed: " + embed_status.message();
                return -1;
            }
        }
    }

    // Stage 4 (cont.): embed the F08 META block_text (doc-level; its own embedding).
    // Declared at function scope so it outlives the vec_points pointer into it.
    EmbeddingResult meta_embedding;
    if (meta_mb && level >= 3) {
        std::vector<EmbeddingResult> tmp;
        Status es = embedder_.EmbedBatch({meta_mb->block_text}, &tmp);
        if (es.ok() && !tmp.empty()) meta_embedding = std::move(tmp[0]);
        // embed failure for META → non-fatal: write the block without a vector.
    }

    // Stage 5: Assemble + Store, transactionally (C2 / design §10.2). (Inc 4-3 item 5.)
    if (task.cancelled.load()) {
        task.stage = SPCStage::kCancelled;
        return -1;
    }
    task.stage = SPCStage::kAssembling;

    // modality = the document's source block type (candidate B: child-ness is
    // carried by child_id, not a kBlockChild enum).
    const CortrixBlockType modality = block_type;

    // Phase 1 — F10 data cleaning + assembly. Build a lightweight Block view of the
    // children (id + text + the upstream embedding + inherited metadata), run F10
    // dedup (exact SHA-256 + semantic cosine over the embeddings) and anomaly
    // detection, then assemble the survivors. Dedup runs AFTER embed because the
    // semantic pass needs the embeddings (F10 D3); deduped children are dropped from
    // the write (the `parents` table stores no child_ids, so no parent dangles);
    // anomalous children are still written (with "cleaning.*" in metadata_json) but
    // skipped from P-HNSW (ShouldSkipIndex, F10 D5).
    std::vector<CortrixBlock> child_blocks;
    std::vector<std::pair<const float*, uint64_t>> vec_points;
    // ④ F07: block_id → write-time semantic_score, drained in the write phase (WriteScore).
    std::unordered_map<uint64_t, float> score_by_block;
    // [addendum §3.8 W2 · F35-9 B] contextual dual-vector label rows: one per child
    // whose contextualized embedding enters P-HNSW as its own point. Written to
    // contextual_vec_labels in the write phase (same PWL lifecycle as the blocks).
    std::vector<cortrix::spc::ContextualVecLabelRow> ctx_label_rows;
    child_blocks.reserve(out.children.size());

    // [F10 §3.2 PARSE_FAILED · M2] F06 reports failed pages doc-level (d.failed_pages,
    // page numbers). MetaToJson only carries the 8 DocumentMetadata fields, so the
    // F10 DetectAnomaly parse_status signals (meta.parse_status / meta.parse_failed_page,
    // the F08 SoT key format — rule_based_metadata_generator.cpp) never reached the
    // child Blocks → PARSE_FAILED was dead. Stamp them per child here. Per-chunk
    // semantics (metadata_types.h: "the page in failed_pages this chunk sits on"):
    // a child sits on its parent's [page_start, page_end] span (parent page_num from
    // the F34 chunker, same 1-based numbering as failed_pages), so only children whose
    // span intersects a failed page are flagged — NOT every child of a partly-failed
    // doc. parse_status = "ok" when the doc fully parsed, else "partial".
    const bool doc_parse_partial = !d.failed_pages.empty();
    std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> parent_page_span;
    if (doc_parse_partial) {
        for (const auto& p : out.parents) {
            parent_page_span[p.parent_id] = {p.page_start, p.page_end};
        }
    }
    // The specific failed page a child's parent span covers, or -1 if none.
    auto failed_page_for_parent = [&](const std::string& parent_id) -> int {
        auto it = parent_page_span.find(parent_id);
        if (it == parent_page_span.end()) return -1;
        const uint32_t lo = it->second.first, hi = it->second.second;
        for (int fp : d.failed_pages) {
            if (fp >= 0 && static_cast<uint32_t>(fp) >= lo &&
                static_cast<uint32_t>(fp) <= hi) {
                return fp;
            }
        }
        return -1;
    };

    std::vector<cortrix::spc::Block> clean_blocks;
    std::unordered_map<std::string, size_t> child_idx_by_id;
    clean_blocks.reserve(out.children.size());
    for (size_t i = 0; i < out.children.size(); ++i) {
        const auto& child = out.children[i];
        cortrix::spc::Block cb;
        cb.id = child.child_id;
        cb.chunk_text = child.child_text;
        if (level >= 3 && i < embeddings.size()) cb.embedding = embeddings[i].vector;
        cb.metadata_json = nlohmann::json::parse(
            MetaToJson(child.metadata), nullptr, /*allow_exceptions=*/false);
        if (cb.metadata_json.is_discarded()) cb.metadata_json = nlohmann::json::object();
        // [M2] parse_status passthrough (F08 SoT key format): "ok" unless the doc
        // had failed pages; meta.parse_failed_page set only when THIS child's parent
        // span covers a failed page (→ DetectAnomaly marks PARSE_FAILED for it).
        if (doc_parse_partial) {
            const int fp = failed_page_for_parent(child.parent_id);
            cb.metadata_json["meta.parse_status"] = "partial";
            if (fp >= 0) cb.metadata_json["meta.parse_failed_page"] = fp;
        } else {
            cb.metadata_json["meta.parse_status"] = "ok";
        }
        clean_blocks.push_back(std::move(cb));
        child_idx_by_id[child.child_id] = i;
    }
    // [F10 §3.4 · D3.5] Apply the per-NS effective CleaningConfig (global ← NS
    // cleaning_config) before cleaning. The seam resolves from the catalog (which
    // the façade does not expose); unset → data_cleaner_ keeps the config last
    // applied to it (its default when no resolver has ever run).
    if (cleaning_config_resolver_) {
        data_cleaner_.SetConfig(cleaning_config_resolver_(facade.namespace_id()));
    }
    // [F10 §5.2] Capture the dedup + anomaly results (not just their in-place side
    // effects) to build the A-class cleaning summary the doc-processing response
    // surfaces (chunks_input / chunks_indexed / chunks_skipped_dedup /
    // chunks_marked_anomalous). chunks_input = the child count fed into cleaning.
    const int cleaning_input_count = static_cast<int>(clean_blocks.size());
    const cortrix::spc::DedupResult dedup_result =
        data_cleaner_.Dedup(clean_blocks);          // drops exact + semantic duplicates
    const cortrix::spc::AnomalyResult anomaly_result =
        data_cleaner_.DetectAnomaly(clean_blocks);  // marks skip-index (kept, not indexed)
    task.cleaning_summary = cortrix::spc::DataCleaner::Summarize(
        cleaning_input_count, dedup_result, anomaly_result);

    // The chain ran before cleaning, over every chunk. A chunk the cleaner dropped
    // as a duplicate has no stored block for a hype question to point back to, so
    // it gets no hype blocks and no hype debt: keep only the survivors' questions.
    // (A surviving duplicate had its own chain run, so nothing is lost.)
    if (!hype_by_child.empty()) {
        std::unordered_set<std::string> surviving;
        surviving.reserve(clean_blocks.size());
        for (const auto& b : clean_blocks) surviving.insert(b.id);
        for (auto it = hype_by_child.begin(); it != hype_by_child.end();) {
            if (surviving.count(it->first) == 0) {
                it = hype_by_child.erase(it);
            } else {
                ++it;
            }
        }
    }

    for (auto& b : clean_blocks) {
        const cortrix::chunker::ChildChunk& child = out.children[child_idx_by_id[b.id]];
        EmbeddingResult emb;
        emb.vector = b.embedding;
        emb.dim = static_cast<int>(b.embedding.size());
        // F03 §3.1: summary → Block.payload.metadata JSONB. Fold the enriched summary
        // (when produced) into this child's metadata before assembly so it travels in the
        // block payload; enriched_score + entities persist separately in the write phase.
        {
            auto eit = enrich_by_child.find(b.id);
            if (eit != enrich_by_child.end() && eit->second.ok() &&
                !eit->second.summary.empty()) {
                b.metadata_json["summary"] = eit->second.summary;
            }
        }
        // ④ F07 SemanticScorer (ARCH §2.3 step-7, D7 — clean→score→assemble): compute the
        // Matrix processing_level (parser/enricher/anomaly) + write-time semantic_score via
        // the frozen AssignInitialScore. A throwaway header captures the level byte (the scorer
        // only writes processing_level, reads no header field); the level is then baked into
        // BOTH the block header byte AND blocks.processing_level (option A — F07 is the sole
        // owner of block-level processing_level; ingest depth L0-L3 lives at the doc level).
        // The score travels to the write phase (WriteScore), keyed by block_id.
        std::string enr_token;
        {
            auto eit = enrich_by_child.find(b.id);
            if (eit != enrich_by_child.end() && eit->second.ok())
                enr_token = F07EnricherToken(eit->second.enricher_name);
        }
        cortrix_block_header_t f07_hdr{};
        float semantic_score = 0.0f;
        cortrix::scoring::ScoringInput sin;
        sin.parser_name = d.parser_name;
        sin.enricher_name = enr_token;
        // The cleaner's mark, and the index gate it feeds (index_gates.h): the gate
        // is shared with the enrichment audit and the backfill worker, so what is
        // not indexed here is never reported as missing or added later.
        const bool skip_index = cortrix::spc::ShouldSkipIndex(b);
        const bool index_points = cortrix::spc::IndexPointsExpected(level, skip_index);
        sin.is_anomalous = skip_index;
        sin.block_type = static_cast<uint16_t>(modality);
        scorer_.AssignInitialScore(f07_hdr, semantic_score, sin);
        // flags_ext bit2 (is_anomalous) records the cleaner's mark, taken from
        // skip_index so the stored bit equals the index gate's input; the stored
        // metadata key is the cleaner's own write. Blocks written by any other
        // version have bit2 clear and nothing back-fills it, so readers keep reading
        // the key (index_gates.h).
        // [I2 · F35 §4.1] flags_ext bit3 (has_contextualized_embedding): set when F35
        // produced a contextualized embedding for this child (double-vector coexistence).
        uint8_t child_flags_ext = 0;
        if (skip_index) child_flags_ext |= kFlagExtIsAnomalous;
        {
            auto eit = enrich_by_child.find(b.id);
            if (eit != enrich_by_child.end() &&
                eit->second.contextualized_embedding.has_value() &&
                !eit->second.contextualized_embedding->empty()) {
                child_flags_ext |= kFlagExtHasContextualized;
            }
        }
        child_blocks.push_back(assembler_.AssembleChild(
            child, emb, modality, f07_hdr.processing_level, b.metadata_json.dump(),
            child_flags_ext));
        score_by_block[child_blocks.back().block_id] = semantic_score;
        if (index_points && !b.embedding.empty()) {
            // vec_points borrows the embedding storage inside clean_blocks (stable
            // through the write below).
            vec_points.push_back({b.embedding.data(), child_blocks.back().block_id});
        }
        // [addendum §3.8 W2 · F35-9 B] Dual-vector coexistence: the contextualized
        // embedding becomes its OWN P-HNSW point under the deterministic derived
        // label; the mapping row resolves ANN hits back to this child at query
        // time. The embedding storage lives in enrich_by_child (function scope,
        // stable node addresses) so the borrowed pointer survives the write.
        // Anomalous (skip-index) chunks skip their contextual point too — the same
        // gate as the primary point; its label row is written only alongside it.
        if (index_points && (child_flags_ext & kFlagExtHasContextualized)) {
            auto ctx_it = enrich_by_child.find(b.id);
            if (ctx_it != enrich_by_child.end()) {
                cortrix::spc::ContextualVecLabelRow lr;
                lr.label = cortrix::spc::DeriveContextualVecLabel(b.id);
                lr.block_id = child_blocks.back().block_id;
                lr.child_id = b.id;
                vec_points.push_back(
                    {ctx_it->second.contextualized_embedding->data(), lr.label});
                ctx_label_rows.push_back(std::move(lr));
            }
        }
    }

    // [I3 · F38 §5.2/§9.1] Assemble hype_question Blocks (block_type=16) from the chain's
    // F38 side channel and append them to the SAME write set so the same BeginWrite /
    // block_insert loop persists them in ONE F25 PWL transaction with the chunk + META
    // Blocks (F25 §5.2 atomic write). Each question's embedding is the BGE-M3 vector of
    // the question text (the §9.1 `hype_q.embedding = OnnxEmbedder.Embed(question_text)`
    // step); block_id = HashChildIdToBlockId(a fresh ULID per question). The questions are
    // keyed by source child_id (provenance in metadata_json.source_child_id) so recall can
    // expand a hype hit back to its child (F38-4). L3 only (hype Blocks index into P-HNSW);
    // for L2 the questions carry no vector and are skipped (no enrich-only doc has them).
    if (cortrix::spc::HypeBlocksExpected(level) && !hype_by_child.empty()) {
        // Flatten the question texts to embed in one batch (cheap when the chain ran).
        std::vector<cortrix::spc::HypeQuestion*> all_questions;
        std::vector<std::string> q_texts;
        for (auto& kv : hype_by_child) {
            for (auto& q : kv.second) {
                all_questions.push_back(&q);
                q_texts.push_back(q.question_text);
            }
        }
        std::vector<EmbeddingResult> q_embs;
        if (!q_texts.empty()) {
            Status qes = embedder_.EmbedBatch(q_texts, &q_embs);
            if (!qes.ok()) {
                // Non-fatal (F38-8 transparent degrade): the chunk Blocks are the primary
                // deliverable; a hype embed failure drops the hype Blocks, not the doc.
                CORTRIX_LOG_WARN("spc",
                    "F38 hype embedding failed for doc_id={}, dropping hype blocks: {}",
                    task.doc_id, qes.message());
                q_embs.clear();
                // [addendum §3.7] The dropped hype blocks are silent coverage debt:
                // mark f38 owed for every child that had questions so the backfill
                // regenerates them.
                for (const auto& kv : hype_by_child) {
                    std::string& owed = enrich_failed_by_child[kv.first];
                    if (owed.find("f38") == std::string::npos) {
                        owed += owed.empty() ? "f38" : ",f38";
                    }
                    std::string& err = enrich_error_by_child[kv.first];
                    if (err.empty()) err = "F38 hype embedding failed: " + qes.message();
                }
            }
        }
        for (size_t i = 0; i < all_questions.size() && i < q_embs.size(); ++i) {
            cortrix::spc::HypeQuestion& q = *all_questions[i];
            q.embedding = q_embs[i].vector;
            const std::string hype_ulid = id::GenerateUlid();
            const uint64_t hype_block_id = id::HashChildIdToBlockId(hype_ulid);
            const std::string generated_at = "";  // ISO-8601 stamp is Phase-2 cost telemetry
            CortrixBlock hb;
            hb.doc_id = task.doc_id;
            hb.chunk_index = 0;
            hb.block_type = static_cast<int>(kBlockHypeQuestion);
            hb.processing_level = static_cast<int>(level);
            hb.block_id = hype_block_id;
            hb.content_text = q.question_text;
            hb.metadata_json = cortrix::spc::BuildHypeQuestionMetadataJson(
                q, /*prompt_version=*/"v1", /*llm_model=*/"gpt-4o-mini",
                /*cost_usd=*/0.0, generated_at);
            hb.data = cortrix::spc::BuildHypeQuestionBlock(
                q, /*prompt_version=*/"v1", /*llm_model=*/"gpt-4o-mini",
                /*cost_usd=*/0.0, generated_at);
            child_blocks.push_back(std::move(hb));
            if (!q.embedding.empty()) {
                vec_points.push_back({q.embedding.data(), child_blocks.back().block_id});
            }
        }
    }

    // Assemble the F08 META block from the pre-generated mb (Stage 3.5) + its Stage-4
    // embedding, appending it to the write set so the same BeginWrite/block_insert loop
    // persists it (same blocks table + same F25 txn; L3 → P-HNSW). [③a: gen+embed moved
    // earlier; here only construct.]
    if (meta_mb) {
        // ④ F07 for the META block: ComputeLevel special-cases block_type==kBlockMeta → Matrix
        // level 0 / score 0.2 (ARCH §5.2.1 lock), regardless of parser/enricher. Same dual-write
        // as children: the level goes into both the header byte and blocks.processing_level (the
        // embed gating above used the TASK level, so a META block can still carry its L3 vector).
        cortrix_block_header_t meta_hdr{};
        float meta_score = 0.0f;
        cortrix::scoring::ScoringInput msin;
        msin.parser_name = d.parser_name;
        msin.block_type = static_cast<uint16_t>(kBlockMeta);
        scorer_.AssignInitialScore(meta_hdr, meta_score, msin);

        CortrixBlock meta_block;
        meta_block.doc_id = task.doc_id;
        meta_block.chunk_index = 0;  // F08: the doc-level Chunk[0]
        meta_block.block_type = static_cast<int>(kBlockMeta);
        meta_block.processing_level = meta_hdr.processing_level;  // F07 Matrix level (0 for META)
        meta_block.block_id = id::HashChildIdToBlockId(meta_mb->block_id);
        meta_block.content_text = meta_mb->block_text;
        meta_block.metadata_json = meta_mb->metadata_json.dump();
        meta_block.data = BlockBuild(
            kBlockMeta, static_cast<ProcessingLevel>(meta_hdr.processing_level),
            meta_mb->block_text, meta_block.metadata_json, "",
            static_cast<uint16_t>(meta_embedding.dim), 0);
        score_by_block[meta_block.block_id] = meta_score;
        child_blocks.push_back(std::move(meta_block));
        if (level >= 3 && !meta_embedding.vector.empty()) {
            vec_points.push_back(
                {meta_embedding.vector.data(), child_blocks.back().block_id});
        }
    }

    // Phase 2 — transactional write. SPC never writes a blob, so writes_blob=false
    // (F25 §10.4). P-HNSW first, then SQLite (parents + child blocks) (design §4.5);
    // the only rows ahead of P-HNSW are the doc-level FTS row and the contextual
    // label rows, which the rollback needs to find what it must drop. The rollback
    // callback (§9.4) cleans blocks + parents + contextual points idempotently.
    std::vector<BlockId> child_block_ids;
    child_block_ids.reserve(child_blocks.size());
    for (const auto& b : child_blocks) child_block_ids.push_back(b.block_id);

    store::TxnHandle txn;
    Status bw = facade.write_coordinator().BeginWrite(
        task.doc_id, child_block_ids, /*writes_blob=*/false, &txn);
    if (!bw.ok()) {
        task.stage = SPCStage::kError;
        task.error_message = "BeginWrite: " + bw.message();
        return -1;
    }

    // F08→F41 product sync: the row is a doc-level candidate source used by
    // `/documents/discover` and query `granularity=doc|both|auto`. Unlike F03/F07/F40
    // auxiliary columns below, this is part of the benchmark-visible candidate path.
    //
    // Write it immediately after BeginWrite, before vector/block stores. F25 PWL is a
    // compensating lifecycle, not a SQLite transaction; writing this row first means:
    //   - a later vector/block/store failure rolls it back through the registered callback;
    //   - a crash before blocks are complete is recovered as ROLLBACK and cleans it;
    //   - a crash after blocks are complete can be inferred COMMITTED with the row present.
    if (doc_fts5_row) {
        sqlite3* db = facade.store().db_handle();
        if (!db) {
            facade.write_coordinator().Rollback(txn);
            task.stage = SPCStage::kError;
            task.error_message = "doc_fts5_index upsert failed: store db unavailable";
            return -1;
        }
        Status wf = cortrix::doc_summary::UpsertDocFts5Row(db, *doc_fts5_row);
        if (!wf.ok()) {
            facade.write_coordinator().Rollback(txn);
            task.stage = SPCStage::kError;
            task.error_message = "doc_fts5_index upsert failed: " + wf.message();
            return -1;
        }
    }

    // [addendum §3.8 W2] contextual dual-vector label mapping rows, written BEFORE
    // any point. A contextual point is keyed by its own derived label, not by one
    // of this txn's block ids, so its row is the only record of it: the rollback
    // callback finds the point through the row by the txn's block ids, which works
    // even when no block row was written yet (a crash or a failure before the
    // block inserts). A point whose row did not land is left out of the index
    // instead of being added with nothing to resolve or clean it. Non-fatal like
    // the other auxiliary persists: the child's primary point still goes in, and
    // the contextual path loses that chunk exactly as an unresolvable hit would.
    if (!ctx_label_rows.empty()) {
        sqlite3* label_db = facade.store().db_handle();
        std::unordered_set<uint64_t> unlabeled;
        for (const auto& lr : ctx_label_rows) {
            Status wl = label_db ? cortrix::spc::WriteContextualVecLabel(label_db, lr)
                                 : Status::Unavailable("store db unavailable");
            if (!wl.ok()) {
                CORTRIX_LOG_WARN("spc",
                    "contextual point skipped for child_id={} (doc_id={}): label row not "
                    "persisted: {}",
                    lr.child_id, task.doc_id, wl.message());
                unlabeled.insert(lr.label);
            }
        }
        if (!unlabeled.empty()) {
            vec_points.erase(
                std::remove_if(vec_points.begin(), vec_points.end(),
                               [&](const auto& p) { return unlabeled.count(p.second) > 0; }),
                vec_points.end());
        }
    }

    if (!vec_points.empty()) {
        Status av = facade.vec_index().AddPoints(vec_points);
        if (!av.ok()) {
            facade.write_coordinator().Rollback(txn);
            task.stage = SPCStage::kError;
            task.error_message = "AddPoints: " + av.message();
            return -1;
        }
    }

    // parents land in the `parents` table regardless of level whenever they exist
    // (Inc 4-3 item 7). Flat-fallback children have no parent row (item 8).
    for (const auto& p : out.parents) {
        CortrixParent cp = ToCortrixParent(p);
        int rc = facade.store().parent_insert(cp);
        if (rc != 0) {
            facade.write_coordinator().Rollback(txn);
            task.stage = SPCStage::kError;
            task.error_message = "parent_insert failed";
            return -1;
        }
    }

    // F03/F07: the borrowed sqlite3* for inline enrichment + semantic_score persistence.
    // nullptr for non-SQLite stores (test fakes) → those writes are skipped (the core block
    // is already inserted). The SPC write is already serialized per-NS by the F25 coordinator;
    // WriteEnrichment / WriteScore run their own statements — safe because neither block_insert
    // nor the F25 coordinator holds an open SQLite txn (F25 is a pure PWL; crash consistency =
    // compensating rollback). Both persists are NON-FATAL (mirror the F08 META-gen skip above):
    // the block row + vector are the primary deliverable, enriched_score / semantic_score are
    // auxiliary quality columns that degrade to NULL, so a failure logs and continues rather
    // than discard the whole doc (WriteEnrichment also rolls back its own partial write).
    sqlite3* store_db = facade.store().db_handle();
    const int64_t enrich_now_unix =
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    for (auto& b : child_blocks) {
        int rc = facade.store().block_insert(b);
        if (rc != 0) {
            facade.write_coordinator().Rollback(txn);
            task.stage = SPCStage::kError;
            task.error_message = "block_insert failed";
            return -1;
        }
        if (store_db) {
            // F03 §3.1: enriched_score + entities, keyed by child_id (META / memory carry none).
            if (!b.child_id.empty()) {
                auto eit = enrich_by_child.find(b.child_id);
                // [D10a] A persist failure AFTER a successful enrich stage must be
                // re-owed in enrich_state below — a WARN alone loses the member
                // silently, because the retry sweeper only repairs what the ledger
                // owes (the backfill side already accounts this way).
                bool f03_persist_owed = false;
                bool f35_persist_owed = false;
                std::string persist_err;
                if (eit != enrich_by_child.end() && eit->second.ok()) {
                    Status we = cortrix::spc::WriteEnrichment(store_db, b.block_id, eit->second);
                    if (!we.ok()) {
                        CORTRIX_LOG_WARN("spc",
                            "F03 enrichment persist skipped for block_id={} (doc_id={}): {}",
                            b.block_id, task.doc_id, we.message());
                        f03_persist_owed = true;
                        persist_err = "CX_ERR_SPC_PERSIST_FAILED[f03]: " + we.message();
                    }
                }
                // [I2 · F35 §4.1] contextualized_* columns (child rows only). Gated on the
                // F35 output inside the merged result (contextualized_status / engaged
                // optionals), NOT on merged.ok() — F35 can degrade (status=failed) while F03
                // succeeded, and the §4.1 columns must still record the F35 outcome. No-op
                // when the chain had no F35 stage (columns stay NULL/0).
                if (eit != enrich_by_child.end()) {
                    Status wc = cortrix::spc::WriteContextualized(store_db, b.block_id, eit->second);
                    if (!wc.ok()) {
                        CORTRIX_LOG_WARN("spc",
                            "F35 contextualized persist skipped for block_id={} (doc_id={}): {}",
                            b.block_id, task.doc_id, wc.message());
                        // Owe f35 only when F35 actually produced an outcome to
                        // persist (engaged chains; no-F35 chains no-op inside).
                        if (eit->second.contextualized_status != 0 ||
                            eit->second.contextualized_text.has_value()) {
                            f35_persist_owed = true;
                            if (persist_err.empty()) {
                                persist_err =
                                    "CX_ERR_SPC_PERSIST_FAILED[f35]: " + wc.message();
                            }
                        }
                    }
                }
                // [Q4 · F40 §6.1] Persist the child's SPLADE sparse vector to
                // blocks.sparse_vec (durable copy / index-rebuild source) AND index
                // it into the per-NS inverted index (live serving). A child with no
                // active sparse terms (dead chunk, §6.5) writes NULL + indexes
                // nothing. Both are best-effort fail-soft: a sparse persist/index
                // fault degrades the chunk to dense+FTS5, never fails the doc write.
                if (sparse_registry_ != nullptr) {
                    auto spit = sparse_by_child.find(b.child_id);
                    const cortrix::retrieval::SparseVector empty_vec;
                    const cortrix::retrieval::SparseVector& sv =
                        spit != sparse_by_child.end() ? spit->second : empty_vec;
                    Status wsv = cortrix::retrieval::WriteSparseVec(store_db, b.block_id, sv);
                    if (!wsv.ok()) {
                        CORTRIX_LOG_WARN("spc",
                            "F40 sparse_vec persist skipped for block_id={} (doc_id={}): {}",
                            b.block_id, task.doc_id, wsv.message());
                    }
                    if (!sv.empty()) {
                        if (cortrix::retrieval::ISparseRetriever* sparse =
                                sparse_registry_->GetOrOpen(facade.namespace_id())) {
                            Status add = sparse->Add(facade.namespace_id(), b.child_id, sv);
                            if (!add.ok()) {
                                CORTRIX_LOG_WARN("spc",
                                    "F40 sparse index Add skipped for child_id={} (ns={}): {}",
                                    b.child_id, facade.namespace_id(), add.message());
                            }
                        }
                    }
                }
                // [addendum §3.7] enrich_state coverage row — the per-chunk SoT the
                // retry sweeper scans. Written only when the enrich stage ran (no
                // LLM configured ⇒ no debt concept). Non-fatal like the other
                // auxiliary persists.
                if (enrich_stage_ran) {
                    cortrix::spc::EnrichStateRow es;
                    es.block_id = b.block_id;
                    es.doc_id = task.doc_id;
                    es.child_id = b.child_id;
                    auto fit = enrich_failed_by_child.find(b.child_id);
                    std::string owed_members = fit != enrich_failed_by_child.end()
                                                   ? fit->second
                                                   : std::string();
                    // [D10a] union in members whose enrich succeeded but persist
                    // failed, so the sweeper regenerates AND re-persists them.
                    auto add_owed = [&owed_members](const char* m) {
                        if (owed_members.find(m) != std::string::npos) return;
                        if (!owed_members.empty()) owed_members += ",";
                        owed_members += m;
                    };
                    if (f03_persist_owed) add_owed("f03");
                    if (f35_persist_owed) add_owed("f35");
                    const bool owed = !owed_members.empty();
                    es.status = owed ? cortrix::spc::kEnrichStatusPendingRetry
                                     : cortrix::spc::kEnrichStatusOk;
                    if (owed) {
                        es.failed_members = owed_members;
                        auto eit2 = enrich_error_by_child.find(b.child_id);
                        if (eit2 != enrich_error_by_child.end() && !eit2->second.empty()) {
                            es.last_error = common::Utf8SafeTruncateSanitized(eit2->second, 200);
                        } else if (!persist_err.empty()) {
                            es.last_error = common::Utf8SafeTruncateSanitized(persist_err, 200);
                        }
                        es.next_retry_at =
                            enrich_now_unix + cortrix::spc::kEnrichRetryFirstDelaySec;
                    }
                    es.updated_at = enrich_now_unix;
                    Status wes = cortrix::spc::UpsertEnrichState(store_db, es);
                    if (!wes.ok()) {
                        CORTRIX_LOG_WARN("spc",
                            "enrich_state persist skipped for block_id={} (doc_id={}): {}",
                            b.block_id, task.doc_id, wes.message());
                    }
                }
            }
            // F07 §5.1.2: write-time semantic_score for every F07-scored block (L2/L3 children
            // + META). Keyed by block_id (the fast L0/L1/memory paths never populate the map).
            auto sit = score_by_block.find(b.block_id);
            if (sit != score_by_block.end()) {
                Status ws = cortrix::scoring::WriteScore(store_db, b.block_id, sit->second);
                if (!ws.ok()) {
                    CORTRIX_LOG_WARN("spc",
                        "F07 semantic_score persist skipped for block_id={} (doc_id={}): {}",
                        b.block_id, task.doc_id, ws.message());
                }
            }
        }
    }

    Status cm = facade.write_coordinator().Commit(txn);
    if (!cm.ok()) {
        task.stage = SPCStage::kError;
        task.error_message = "Commit: " + cm.message();
        return -1;
    }

    // Phase 3 — document status.
    if (MarkDocumentReady(task, facade) != 0) return -1;
    task.stage = SPCStage::kDone;
    // [⑤c] F41 doc-summary enqueue seam: a fully written document fires the hook
    // (no-op unless production installed the seam via SetDocSummaryEnqueue).
    OnDocumentWritten(task.doc_id, task.namespace_name);
    return 0;
}

void SPCPipeline::SetDocSummaryEnqueue(
    std::function<void(const async::SubmitRequest&)> fn) {
    doc_summary_enqueue_ = std::move(fn);
}

void SPCPipeline::SetEnricherChain(cortrix::spc::EnricherChain* chain) {
    enricher_chain_ = chain;
}

void SPCPipeline::SetSparseIndexRegistry(
    cortrix::retrieval::SparseIndexRegistry* registry) {
    sparse_registry_ = registry;
}

void SPCPipeline::SetMemoryBlockWriteHook(std::function<void(const SPCTask&)> fn) {
    memory_block_write_hook_ = std::move(fn);
}

void SPCPipeline::SetCleaningConfigResolver(
    std::function<cortrix::spc::CleaningConfig(const std::string& ns_id)> fn) {
    cleaning_config_resolver_ = std::move(fn);
}

void SPCPipeline::OnDocumentWritten(const std::string& doc_id,
                                    const std::string& ns_id) {
    if (!doc_summary_enqueue_) return;  // feature off (no F42 scheduler wired)
    async::SubmitRequest req;
    req.namespace_id = ns_id;
    req.doc_id = doc_id;
    // content_hash = doc_id makes a repeat OnDocumentWritten for the SAME doc within
    // the debounce window self-merge (no duplicate summary). NOTE: F42's debounce is
    // keyed on doc_id alone (TaskManager::FindRecentTaskByDocId ignores task_type +
    // terminal status), so a doc-summary enqueue can collide with the doc's own
    // (possibly completed) doc-parse task — resolving that (debounce per task_type)
    // belongs to the F42 main-wiring step.
    req.content_hash = doc_id;
    req.task_type = async::kTaskDocSummary;
    doc_summary_enqueue_(req);
}

}  // namespace cortrix
