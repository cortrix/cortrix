#pragma once
#include <memory>
#include <atomic>
#include <chrono>
#include "httplib.h"
#include <nlohmann/json.hpp>
#include "cortrix/agent_friendly/error.h"
#include "cortrix/config/config.h"
#include "cortrix/auth/api_key_auth.h"
#include "cortrix/namespace/namespace_manager.h"

namespace cortrix {

// D3.5 wire⑤c: live doc/block counts come from a per-request NamespaceFacade over
// the F05 resource pool; namespace creation is routed through the F12 catalog.
namespace resource {
class INamespacePool;
}
namespace catalog {
class INSRouter;
}
namespace observability {
class IOperationLogger;
}

class CortrixHttpServer {
public:
    CortrixHttpServer(const CortrixConfig& config, ApiKeyAuth& auth, NamespaceManager& ns_mgr);

    /// Register all routes (F01 routes + extension points for later Features)
    void RegisterRoutes();

    /// Blocking start
    /// @return Ok / Internal(bind failure)
    Status Start();

    /// Graceful shutdown
    void Stop();

    /// Set the F05 NS resource pool for live doc/block count queries (per-request
    /// NamespaceFacade Acquire/Release). Replaces the MVP CortrixNamespaceManager.
    void SetNamespacePool(cortrix::resource::INamespacePool* pool);

    /// Set the F12 NS router used by the create-namespace route (F13). When unset,
    /// POST /api/v1/namespaces falls back to the metadata manager (NamespaceManager).
    void SetNamespaceRouter(cortrix::catalog::INSRouter* router);

    /// Set the F18a operation_log writer for the NamespaceManager instrumentation
    /// site (§9.1: ns_create / ns_delete). Optional — when unset the NS routes run
    /// unchanged (observability strictly additive, C4). Non-owning: the logger
    /// outlives the server (bootstrap owns the ObservabilityModule).
    void SetOperationLogger(cortrix::observability::IOperationLogger* op_logger);

    /// Open-Core edition seam (ARCH OPEN-6 / §8.2.7). The stock CE binary leaves
    /// this at the default "ce". An embedder can set a different edition string from
    /// its on_assembled hook, so GET /api/v1/system/features advertises that
    /// edition; the web UI gates edition-specific navigation on this value. Must be
    /// called before Start() — on_assembled runs before the listener, so the value
    /// is in place by the time any request reads it (no concurrent write/read).
    void SetEdition(const std::string& edition);

    /// Serve the P02a web UI (SPA) from `dir` at the server root. Static assets
    /// are mounted at "/"; unmatched non-/api GET paths fall back to index.html
    /// (BrowserRouter deep links). No-op if dir/index.html is unreadable.
    void EnableWebUi(const std::string& dir);

    /// Get underlying httplib::Server reference (for later Feature route registration)
    httplib::Server& server();

private:
    void RegisterHealthRoutes();
    void RegisterOpenApiRoutes();
    void RegisterSystemRoutes();
    void RegisterNamespaceRoutes();

    // F12 single-SoT accessors: read/delete through the catalog router when
    // injected (creation already does), legacy NamespaceManager otherwise.
    // `filter`=false lists every namespace (no-auth dev mode). `filter`=true
    // restricts the result to `allowed` (the principal's authorized set from
    // PermissionService::ListAuthorizedNamespaces); an empty `allowed` under
    // filter mode lists NONE (deny-by-default), not all.
    nlohmann::json BuildNamespaceListJson(const std::vector<std::string>& allowed, bool filter);
    Status BuildNamespaceJson(const std::string& name, nlohmann::json* out);
    Status DeleteNamespaceUnified(const std::string& name);

    // [F18a §9.1 NamespaceManager site] Emit one operation_log row (action
    // ns_create / ns_delete) on a successful NS mutation. No-op when op_logger_ is
    // null. Identity is read from the thread-local ObservabilityContext (the route
    // runs synchronously on the request thread WithAuth populated). Never throws
    // across the request path (the logger is no-throw, §5.1).
    void EmitNsLog(const std::string& action, const std::string& name);

    CortrixConfig config_;
    ApiKeyAuth& auth_;
    NamespaceManager& ns_mgr_;
    cortrix::resource::INamespacePool* pool_ = nullptr;
    cortrix::catalog::INSRouter* ns_router_ = nullptr;
    cortrix::observability::IOperationLogger* op_logger_ = nullptr;
    httplib::Server svr_;
    std::string edition_ = "ce";  // Open-Core edition reported by GET /system/features
    std::string web_ui_index_;  // index.html payload for the SPA 404 fallback
    std::atomic<bool> running_{false};
    std::chrono::steady_clock::time_point start_time_;
};

/// Write JSON error response
void WriteJsonError(httplib::Response& res, const Status& status,
                    const std::string& request_id = "");
/// The same error response with `structured_data` set to the given object, for an
/// error that carries machine-readable detail. A name of its own, not an overload,
/// so no existing call can resolve to it.
void WriteJsonErrorWithData(httplib::Response& res, const Status& status,
                            const nlohmann::json& structured_data,
                            const std::string& request_id);
/// The `error.code` the error writers send for `status`: its CX_ERR_* token, or the
/// generic code of its status code. For a log entry that must name the same code
/// as the response.
std::string ResolvedErrorCode(const Status& status);
/// Returns namespace route error data: `ns_id` for CX_ERR_NS_NOT_FOUND and
/// CX_ERR_NS_ALREADY_EXISTS, `tenant_id` for CX_ERR_TENANT_NOT_FOUND when given,
/// and an empty object otherwise.
nlohmann::json NamespaceErrorData(const Status& status, const std::string& ns_id,
                                 const std::string& tenant_id = "");
/// Write an error whose code/category/retryable/retry_after_ms are already known
/// (an AgentFriendlyError from a feature's error table) with the same
/// request-scoped fields WriteJsonError adds: `error.request_id` plus the
/// X-Request-Id header when `request_id` is non-empty, and `error.timestamp`.
void WriteAgentFriendlyError(httplib::Response& res, int http_status,
                             const agent_friendly::AgentFriendlyError& error,
                             const std::string& request_id);
/// Add the request-scoped fields of an error response to an already built
/// `{"error": {...}}` body: `error.request_id` plus the X-Request-Id header when
/// `request_id` is non-empty (unless the response already has that header), and
/// `error.timestamp`. No-op on a body without an "error" object.
void AddErrorRequestFields(httplib::Response& res, nlohmann::json& body,
                           const std::string& request_id);
/// Complete an error response that a handler has already written: when `res` has a
/// status of 400 or more and a JSON body with an "error" object, fill in whatever
/// of `error.request_id`, `error.timestamp` and a single X-Request-Id header is
/// missing. An id already in the body or the header is kept, and the body and the
/// header end up with the same id; `request_id` is used only when neither has one.
/// Anything else (a success, a non-JSON or streamed body, an "error" that is not an
/// object) is left untouched. Run by the route wrappers after every handler, so a
/// handler that builds its own error body cannot leave these fields out.
void CompleteErrorEnvelope(httplib::Response& res, const std::string& request_id);
void WriteJsonResponse(httplib::Response& res, int http_status, const nlohmann::json& body,
                       const std::string& request_id = "");

}  // namespace cortrix
