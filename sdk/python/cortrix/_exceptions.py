"""Cortrix SDK exception hierarchy.

Layered mapping per ERROR_CODE_SDK_MAP.md:
  - L1 base classes (12): HTTP-status grouping.
  - L2 high-frequency subclasses (23 concrete here; SoT target 26 incl. extension
    slots — see ERROR_CODE_SDK_MAP § 3 and P03 design § 3.3 v1.0.3 tree note).
  - L3 default (100+): routed via L1 base + ``error_code`` / ``category`` metadata.

Every exception inherits ``CortrixError``, which carries the 4 GEN-Agent fields
(``retryable`` / ``category`` / ``retry_after_ms`` / ``structured_data``) so Agent
frameworks can make autonomous retry / routing decisions (AGENT_FRIENDLY.md,
issue 4).
"""

from __future__ import annotations

from typing import Any, Literal, Optional

# GEN-Agent first principle (AGENT_FRIENDLY.md) — enumerable category values.
ErrorCategory = Literal["auth", "quota", "transient", "permanent", "timeout"]


class CortrixError(Exception):
    """Base class for all Cortrix SDK exceptions.

    Carries the GEN-Agent 4 fields (``retryable`` / ``category`` /
    ``retry_after_ms`` / ``structured_data``) populated from the server error
    response when present (``None`` when absent — backward compatible with older
    servers).
    """

    def __init__(
        self,
        message: str,
        *,
        status_code: Optional[int] = None,
        error_code: Optional[str] = None,
        request_id: Optional[str] = None,
        body: Optional[dict[str, Any]] = None,
        # GEN-Agent 4 fields (issue 4)
        retryable: Optional[bool] = None,
        category: Optional[ErrorCategory] = None,
        retry_after_ms: Optional[int] = None,
        structured_data: Optional[dict[str, Any]] = None,
    ) -> None:
        super().__init__(message)
        self.message = message
        self.status_code = status_code
        self.error_code = error_code
        self.request_id = request_id
        self.body = body
        self.retryable = retryable
        self.category = category
        self.retry_after_ms = retry_after_ms
        self.structured_data = structured_data


# === L1 base classes (12) ===


class InvalidRequestError(CortrixError):
    """400 — malformed client request."""


class AuthenticationError(CortrixError):
    """401 — not authenticated or token expired."""


class ForbiddenError(CortrixError):
    """403 — lacks permission for the resource."""


class NotFoundError(CortrixError):
    """404 — resource does not exist."""


class ConflictError(CortrixError):
    """409 — resource conflict (e.g. duplicate namespace name)."""


class PayloadTooLargeError(CortrixError):
    """413 — request body / file too large."""


class RateLimitError(CortrixError):
    """429 — request rate exceeded."""

    def __init__(self, message: str, *, retry_after: Optional[float] = None, **kwargs: Any) -> None:
        super().__init__(message, **kwargs)
        # Convenience: seconds form of the Retry-After header (in addition to
        # the GEN-Agent ``retry_after_ms`` on the base class).
        self.retry_after = retry_after


class InternalServerError(CortrixError):
    """500 — server-side error."""


class ServiceUnavailableError(CortrixError):
    """503 — service temporarily unavailable."""


class FeatureNotAvailableError(CortrixError):
    """Feature not available on this deployment."""


class ConnectionError(CortrixError):
    """Network connection failure (DNS / connection refused)."""


class TimeoutError(CortrixError):
    """Request timed out (504 / client-side timeout)."""


# === L2 subclasses (23 concrete — ERROR_CODE_SDK_MAP § 3 / P03 § 3.3 tree) ===

# --- Namespace (1) ---
class NamespaceNotFoundError(NotFoundError):
    """404 — CX_ERR_NAMESPACE_NOT_FOUND / CX_ERR_NS_NOT_FOUND — namespace does not exist.

    Single-namespace routes such as ``GET /api/v1/namespaces/{name}`` return
    ``CX_ERR_NS_NOT_FOUND``. With auth disabled, a cross-namespace query reports
    the same code per namespace in ``meta.namespaces_failed`` of an HTTP 200
    response instead of raising.
    """


# --- Auth (11 — V3 decision 14, P08 CX_ERR_AUTH_*) ---
class AuthEmailAlreadyExistsError(ConflictError):
    """409 — CX_ERR_AUTH_EMAIL_ALREADY_EXISTS — email already registered."""


class AuthInvalidCredentialsError(AuthenticationError):
    """401 — CX_ERR_AUTH_INVALID_CREDENTIALS — email/password mismatch."""


class AuthInvalidResetCodeError(InvalidRequestError):
    """400 — CX_ERR_AUTH_INVALID_RESET_CODE — reset code invalid/expired."""


class AuthTokenExpiredError(AuthenticationError):
    """401 — CX_ERR_AUTH_TOKEN_EXPIRED — JWT / API Key token expired."""


class AuthBootstrapTokenInvalidError(AuthenticationError):
    """401 — CX_ERR_AUTH_BOOTSTRAP_TOKEN_INVALID — bootstrap token invalid/consumed."""


class AuthInvalidApiKeyError(AuthenticationError):
    """401 — CX_ERR_AUTH_INVALID_API_KEY — API Key invalid/revoked."""


class AuthAdminRequiredError(ForbiddenError):
    """403 — CX_ERR_AUTH_ADMIN_REQUIRED — admin role required."""


class AuthTokenVerificationFailedError(InternalServerError):
    """500 — CX_ERR_AUTH_TOKEN_VERIFICATION_FAILED — token signature verification failed."""


class AuthEmailSendFailedError(ServiceUnavailableError):
    """503 — CX_ERR_AUTH_EMAIL_SEND_FAILED — SMTP send failed."""


class AuthBcryptTimeoutError(InternalServerError):
    """500 — CX_ERR_AUTH_BCRYPT_TIMEOUT — bcrypt hashing timed out (V4 CAT-2 #14)."""


class AuthJwtInitFailedError(InternalServerError):
    """500 — CX_ERR_AUTH_JWT_INIT_FAILED — JWT module init failed."""


# --- cortrix::store (2 — V3 decision 2) ---
class StoreNotFoundError(NotFoundError):
    """404 — CX_ERR_STORE_NOT_FOUND — store key missing (e.g. ParentChunk parent_id)."""


class StoreDbError(ServiceUnavailableError):
    """503 — CX_ERR_STORE_DB_ERROR — underlying DB error (retryable)."""


# --- F14 pgcortrix (1 — V3 decision 4) ---
class F14InvalidFilterError(InvalidRequestError):
    """400 — CX_ERR_F14_INVALID_FILTER — filter JSONB field not in allowlist."""


# --- Retrieval path (8 — F36/F37/F41/F48/MEM02 + LLM/quota/CSRF) ---
class F36ExpandQueriesTimeoutError(TimeoutError):
    """timeout — CX_ERR_F36_EXPAND_TIMEOUT — RAG-Fusion ExpandQueries LLM timeout."""


class F37CragEvaluationFailedError(InternalServerError):
    """500 — CX_ERR_F37_CRAG_EVAL_FAILED — CRAG LLM evaluation failed (fallback active)."""


class F41DocSummaryFailedError(InternalServerError):
    """500 — CX_ERR_F41_DOC_SUMMARY_FAILED — DocSummary LLM call failed."""


class F48AgentToolNotFoundError(NotFoundError):
    """404 — CX_ERR_F48_TOOL_NOT_FOUND — Cortrix Agent tool not registered."""


class MEM02ExtractionFailedError(InternalServerError):
    """500 — CX_ERR_MEM02_EXTRACTION_FAILED — MEM02 LLM extraction failed (fallback active)."""


class LlmCircuitOpenError(ServiceUnavailableError):
    """503 — CX_ERR_LLM_CIRCUIT_OPEN — global LLM circuit breaker open (V4 CC-08)."""


class QuotaExceededError(RateLimitError):
    """429 — a quota is exhausted; waiting does not help.

    Raised for ``CX_ERR_QUOTA_*`` (per-tenant quota) and for the namespace
    create refusals ``CX_ERR_NS_QUOTA_EXCEEDED`` (the instance holds its maximum
    number of namespaces) and ``CX_ERR_NS_RESOURCE_BUDGET_EXCEEDED`` (the
    instance memory budget). ``structured_data`` carries the figures.
    """


class CsrfMismatchError(ForbiddenError):
    """403 — CX_ERR_AUTH_CSRF_MISMATCH — CSRF token missing/mismatched (V4 CC-02)."""


# Error-code -> L2 subclass registry (ERROR_CODE_SDK_MAP § 3). The base client
# consults this first (high-frequency business codes get their precise subclass
# so Agents can ``isinstance``-route); unknown codes fall back to the HTTP-status
# L1 base. ``CX_ERR_QUOTA_*`` is handled by prefix in the selector, not here.
CODE_EXCEPTION_MAP: dict[str, type[CortrixError]] = {
    # Namespace
    "CX_ERR_NAMESPACE_NOT_FOUND": NamespaceNotFoundError,
    "CX_ERR_NS_NOT_FOUND": NamespaceNotFoundError,
    # Namespace create refused by the instance limits (429, not retryable).
    "CX_ERR_NS_QUOTA_EXCEEDED": QuotaExceededError,
    "CX_ERR_NS_RESOURCE_BUDGET_EXCEEDED": QuotaExceededError,
    # Auth (11)
    "CX_ERR_AUTH_EMAIL_ALREADY_EXISTS": AuthEmailAlreadyExistsError,
    "CX_ERR_AUTH_INVALID_CREDENTIALS": AuthInvalidCredentialsError,
    "CX_ERR_AUTH_INVALID_RESET_CODE": AuthInvalidResetCodeError,
    "CX_ERR_AUTH_TOKEN_EXPIRED": AuthTokenExpiredError,
    "CX_ERR_AUTH_BOOTSTRAP_TOKEN_INVALID": AuthBootstrapTokenInvalidError,
    "CX_ERR_AUTH_INVALID_API_KEY": AuthInvalidApiKeyError,
    # Servers through v1.0.0-rc.2 send this code without the prefix.
    "INVALID_API_KEY": AuthInvalidApiKeyError,
    "CX_ERR_AUTH_ADMIN_REQUIRED": AuthAdminRequiredError,
    "CX_ERR_AUTH_TOKEN_VERIFICATION_FAILED": AuthTokenVerificationFailedError,
    "CX_ERR_AUTH_EMAIL_SEND_FAILED": AuthEmailSendFailedError,
    "CX_ERR_AUTH_BCRYPT_TIMEOUT": AuthBcryptTimeoutError,
    "CX_ERR_AUTH_JWT_INIT_FAILED": AuthJwtInitFailedError,
    "CX_ERR_AUTH_CSRF_MISMATCH": CsrfMismatchError,
    # Store (2)
    "CX_ERR_STORE_NOT_FOUND": StoreNotFoundError,
    "CX_ERR_STORE_DB_ERROR": StoreDbError,
    # F14 pgcortrix (1)
    "CX_ERR_F14_INVALID_FILTER": F14InvalidFilterError,
    # Retrieval path (6)
    "CX_ERR_F36_EXPAND_TIMEOUT": F36ExpandQueriesTimeoutError,
    "CX_ERR_F37_CRAG_EVAL_FAILED": F37CragEvaluationFailedError,
    "CX_ERR_F41_DOC_SUMMARY_FAILED": F41DocSummaryFailedError,
    "CX_ERR_F48_TOOL_NOT_FOUND": F48AgentToolNotFoundError,
    "CX_ERR_MEM02_EXTRACTION_FAILED": MEM02ExtractionFailedError,
    "CX_ERR_LLM_CIRCUIT_OPEN": LlmCircuitOpenError,
}
