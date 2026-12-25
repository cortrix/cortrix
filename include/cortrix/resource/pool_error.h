#pragma once
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "cortrix/agent_friendly/error.h"
#include "cortrix/common/status.h"

namespace cortrix::resource {

/// The 4 NS-pool error identities (F05 §3.2 PoolError + §8.1). Each maps to a
/// stable `CX_ERR_NS_*` string + a GEN-Agent category + retryability via the
/// canonical registry below — the exact pattern CatalogErrorCode uses (F12 §8.1
/// is the template, per L1_ALPHA_BRIEFING §2).
///
/// Per CODING_CONVENTIONS §3, Cortrix uses Result<T> + Status only (no
/// Result<T,E>): the spec's `Result<…, PoolError>` is read as Result<T> / Status,
/// and a domain error is carried as cortrix::agent_friendly::AgentFriendlyError,
/// identified by its CX_ERR_* code. So PoolErrorCode is the *enum of identities*
/// and MakePoolError() turns one (plus structured_data) into the boundary error.
///
/// Naming (§8.1 m4): the prefix is `CX_ERR_NS_*`, NOT `CX_ERR_F05_*` — admission
/// control failures are namespace-domain errors shared with F12 / P09, so an
/// Agent never filters Cortrix errors by F-module number. The 3 admission codes
/// reuse the same CX_ERR_NS_* strings F12 already registers (catalog_error.h);
/// they are the same wire identities seen from the F05 side.
///
/// Note POOL_INTERNAL is deliberately absent: F05's own PoolError enum is the 4
/// values below; `CX_ERR_NS_POOL_INTERNAL` is an F12-side mapping fall-through
/// code (F12 §3.1.bis), not an identity F05 itself returns (F05 §8.1 v1.0.2).
enum class PoolErrorCode {
    kNsQuotaExceeded,           ///< NS count > max_namespaces_per_instance
    kNsResourceBudgetExceeded,  ///< would exceed memory_budget_bytes
    kNsLoadFailed,              ///< load failed (startup / admin retry)
    kNsNotFound,                ///< NS not in pool (never created / load failed)
};

/// Count of pool error codes (F05 §3.2 = 4). Compile-time anchor for the
/// API-compatibility regression test (the set must not shrink / be re-ordered).
constexpr int kPoolErrorCodeCount = 4;

/// Canonical, immutable attributes of one pool error code (mirrors
/// catalog::CatalogErrorInfo). retry_after_ms is null unless retryable.
struct PoolErrorInfo {
    const char* cx_code;                      ///< stable "CX_ERR_NS_*" string
    agent_friendly::ErrorCategory category;   ///< quota / transient / ...
    bool retryable;
    std::optional<int> retry_after_ms;
};

/// Canonical attributes for `code`. Total over the enum (never throws / partial).
const PoolErrorInfo& GetPoolErrorInfo(PoolErrorCode code);

/// The "CX_ERR_NS_*" string for `code`.
const char* PoolErrorCodeString(PoolErrorCode code);

/// The structured_data keys a `code`'s error body MUST carry (F05 §8.1 "required keys").
/// SoT for the Agent-friendly contract (GEN-Agent #5); lets call sites + tests
/// verify the body is complete.
const std::vector<std::string>& RequiredStructuredDataKeys(PoolErrorCode code);

/// True iff `structured_data` contains every required key for `code`.
bool HasRequiredStructuredData(PoolErrorCode code,
                               const nlohmann::json& structured_data);

/// Build the Agent-friendly boundary error for `code` (§8.3 response bodies).
/// category / retryable / retry_after_ms come from the registry — call sites
/// supply only structured_data (the §8.1 required keys) and an optional message.
agent_friendly::AgentFriendlyError MakePoolError(
    PoolErrorCode code,
    nlohmann::json structured_data = nlohmann::json::object(),
    const std::string& message = "");

/// Coarse PoolErrorCode → StatusCode mapping (exposed for tests / boundary code).
/// quota → kPermissionDenied (closest coarse code; rich category=quota is kept
/// via the CX_ERR_ token); load-failed (transient) → kUnavailable; not-found →
/// kNotFound. Matches catalog_error.cpp's mapping for the shared CX_ERR_NS_* codes.
StatusCode PoolErrorToStatusCode(PoolErrorCode code);

/// Bridge a pool error to a plain Status for the Result<T>/Status surface
/// (F-FREEZE-1). The message is prefixed with the CX_ERR_NS_* token
/// ("CX_ERR_NS_X: detail") so the exact identity is recoverable at the API/SDK
/// boundary, which re-inflates the full Agent-friendly body via MakePoolError().
Status PoolStatus(PoolErrorCode code, const std::string& detail = "");

/// CX_ERR_NS_QUOTA_EXCEEDED Status for a create rejected by the namespace-count
/// gate. The message names the limit and the current count, says what to do next,
/// and ends with a machine-readable "(current_count=N, limit=M)" suffix that
/// PoolStructuredDataFromStatus() reads back at the HTTP boundary.
Status PoolNsQuotaStatus(size_t current_count, size_t limit);

/// CX_ERR_NS_RESOURCE_BUDGET_EXCEEDED Status for a create rejected by the memory
/// budget gate (all sizes in bytes). The suffix is
/// "(budget_used=A, budget_limit=B, estimated_size=C)".
Status PoolBudgetStatus(size_t budget_used, size_t budget_limit, size_t estimated_size);

/// Rebuild the structured_data object for a Status produced by PoolNsQuotaStatus()
/// or PoolBudgetStatus(), with `namespace_id` added. Returns nullopt for any other
/// Status (or one whose suffix cannot be read), so callers keep their own default.
std::optional<nlohmann::json> PoolStructuredDataFromStatus(const Status& status,
                                                           const std::string& namespace_id);

}  // namespace cortrix::resource
