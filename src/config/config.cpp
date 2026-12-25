#include <algorithm>
#include <cctype>
#include <cstdint>
#include "cortrix/config/config.h"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <utility>

#include "yaml-cpp/yaml.h"
#include "cortrix/logging/logging.h"
#include "cortrix/ml/execution_provider.h"
#include "cortrix/chunker/chunker_guc.h"
#include "cortrix/reranker/reranker_config.h"
#include "cortrix/resource/ns_limit_preflight.h"

namespace cortrix {

namespace {

std::string GetEnv(const char* name) {
    const char* val = std::getenv(name);
    return val ? std::string(val) : "";
}

bool GetEnvBool(const char* name, bool default_val) {
    std::string val = GetEnv(name);
    if (val.empty()) return default_val;
    return val == "true" || val == "1";
}

int GetEnvInt(const char* name, int default_val) {
    std::string val = GetEnv(name);
    if (val.empty()) return default_val;
    try {
        return std::stoi(val);
    } catch (...) {
        return default_val;
    }
}

bool ProvidersEqual(const std::string& lhs, const std::string& rhs) {
    ml::ExecutionProvider lhs_provider;
    ml::ExecutionProvider rhs_provider;
    return ml::ParseExecutionProvider(lhs, &lhs_provider).ok() &&
           ml::ParseExecutionProvider(rhs, &rhs_provider).ok() &&
           lhs_provider == rhs_provider;
}

bool IsIpv4Loopback(const std::string& host) {
    int octets[4] = {0, 0, 0, 0};
    size_t start = 0;
    for (int index = 0; index < 4; ++index) {
        const size_t end = host.find('.', start);
        if ((index < 3 && end == std::string::npos) ||
            (index == 3 && end != std::string::npos)) {
            return false;
        }
        const size_t length = (end == std::string::npos ? host.size() : end) - start;
        if (length == 0 || length > 3) return false;
        const std::string part = host.substr(start, length);
        if (!std::all_of(part.begin(), part.end(),
                         [](unsigned char ch) { return std::isdigit(ch) != 0; })) {
            return false;
        }
        try {
            octets[index] = std::stoi(part);
        } catch (...) {
            return false;
        }
        if (octets[index] < 0 || octets[index] > 255) return false;
        start = end == std::string::npos ? host.size() : end + 1;
    }
    return octets[0] == 127;
}

bool IsLoopbackHost(const std::string& host) {
    std::string normalized = host;
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return normalized == "localhost" || normalized == "::1" || normalized == "[::1]" ||
           IsIpv4Loopback(normalized);
}

bool IsWildcardHost(const std::string& host) {
    return host == "0.0.0.0" || host == "::" || host == "[::]";
}

void ApplyCanonicalAndLegacyProvider(const std::string& canonical,
                                     const std::string& legacy,
                                     const std::string& context,
                                     std::string* effective,
                                     std::string* error) {
    if (effective == nullptr || error == nullptr) return;
    if (canonical.empty() && legacy.empty()) return;
    error->clear();
    if (!canonical.empty()) {
        *effective = canonical;
        if (!legacy.empty() && !ProvidersEqual(canonical, legacy)) {
            *error = context + " canonical execution_provider conflicts with deprecated alias";
        }
        return;
    }
    if (!legacy.empty()) *effective = legacy;
}

void LoadFromYaml(const std::string& path, CortrixConfig& config) {
    YAML::Node root;
    try {
        root = YAML::LoadFile(path);
    } catch (const std::exception& e) {
        std::cerr << "[config] WARN: Failed to load YAML file '" << path
                  << "': " << e.what() << ", using defaults\n";
        return;
    }

    // server
    if (root["server"]) {
        auto s = root["server"];
        if (s["host"]) config.server.host = s["host"].as<std::string>();
        if (s["port"]) config.server.port = s["port"].as<int>();
        if (s["thread_count"]) config.server.thread_count = s["thread_count"].as<int>();
        if (s["max_payload_bytes"]) config.server.max_payload_bytes = s["max_payload_bytes"].as<int64_t>();
        if (s["allow_unauthenticated_container_bind"])
            config.server.allow_unauthenticated_container_bind =
                s["allow_unauthenticated_container_bind"].as<bool>();
    }

    // auth
    if (root["auth"]) {
        auto a = root["auth"];
        if (a["enabled"]) config.auth.enabled = a["enabled"].as<bool>();
        if (a["api_keys"]) {
            config.auth.api_keys.clear();
            for (const auto& key_node : a["api_keys"]) {
                ApiKeyConfig kc;
                if (key_node["key_hash"]) kc.key_hash = key_node["key_hash"].as<std::string>();
                if (key_node["tenant_id"]) kc.tenant_id = key_node["tenant_id"].as<std::string>();
                if (key_node["permissions"]) kc.permissions = key_node["permissions"].as<int>();
                if (key_node["expires_at"]) kc.expires_at = key_node["expires_at"].as<int64_t>();
                // allowed_namespaces removed (ARCHITECTURE V6): namespace authz is
                // runtime PermissionService::BatchCheck, not a static per-key list.
                config.auth.api_keys.push_back(std::move(kc));
            }
        }
    }

    // log
    if (root["log"]) {
        auto l = root["log"];
        if (l["level"]) config.log.level = l["level"].as<std::string>();
        if (l["format"]) config.log.format = l["format"].as<std::string>();
        if (l["output"]) config.log.output = l["output"].as<std::string>();
    }

    // namespace
    if (root["namespace"]) {
        auto n = root["namespace"];
        if (n["data_dir"]) config.ns.data_dir = n["data_dir"].as<std::string>();
        // Parsed, validated and then never used by anything: ignored with a warning.
        if (n["max_active"]) config.ns.ignored_keys.push_back("namespace.max_active");
        if (n["idle_timeout_s"]) config.ns.ignored_keys.push_back("namespace.idle_timeout_s");
        if (n["max_namespaces_per_instance"])
            config.ns.max_namespaces_per_instance =
                n["max_namespaces_per_instance"].as<int64_t>();
        if (n["load_timeout_ms_per_ns"])
            config.ns.load_timeout_ms_per_ns = n["load_timeout_ms_per_ns"].as<int64_t>();
    }

    // embedding
    if (root["embedding"]) {
        auto e = root["embedding"];
        if (e["model_path"]) config.embedding.model_path = e["model_path"].as<std::string>();
        if (e["tokenizer_path"]) config.embedding.tokenizer_path = e["tokenizer_path"].as<std::string>();
        if (e["dimension"]) config.embedding.dimension = e["dimension"].as<int>();
        if (e["max_seq_length"]) config.embedding.max_seq_length = e["max_seq_length"].as<int>();
        const std::string canonical = e["execution_provider"]
            ? e["execution_provider"].as<std::string>() : "";
        const std::string legacy = e["gpu_provider"]
            ? e["gpu_provider"].as<std::string>() : "";
        if (!legacy.empty()) config.embedding.gpu_provider = legacy;
        ApplyCanonicalAndLegacyProvider(canonical, legacy, "embedding",
                                        &config.embedding.execution_provider,
                                        &config.embedding.execution_provider_error);
    }

    // Helper lambda: parse a LlmConfig node
    auto parseLlm = [](const YAML::Node& n, LlmConfig& cfg) {
        if (n["provider"]) cfg.provider = n["provider"].as<std::string>();
        if (n["api_key"])  cfg.api_key  = n["api_key"].as<std::string>();
        if (n["model"])    cfg.model    = n["model"].as<std::string>();
        if (n["base_url"]) cfg.base_url = n["base_url"].as<std::string>();
        if (n["timeout_ms"]) cfg.timeout_ms = n["timeout_ms"].as<int>();
        if (n["batch_size"]) cfg.batch_size = n["batch_size"].as<int>();
        if (n["max_tokens"]) cfg.max_tokens = n["max_tokens"].as<int>();
        if (n["hype_questions_per_chunk"])
            cfg.hype_questions_per_chunk = n["hype_questions_per_chunk"].as<int>();
        if (n["ctx_max_output_tokens"])
            cfg.ctx_max_output_tokens = n["ctx_max_output_tokens"].as<int>();
        if (n["ctx_guard_chars_per_token"])
            cfg.ctx_guard_chars_per_token = n["ctx_guard_chars_per_token"].as<int>();
    };

    // semantic_llm — query variants (rag_fusion) and LLM rerank (llm_rerank) per request
    if (root["semantic_llm"]) parseLlm(root["semantic_llm"], config.semantic_llm);

    // vision_llm — multimodal model for OCR image enhancement
    if (root["vision_llm"])   parseLlm(root["vision_llm"],   config.vision_llm);

    // agent_llm — conversational model for RAG/chat (also read by cortrix-agent)
    if (root["agent_llm"])    parseLlm(root["agent_llm"],    config.agent_llm);

    // doc_summary_llm — [F41] ingest-side document summary (async via F42). This
    // parse was missing when the role landed (F42-1 added the field + the main.cpp
    // consumer only) — without it a configured doc_summary_llm: block never reached
    // IsConfigured() and the feature stayed OFF.
    if (root["doc_summary_llm"]) parseLlm(root["doc_summary_llm"], config.doc_summary_llm);

    // enricher_llm — [F03 · gap①] SPC ingest enricher (NER + summary), plan B
    // (F03 §2.7.bis): connection triple here, tuning fields keep the F03 defaults.
    if (root["enricher_llm"])    parseLlm(root["enricher_llm"],    config.enricher_llm);

    // Backward compatibility: old "llm:" key maps to semantic_llm
    if (root["llm"] && !root["semantic_llm"]) {
        parseLlm(root["llm"], config.semantic_llm);
    }

    // vision_llm inherits semantic_llm for any unset fields
    // (provider, api_key, base_url typically the same; only model differs)
    if (config.vision_llm.provider.empty())  config.vision_llm.provider  = config.semantic_llm.provider;
    if (config.vision_llm.api_key.empty())   config.vision_llm.api_key   = config.semantic_llm.api_key;
    if (config.vision_llm.base_url.empty())  config.vision_llm.base_url  = config.semantic_llm.base_url;

    // spc
    if (root["spc"]) {
        auto s = root["spc"];
        if (s["worker_count"]) config.spc.worker_count = s["worker_count"].as<int>();
        if (s["parser_max_concurrent"])
            config.spc.parser_max_concurrent = s["parser_max_concurrent"].as<int>();
        if (s["max_queue_size"]) config.spc.max_queue_size = s["max_queue_size"].as<int>();
        if (s["task_timeout_s"]) config.spc.task_timeout_s = s["task_timeout_s"].as<int>();
        if (s["python_bin"]) config.spc.python_bin = s["python_bin"].as<std::string>();
        if (s["parse_pdf_script"]) config.spc.parse_pdf_script = s["parse_pdf_script"].as<std::string>();
        if (s["parse_word_script"]) config.spc.parse_word_script = s["parse_word_script"].as<std::string>();
        if (s["parser_timeout_s"]) config.spc.parser_timeout_s = s["parser_timeout_s"].as<int>();
        if (s["max_pages"]) config.spc.max_pages = s["max_pages"].as<int>();
        if (s["chunk_size"]) config.spc.chunk_size = s["chunk_size"].as<int>();
        if (s["chunk_overlap"]) config.spc.chunk_overlap = s["chunk_overlap"].as<int>();
        if (s["chunker"]) {
            auto c = s["chunker"];
            if (c["parent_size"]) config.spc.chunker.parent_size = c["parent_size"].as<int>();
            if (c["child_size"]) config.spc.chunker.child_size = c["child_size"].as<int>();
            if (c["child_overlap"]) config.spc.chunker.child_overlap = c["child_overlap"].as<int>();
        }
        if (s["embedding_batch_size"]) config.spc.embedding_batch_size = s["embedding_batch_size"].as<int>();
        if (s["onnx_intra_threads"]) config.spc.onnx_intra_threads = s["onnx_intra_threads"].as<int>();
        if (s["onnx_inter_threads"]) config.spc.onnx_inter_threads = s["onnx_inter_threads"].as<int>();
        if (s["ocr_script"]) config.spc.ocr_script = s["ocr_script"].as<std::string>();
        if (s["ocr_timeout_s"]) config.spc.ocr_timeout_s = s["ocr_timeout_s"].as<int>();
        if (s["ocr_confidence_threshold"]) config.spc.ocr_confidence_threshold = s["ocr_confidence_threshold"].as<float>();
        if (s["ocr_enable_cls"]) config.spc.ocr_enable_cls = s["ocr_enable_cls"].as<bool>();
        if (s["enable_crash_recovery"]) config.spc.enable_crash_recovery = s["enable_crash_recovery"].as<bool>();
        if (s["vision_llm_script"]) config.spc.vision_llm_script = s["vision_llm_script"].as<std::string>();
        if (s["vision_llm_timeout_s"]) config.spc.vision_llm_timeout_s = s["vision_llm_timeout_s"].as<int>();
        if (s["require_parsers"]) config.spc.require_parsers = s["require_parsers"].as<bool>();
        if (s["enrich_sweep_interval_sec"]) config.spc.enrich_sweep_interval_sec = s["enrich_sweep_interval_sec"].as<int>();
        if (s["enrich_sweep_batch"]) config.spc.enrich_sweep_batch = s["enrich_sweep_batch"].as<int>();
    }

    // upload
    if (root["upload"]) {
        auto u = root["upload"];
        if (u["max_file_size"]) config.upload.max_file_size = u["max_file_size"].as<int64_t>();
        if (u["large_file_threshold"]) config.upload.large_file_threshold = u["large_file_threshold"].as<int64_t>();
        if (u["allowed_mime_types"]) {
            config.upload.allowed_mime_types.clear();
            for (const auto& mt : u["allowed_mime_types"]) {
                config.upload.allowed_mime_types.push_back(mt.as<std::string>());
            }
        }
        if (u["temp_dir"]) config.upload.temp_dir = u["temp_dir"].as<std::string>();
        if (u["max_concurrent_uploads"]) config.upload.max_concurrent_uploads = u["max_concurrent_uploads"].as<int>();
    }

    // watch_dir
    if (root["watch_dir"]) {
        auto w = root["watch_dir"];
        if (w["data_dir"]) config.watch_dir.data_dir = w["data_dir"].as<std::string>();
        if (w["namespace_name"]) config.watch_dir.namespace_name = w["namespace_name"].as<std::string>();
        if (w["watch_enabled"]) config.watch_dir.watch_enabled = w["watch_enabled"].as<bool>();
        if (w["fsevents_latency_s"]) config.watch_dir.fsevents_latency_s = w["fsevents_latency_s"].as<double>();
        if (w["scan_batch_size"]) config.watch_dir.scan_batch_size = w["scan_batch_size"].as<int>();
        if (w["max_concurrent_imports"]) config.watch_dir.max_concurrent_imports = w["max_concurrent_imports"].as<int>();
        if (w["error_threshold"]) config.watch_dir.error_threshold = w["error_threshold"].as<int>();
        if (w["ignore_patterns"]) {
            config.watch_dir.ignore_patterns.clear();
            for (const auto& p : w["ignore_patterns"]) {
                config.watch_dir.ignore_patterns.push_back(p.as<std::string>());
            }
        }
        if (w["allowed_extensions"]) {
            config.watch_dir.allowed_extensions.clear();
            for (const auto& e : w["allowed_extensions"]) {
                config.watch_dir.allowed_extensions.push_back(e.as<std::string>());
            }
        }
    }

    // memory
    if (root["memory"]) {
        auto m = root["memory"];
        if (m["default_ttl_seconds"]) config.memory.default_ttl_seconds = m["default_ttl_seconds"].as<int>();
        if (m["text_to_sql_ttl_seconds"]) config.memory.text_to_sql_ttl_seconds = m["text_to_sql_ttl_seconds"].as<int>();
        if (m["inject_recent_turns"]) config.memory.inject_recent_turns = m["inject_recent_turns"].as<int>();
        if (m["inject_max_tokens"]) config.memory.inject_max_tokens = m["inject_max_tokens"].as<int>();
        if (m["max_sessions_per_namespace"]) config.memory.max_sessions_per_namespace = m["max_sessions_per_namespace"].as<int>();
        if (m["max_interactions_per_session"]) config.memory.max_interactions_per_session = m["max_interactions_per_session"].as<int>();
        if (m["chunk_strategy"]) config.memory.chunk_strategy = m["chunk_strategy"].as<std::string>();
        // [MEM01] memory.decay.* — classified-decay scoring (design § 2.5).
        if (m["decay"]) {
            auto decay = m["decay"];
            if (decay["lambda"]) config.memory.decay_lambda = decay["lambda"].as<double>();
            if (decay["min_score"]) config.memory.decay_min_score = decay["min_score"].as<double>();
        }
    }

    // [F20] security — admin access policy
    if (root["security"]) {
        auto sec = root["security"];
        if (sec["admin_bind"]) config.security.admin_bind = sec["admin_bind"].as<std::string>();
        if (sec["allow_public_admin"]) config.security.allow_public_admin = sec["allow_public_admin"].as<bool>();
    }

    // Request rate limiting (off by default)
    if (root["rate_limit"]) {
        auto rl = root["rate_limit"];
        if (rl["enabled"]) config.rate_limit.enabled = rl["enabled"].as<bool>();
        auto stratum = [](const YAML::Node& node, RateLimitStratumConfig& out) {
            if (!node) return;
            if (node["rate_per_sec"]) out.rate_per_sec = node["rate_per_sec"].as<double>();
            if (node["burst"]) out.burst = node["burst"].as<double>();
        };
        stratum(rl["per_ip"], config.rate_limit.per_ip);
        stratum(rl["per_api_key"], config.rate_limit.per_api_key);
        stratum(rl["global"], config.rate_limit.global);
    }

    // F02 reranker model dir
    if (root["reranker"]) {
        auto r = root["reranker"];
        if (r["model_dir"]) config.reranker.model_dir = r["model_dir"].as<std::string>();
        const std::string canonical = r["execution_provider"]
            ? r["execution_provider"].as<std::string>() : "";
        std::string legacy;
        if (r["use_coreml"] && r["use_coreml"].as<bool>()) legacy = "coreml";
        ApplyCanonicalAndLegacyProvider(canonical, legacy, "reranker",
                                        &config.reranker.execution_provider,
                                        &config.reranker.execution_provider_error);
    }

    // F39 query complexity classifier model dir
    if (root["query_complexity"]) {
        auto qc = root["query_complexity"];
        if (qc["model_dir"]) config.query_complexity.model_dir = qc["model_dir"].as<std::string>();
    }

    // Retrieval candidate-pool sizing (F02 over-fetch cap)
    if (root["retrieval"]) {
        auto rt = root["retrieval"];
        if (rt["candidate_multiplier"])
            config.retrieval.candidate_multiplier = rt["candidate_multiplier"].as<int>();
        if (rt["max_candidates"])
            config.retrieval.max_candidates = rt["max_candidates"].as<int>();
    }

    if (root["scatter"]) {
        auto sc = root["scatter"];
        if (sc["max_namespaces_per_query"])
            config.scatter.max_namespaces_per_query = sc["max_namespaces_per_query"].as<int>();
        if (sc["ns_query_timeout_ms"])
            config.scatter.ns_query_timeout_ms = sc["ns_query_timeout_ms"].as<int>();
        if (sc["total_timeout_ms"])
            config.scatter.total_timeout_ms = sc["total_timeout_ms"].as<int>();
    }

    // [OPEN-2] three-stage GC
    if (root["gc"]) {
        auto g = root["gc"];
        if (g["enabled"]) config.gc.enabled = g["enabled"].as<bool>();
        if (g["soft_delete_retention_days"])
            config.gc.soft_delete_retention_days = g["soft_delete_retention_days"].as<int>();
        if (g["blob_gc_retention_days"])
            config.gc.blob_gc_retention_days = g["blob_gc_retention_days"].as<int>();
        if (g["scan_interval_hours"])
            config.gc.scan_interval_hours = g["scan_interval_hours"].as<int>();
        if (g["max_purge_per_run"])
            config.gc.max_purge_per_run = g["max_purge_per_run"].as<int>();
        if (g["max_run_duration_minutes"])
            config.gc.max_run_duration_minutes = g["max_run_duration_minutes"].as<int>();
        if (g["dry_run"]) config.gc.dry_run = g["dry_run"].as<bool>();
        if (g["immediate_purge_enabled"])
            config.gc.immediate_purge_enabled = g["immediate_purge_enabled"].as<bool>();
    }
}

void ApplyEnvOverrides(CortrixConfig& config) {
    std::string val;

    val = GetEnv("CORTRIX_SERVER_HOST");
    if (!val.empty()) config.server.host = val;

    val = GetEnv("CORTRIX_SERVER_ALLOW_UNAUTHENTICATED_CONTAINER_BIND");
    if (!val.empty()) {
        config.server.allow_unauthenticated_container_bind = GetEnvBool(
            "CORTRIX_SERVER_ALLOW_UNAUTHENTICATED_CONTAINER_BIND",
            config.server.allow_unauthenticated_container_bind);
    }

    config.server.port = GetEnvInt("CORTRIX_SERVER_PORT", config.server.port);
    config.server.thread_count = GetEnvInt("CORTRIX_SERVER_THREADS", config.server.thread_count);
    config.spc.max_pages = GetEnvInt("CORTRIX_SPC_MAX_PAGES", config.spc.max_pages);

    val = GetEnv("CORTRIX_LOG_LEVEL");
    if (!val.empty()) config.log.level = val;

    val = GetEnv("CORTRIX_LOG_FORMAT");
    if (!val.empty()) config.log.format = val;

    val = GetEnv("CORTRIX_LOG_OUTPUT");
    if (!val.empty()) config.log.output = val;

    val = GetEnv("CORTRIX_DATA_DIR");
    if (!val.empty()) config.ns.data_dir = val;

    // namespace.max_namespaces_per_instance. Empty counts as not set. A value that is
    // not an integer is recorded and refused by ValidateConfig; the range check also
    // lives there, so the file and the variable fail the same way.
    val = GetEnv(resource::kNamespaceLimitEnvVar);
    if (!val.empty()) {
        std::string parse_error;
        try {
            size_t used = 0;
            const long long parsed = std::stoll(val, &used);
            if (used == val.size()) {
                config.ns.max_namespaces_per_instance = parsed;
            } else {
                parse_error = "trailing characters";
            }
        } catch (...) {
            parse_error = "not an integer";
        }
        if (!parse_error.empty()) {
            config.ns.max_namespaces_env_error =
                std::string(resource::kNamespaceLimitEnvVar) + " must be an integer in range [" +
                std::to_string(resource::kMinNamespaceLimit) + ", " +
                std::to_string(resource::kMaxNamespaceLimit) + "], got '" + val + "'";
        }
    }

    val = GetEnv("CORTRIX_AUTH_ENABLED");
    if (!val.empty()) config.auth.enabled = GetEnvBool("CORTRIX_AUTH_ENABLED", config.auth.enabled);

    const std::string embedding_canonical =
        GetEnv("CORTRIX_EMBEDDING_EXECUTION_PROVIDER");
    const std::string embedding_legacy = GetEnv("CORTRIX_EMBEDDING_DEVICE");
    if (!embedding_legacy.empty()) config.embedding.gpu_provider = embedding_legacy;
    ApplyCanonicalAndLegacyProvider(
        embedding_canonical, embedding_legacy, "embedding environment",
        &config.embedding.execution_provider, &config.embedding.execution_provider_error);

    val = GetEnv("CORTRIX_RERANKER_MODEL_DIR");
    if (!val.empty()) config.reranker.model_dir = val;
    std::string reranker_legacy;
    val = GetEnv("CORTRIX_RERANKER_USE_COREML");
    if (!val.empty() && GetEnvBool("CORTRIX_RERANKER_USE_COREML", false)) {
        reranker_legacy = "coreml";
    }
    ApplyCanonicalAndLegacyProvider(
        GetEnv("CORTRIX_RERANKER_EXECUTION_PROVIDER"), reranker_legacy,
        "reranker environment", &config.reranker.execution_provider,
        &config.reranker.execution_provider_error);
    val = GetEnv("CORTRIX_QUERY_COMPLEXITY_MODEL_DIR");
    if (!val.empty()) config.query_complexity.model_dir = val;

    config.retrieval.candidate_multiplier =
        GetEnvInt("CORTRIX_RETRIEVAL_CANDIDATE_MULTIPLIER", config.retrieval.candidate_multiplier);
    config.retrieval.max_candidates =
        GetEnvInt("CORTRIX_RETRIEVAL_MAX_CANDIDATES", config.retrieval.max_candidates);

    val = GetEnv("CORTRIX_REQUIRE_PARSERS");
    if (!val.empty()) config.spc.require_parsers = GetEnvBool("CORTRIX_REQUIRE_PARSERS", config.spc.require_parsers);

    // [F20] security — admin access policy
    val = GetEnv("CORTRIX_ADMIN_BIND");
    if (!val.empty()) config.security.admin_bind = val;
    val = GetEnv("CORTRIX_ALLOW_PUBLIC_ADMIN");
    if (!val.empty()) config.security.allow_public_admin = GetEnvBool("CORTRIX_ALLOW_PUBLIC_ADMIN", config.security.allow_public_admin);

    // Request rate limiting
    val = GetEnv("CORTRIX_RATE_LIMIT_ENABLED");
    if (!val.empty()) config.rate_limit.enabled = GetEnvBool("CORTRIX_RATE_LIMIT_ENABLED", config.rate_limit.enabled);
}

}  // namespace

CortrixConfig LoadConfig(const std::string& config_path) {
    CortrixConfig config;

    if (!config_path.empty()) {
        std::ifstream f(config_path);
        if (f.good()) {
            LoadFromYaml(config_path, config);
        }
    }

    ApplyEnvOverrides(config);

    return config;
}

std::vector<std::string> ValidateConfig(const CortrixConfig& config) {
    std::vector<std::string> errors;

    // Server validation
    if (config.server.port < 1 || config.server.port > 65535) {
        errors.push_back("server.port must be in range [1, 65535], got " +
                         std::to_string(config.server.port));
    }
    if (config.server.thread_count < 1) {
        errors.push_back("server.thread_count must be >= 1, got " +
                         std::to_string(config.server.thread_count));
    }
    if (config.server.max_payload_bytes <= 0) {
        errors.push_back("server.max_payload_bytes must be > 0, got " +
                         std::to_string(config.server.max_payload_bytes));
    }
    const bool explicit_container_bind =
        config.server.allow_unauthenticated_container_bind &&
        IsWildcardHost(config.server.host);
    if (!config.auth.enabled && !IsLoopbackHost(config.server.host) &&
        !explicit_container_bind) {
        errors.push_back(
            "server.host must be loopback when auth.enabled=false; use 127.0.0.1, "
            "localhost, or ::1; enable authentication before binding to a "
            "non-loopback interface, or explicitly opt into a container-internal "
            "wildcard bind whose host port is published only to loopback (got '" +
            config.server.host + "')");
    }

    // Namespace validation
    if (config.ns.data_dir.empty()) {
        errors.push_back("namespace.data_dir must not be empty");
    }
    if (!config.ns.max_namespaces_env_error.empty()) {
        errors.push_back(config.ns.max_namespaces_env_error);
    } else if (config.ns.max_namespaces_per_instance < resource::kMinNamespaceLimit ||
               config.ns.max_namespaces_per_instance > resource::kMaxNamespaceLimit) {
        errors.push_back("namespace.max_namespaces_per_instance must be in range [" +
                         std::to_string(resource::kMinNamespaceLimit) + ", " +
                         std::to_string(resource::kMaxNamespaceLimit) + "], got " +
                         std::to_string(config.ns.max_namespaces_per_instance) + " (set in " +
                         "the configuration file or by " + resource::kNamespaceLimitEnvVar + ")");
    }

    // Embedding validation
    if (config.embedding.dimension < 1) {
        errors.push_back("embedding.dimension must be >= 1, got " +
                         std::to_string(config.embedding.dimension));
    }
    if (!config.embedding.execution_provider_error.empty()) {
        errors.push_back(config.embedding.execution_provider_error);
    }
    ml::ExecutionProvider embedding_provider;
    Status embedding_provider_status =
        ml::ParseExecutionProvider(config.embedding.execution_provider, &embedding_provider);
    if (!embedding_provider_status.ok()) {
        errors.push_back("embedding.execution_provider: " +
                         embedding_provider_status.message());
    } else {
        Status build_status = ml::ValidateExecutionProviderForBuild(embedding_provider);
        if (!build_status.ok()) {
            errors.push_back("embedding.execution_provider: " + build_status.message());
        }
    }

    if (!config.reranker.execution_provider_error.empty()) {
        errors.push_back(config.reranker.execution_provider_error);
    }
    ml::ExecutionProvider reranker_provider;
    Status reranker_provider_status =
        ml::ParseExecutionProvider(config.reranker.execution_provider, &reranker_provider);
    if (!reranker_provider_status.ok()) {
        errors.push_back("reranker.execution_provider: " + reranker_provider_status.message());
    } else {
        Status build_status = ml::ValidateExecutionProviderForBuild(reranker_provider);
        if (!build_status.ok()) {
            errors.push_back("reranker.execution_provider: " + build_status.message());
        }
    }

    // SPC validation (0 = auto-detect after embedder init)
    if (config.spc.worker_count < 0) {
        errors.push_back("spc.worker_count must be >= 0 (0=auto), got " +
                         std::to_string(config.spc.worker_count));
    }
    if (config.spc.chunk_size < 1) {
        errors.push_back("spc.chunk_size must be >= 1, got " +
                         std::to_string(config.spc.chunk_size));
    }
    if (config.spc.chunk_overlap < 0) {
        errors.push_back("spc.chunk_overlap must be >= 0, got " +
                         std::to_string(config.spc.chunk_overlap));
    }
    if (config.spc.chunk_size > 0 && config.spc.chunk_overlap >= config.spc.chunk_size) {
        errors.push_back("spc.chunk_overlap must be < spc.chunk_size (" +
                         std::to_string(config.spc.chunk_size) + "), got " +
                         std::to_string(config.spc.chunk_overlap));
    }
    {
        Status chunker_status = chunker::ChunkerGuc::ValidateConfig(config.spc.chunker);
        if (!chunker_status.ok()) {
            errors.push_back(chunker_status.message());
        } else {
            // A child is the text that gets embedded, so it must fit the embedding input;
            // a longer child would be truncated and its tail would not be in its vector.
            // An empty model path is stub mode, which truncates nothing.
            if (!config.embedding.model_path.empty() &&
                config.spc.chunker.child_size > config.embedding.max_seq_length) {
                errors.push_back(
                    "spc.chunker.child_size=" + std::to_string(config.spc.chunker.child_size) +
                    " must be <= embedding.max_seq_length (" +
                    std::to_string(config.embedding.max_seq_length) + ")");
            }
            // A child is also the reranker passage, so it must fit the reranker input.
            if (!config.reranker.model_dir.empty()) {
                const int max_seq = reranker::RerankerConfig{}.max_seq_length;
                if (config.spc.chunker.child_size > max_seq) {
                    errors.push_back(
                        "spc.chunker.child_size=" + std::to_string(config.spc.chunker.child_size) +
                        " must be <= reranker max_seq_length (" + std::to_string(max_seq) + ")");
                }
            }
        }
    }
    if (config.spc.max_queue_size < 1) {
        errors.push_back("spc.max_queue_size must be >= 1, got " +
                         std::to_string(config.spc.max_queue_size));
    }

    // Log validation
    {
        const auto& level = config.log.level;
        if (level != "trace" && level != "debug" && level != "info" &&
            level != "warn" && level != "error" && level != "critical" && level != "off") {
            errors.push_back("log.level must be one of {trace,debug,info,warn,error,critical,off}, got '" +
                             level + "'");
        }
    }
    {
        const auto& fmt = config.log.format;
        if (fmt != "json" && fmt != "text") {
            errors.push_back("log.format must be one of {json,text}, got '" + fmt + "'");
        }
    }
    if (config.log.output.empty()) {
        errors.push_back("log.output must not be empty");
    }

    // Upload validation
    if (config.upload.max_file_size <= 0) {
        errors.push_back("upload.max_file_size must be > 0, got " +
                         std::to_string(config.upload.max_file_size));
    }

    // WatchDir validation
    if (config.watch_dir.scan_batch_size < 0) {
        errors.push_back("watch_dir.scan_batch_size must be >= 0, got " +
                         std::to_string(config.watch_dir.scan_batch_size));
    }
    if (config.watch_dir.max_concurrent_imports < 0) {
        errors.push_back("watch_dir.max_concurrent_imports must be >= 0, got " +
                         std::to_string(config.watch_dir.max_concurrent_imports));
    }
    if (config.watch_dir.error_threshold < 0) {
        errors.push_back("watch_dir.error_threshold must be >= 0, got " +
                         std::to_string(config.watch_dir.error_threshold));
    }
    if (config.watch_dir.fsevents_latency_s < 0.0) {
        errors.push_back("watch_dir.fsevents_latency_s must be >= 0.0, got " +
                         std::to_string(config.watch_dir.fsevents_latency_s));
    }

    // SPC timeout validation
    if (config.spc.task_timeout_s < 0) {
        errors.push_back("spc.task_timeout_s must be >= 0, got " +
                         std::to_string(config.spc.task_timeout_s));
    }
    if (config.spc.parser_timeout_s < 0) {
        errors.push_back("spc.parser_timeout_s must be >= 0, got " +
                         std::to_string(config.spc.parser_timeout_s));
    }
    if (config.spc.max_pages < 0) {
        errors.push_back("spc.max_pages must be >= 0, got " +
                         std::to_string(config.spc.max_pages));
    }
    if (config.spc.embedding_batch_size < 1) {
        errors.push_back("spc.embedding_batch_size must be >= 1, got " +
                         std::to_string(config.spc.embedding_batch_size));
    }

    // Memory validation
    if (config.memory.default_ttl_seconds < 0) {
        errors.push_back("memory.default_ttl_seconds must be >= 0, got " +
                         std::to_string(config.memory.default_ttl_seconds));
    }
    if (config.memory.inject_recent_turns < 0) {
        errors.push_back("memory.inject_recent_turns must be >= 0, got " +
                         std::to_string(config.memory.inject_recent_turns));
    }
    if (config.memory.inject_max_tokens < 0) {
        errors.push_back("memory.inject_max_tokens must be >= 0, got " +
                         std::to_string(config.memory.inject_max_tokens));
    }
    if (config.memory.max_sessions_per_namespace < 1) {
        errors.push_back("memory.max_sessions_per_namespace must be >= 1, got " +
                         std::to_string(config.memory.max_sessions_per_namespace));
    }
    if (config.memory.max_interactions_per_session < 1) {
        errors.push_back("memory.max_interactions_per_session must be >= 1, got " +
                         std::to_string(config.memory.max_interactions_per_session));
    }

    // [OPEN-2] GC windows + safety limits
    if (config.gc.soft_delete_retention_days < 0) {
        errors.push_back("gc.soft_delete_retention_days must be >= 0, got " +
                         std::to_string(config.gc.soft_delete_retention_days));
    }
    if (config.gc.blob_gc_retention_days < 0) {
        errors.push_back("gc.blob_gc_retention_days must be >= 0, got " +
                         std::to_string(config.gc.blob_gc_retention_days));
    }
    if (config.gc.scan_interval_hours < 1) {
        errors.push_back("gc.scan_interval_hours must be >= 1, got " +
                         std::to_string(config.gc.scan_interval_hours));
    }
    if (config.gc.max_purge_per_run < 1) {
        errors.push_back("gc.max_purge_per_run must be >= 1, got " +
                         std::to_string(config.gc.max_purge_per_run));
    }
    if (config.gc.max_run_duration_minutes < 1) {
        errors.push_back("gc.max_run_duration_minutes must be >= 1, got " +
                         std::to_string(config.gc.max_run_duration_minutes));
    }

    // Request rate limiting: when on, every bucket needs a positive rate and room
    // for at least one request.
    if (config.rate_limit.enabled) {
        const std::pair<const char*, const RateLimitStratumConfig*> strata[] = {
            {"per_ip", &config.rate_limit.per_ip},
            {"per_api_key", &config.rate_limit.per_api_key},
            {"global", &config.rate_limit.global},
        };
        for (const auto& [name, s] : strata) {
            if (!(s->rate_per_sec > 0.0) || !(s->burst >= 1.0)) {
                errors.push_back(std::string("rate_limit.") + name +
                                 " needs rate_per_sec > 0 and burst >= 1, got rate_per_sec=" +
                                 std::to_string(s->rate_per_sec) +
                                 ", burst=" + std::to_string(s->burst));
            }
        }
    }

    return errors;
}

}  // namespace cortrix
