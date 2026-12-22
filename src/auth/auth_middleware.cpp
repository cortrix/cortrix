#include "cortrix/auth/auth_middleware.h"
#include "cortrix/auth/request_credential.h"
#include "cortrix/server/http_server.h"
#include "cortrix/logging/logging.h"
// [F13 S2 · D3.5 wiring] Populate the thread-local ObservabilityContext on every
// agent-facing route from the F13 identity headers + the authenticated user_id, so
// the downstream Engine instrumentation (agent_trace, §11) and the F18a
// operation_log emitter (operation_log_emitter.cpp:49-62) read a filled context.
// WithAuth is the single entry seam every route passes through; doing it here is the
// §5.1 C1/C2 "entry injects user_id from the P08 AuthContext" wiring.
#include "cortrix/agent_trace/http_observability_middleware.h"
#include "cortrix/observability/observability_context.h"

namespace cortrix {

namespace {

// [F13 S2] Parse X-Session-Id/X-Trace-Id/X-Agent-Id via the shared middleware
// (validation + server-generated trace_id fallback, topic 4), overlay the
// authenticated user_id (§5.1 — the context's identity source for both the F13
// ops-view and the F18a user-view tracks), and install the result on the
// thread-local. The auth-disabled path passes the CE single-user identity "default";
// the emitter's "anonymous" fallback applies only without request context.
// Invalid headers are dropped + surfaced via
// X-Cortrix-Header-Warning (never reject the request). Pure-ADD: failure here
// cannot affect auth — it runs only after the auth decision and touches nothing but
// the thread-local context + a response warning header.
void InstallObservabilityContext(const httplib::Request& req, httplib::Response& res,
                                 const std::string& user_id, const std::string& agent_id) {
    observability::HttpHeaders headers;
    for (const char* name : {"X-Session-Id", "X-Trace-Id", "X-Agent-Id"}) {
        if (req.has_header(name)) headers.values[name] = req.get_header_value(name);
    }
    static const agent_trace::HttpObservabilityMiddleware kMiddleware;
    agent_trace::HttpObservabilityResult parsed = kMiddleware.Process(headers);
    // user_id is not a header — it comes from the authenticated principal (§5.1).
    if (!user_id.empty()) parsed.context.user_id = user_id;
    // agent_id: the X-Agent-Id header wins (§6.1); fall back to the auth principal's
    // agent_id only when the header supplied none.
    if (!parsed.context.agent_id.has_value() && !agent_id.empty()) {
        parsed.context.agent_id = agent_id;
    }
    parsed.context.SetThreadLocal();
    if (!parsed.warnings.empty()) {
        res.set_header("X-Cortrix-Header-Warning", "invalid-format");
    }
}

void HandleWithDefaultUser(const httplib::Request& req, httplib::Response& res,
                           RequestContext& rctx, const HttpHandler& handler) {
    rctx.auth.tenant_id = "default_tenant";
    rctx.auth.user_id = "default";
    rctx.auth.permissions = kPermRead | kPermWrite | kPermAdmin;
    InstallObservabilityContext(req, res, rctx.auth.user_id, rctx.auth.agent_id);
    handler(req, res, rctx);
    CompleteErrorEnvelope(res, rctx.request_id);
}

}  // namespace

httplib::Server::Handler WithAuth(ApiKeyAuth& auth, int required_permission, HttpHandler handler) {
    return WithAuth(auth, required_permission, std::move(handler), std::string());
}

httplib::Server::Handler WithAuth(ApiKeyAuth& auth, int required_permission, HttpHandler handler,
                                  std::string denied_hint) {
    return
        [&auth, required_permission, handler, denied_hint](const httplib::Request& req,
                                                           httplib::Response& res) {
            RequestContext rctx;
            rctx.request_id = GenerateRequestId();
            rctx.start_time = std::chrono::steady_clock::now();

            // Auth-disabled CE requests use one identity with full permissions.
            if (!auth.enabled()) {
                HandleWithDefaultUser(req, res, rctx, handler);
                return;
            }

            // Bearer token, else X-API-Key (RequestCredential; the rate limiter's
            // per-key bucket reads the same one).
            const std::string token = RequestCredential(req);
            if (token.empty()) {
                WriteJsonError(res,
                               Status::Unauthenticated("Missing Authorization header or X-API-Key"),
                               rctx.request_id);
                return;
            }

            // Authenticate
            AuthContext actx;
            Status s = auth.Authenticate(token, &actx);
            if (!s.ok()) {
                WriteJsonError(res, s, rctx.request_id);
                return;
            }

            // Extract namespace from URL path if present (e.g., /api/v1/namespaces/:name)
            std::string ns;
            auto it = req.path_params.find("name");
            if (it != req.path_params.end()) {
                ns = it->second;
            }

            // Authorize
            s = auth.Authorize(actx, ns, required_permission);
            if (!s.ok()) {
                // Only the permission-bit refusal gets the hint; the namespace refusal
                // stays the bare CX_ERR_NS_UNAUTHORIZED token (anti-enumeration).
                if (!denied_hint.empty() && s.code() == StatusCode::kPermissionDenied &&
                    s.message().rfind("CX_ERR_", 0) != 0) {
                    s = Status::PermissionDenied(s.message() + "; " + denied_hint);
                }
                WriteJsonError(res, s, rctx.request_id);
                return;
            }

            rctx.auth = actx;
            // [F13 S2] Auth succeeded: install the obs context from the F13 identity
            // headers + the authenticated user_id (§5.1 C1/C2). Runs after the auth
            // decision so it cannot influence authn/authz (pure-ADD).
            InstallObservabilityContext(req, res, actx.user_id, actx.agent_id);
            handler(req, res, rctx);
            // Whatever error body the handler wrote, it leaves with request_id,
            // timestamp and one X-Request-Id header.
            CompleteErrorEnvelope(res, rctx.request_id);
        };
}

httplib::Server::Handler WithDefaultUser(HttpHandler handler) {
    return [handler = std::move(handler)](const httplib::Request& req, httplib::Response& res) {
        RequestContext rctx;
        rctx.request_id = GenerateRequestId();
        rctx.start_time = std::chrono::steady_clock::now();
        HandleWithDefaultUser(req, res, rctx, handler);
    };
}

httplib::Server::Handler NoAuth(HttpHandler handler) {
    return [handler](const httplib::Request& req, httplib::Response& res) {
        RequestContext rctx;
        rctx.request_id = GenerateRequestId();
        rctx.start_time = std::chrono::steady_clock::now();
        // Default AuthContext with admin permissions for unauthenticated endpoints
        rctx.auth.tenant_id = "default_tenant";
        rctx.auth.user_id = "anonymous";
        rctx.auth.permissions = kPermRead | kPermWrite | kPermAdmin;
        handler(req, res, rctx);
        CompleteErrorEnvelope(res, rctx.request_id);
    };
}

}  // namespace cortrix
