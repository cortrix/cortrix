#include "cortrix/resource/pool_error.h"

#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>

namespace cortrix::resource {

using agent_friendly::AgentFriendlyError;
using agent_friendly::ErrorCategory;

namespace {

// One canonical row per code. Function-local statics → stable references. The
// switches below are intentionally exhaustive: -Wswitch turns "added a code
// without a row" into a build failure, so the registry can't drift from the enum.
//
// The 3 admission codes reuse the same CX_ERR_NS_* strings + attributes that
// catalog_error.cpp registers (shared NS semantic domain, §8.1 m4) — they are
// the same wire identities, seen from the F05 side.
constexpr PoolErrorInfo kNsQuotaExceeded     {"CX_ERR_NS_QUOTA_EXCEEDED",           ErrorCategory::kQuota,     false, std::nullopt};
constexpr PoolErrorInfo kNsResourceBudget    {"CX_ERR_NS_RESOURCE_BUDGET_EXCEEDED", ErrorCategory::kQuota,     false, std::nullopt};
constexpr PoolErrorInfo kNsLoadFailed        {"CX_ERR_NS_LOAD_FAILED",              ErrorCategory::kTransient, true,  1000};
constexpr PoolErrorInfo kNsNotFound          {"CX_ERR_NS_NOT_FOUND",                ErrorCategory::kPermanent, false, std::nullopt};

}  // namespace

const PoolErrorInfo& GetPoolErrorInfo(PoolErrorCode code) {
    switch (code) {
        case PoolErrorCode::kNsQuotaExceeded:          return kNsQuotaExceeded;
        case PoolErrorCode::kNsResourceBudgetExceeded: return kNsResourceBudget;
        case PoolErrorCode::kNsLoadFailed:             return kNsLoadFailed;
        case PoolErrorCode::kNsNotFound:               return kNsNotFound;
    }
    return kNsLoadFailed;  // unreachable for a valid enum; keeps the fn total
}

const char* PoolErrorCodeString(PoolErrorCode code) {
    return GetPoolErrorInfo(code).cx_code;
}

const std::vector<std::string>& RequiredStructuredDataKeys(PoolErrorCode code) {
    // F05 §8.1 "structured_data required keys" column, 1:1.
    static const std::vector<std::string> kQuota{"current_count", "limit", "namespace_id"};
    static const std::vector<std::string> kBudget{"budget_used", "budget_limit",
                                                  "estimated_size", "namespace_id"};
    static const std::vector<std::string> kLoad{"namespace_id", "load_step", "error_detail"};
    static const std::vector<std::string> kNotFound{"namespace_id"};

    switch (code) {
        case PoolErrorCode::kNsQuotaExceeded:          return kQuota;
        case PoolErrorCode::kNsResourceBudgetExceeded: return kBudget;
        case PoolErrorCode::kNsLoadFailed:             return kLoad;
        case PoolErrorCode::kNsNotFound:               return kNotFound;
    }
    return kNotFound;  // unreachable for a valid enum
}

bool HasRequiredStructuredData(PoolErrorCode code,
                               const nlohmann::json& structured_data) {
    if (!structured_data.is_object()) {
        return RequiredStructuredDataKeys(code).empty();
    }
    for (const std::string& key : RequiredStructuredDataKeys(code)) {
        if (!structured_data.contains(key)) return false;
    }
    return true;
}

AgentFriendlyError MakePoolError(PoolErrorCode code,
                                 nlohmann::json structured_data,
                                 const std::string& message) {
    const PoolErrorInfo& info = GetPoolErrorInfo(code);
    AgentFriendlyError err;
    err.code = info.cx_code;
    err.message = message.empty() ? info.cx_code : message;
    err.retryable = info.retryable;
    err.category = info.category;
    err.retry_after_ms = info.retry_after_ms;
    err.structured_data = std::move(structured_data);
    return err;
}

StatusCode PoolErrorToStatusCode(PoolErrorCode code) {
    switch (code) {
        // quota → kPermissionDenied (no coarser-grained quota StatusCode exists; the
        // true category=quota and HTTP 429 are restored from the CX_ERR_ token at the
        // HTTP boundary, see WriteJsonErrorWithData). Matches the catalog_error.cpp
        // mapping for the same shared CX_ERR_NS_* codes.
        case PoolErrorCode::kNsQuotaExceeded:
        case PoolErrorCode::kNsResourceBudgetExceeded:
            return StatusCode::kPermissionDenied;
        // transient / retryable → kUnavailable.
        case PoolErrorCode::kNsLoadFailed:
            return StatusCode::kUnavailable;
        // not found → kNotFound.
        case PoolErrorCode::kNsNotFound:
            return StatusCode::kNotFound;
    }
    return StatusCode::kInternal;  // unreachable for a valid enum
}

Status PoolStatus(PoolErrorCode code, const std::string& detail) {
    const char* cx = PoolErrorCodeString(code);
    std::string msg = detail.empty() ? std::string(cx)
                                     : std::string(cx) + ": " + detail;
    return Status(PoolErrorToStatusCode(code), std::move(msg));
}

namespace {

// Reads the unsigned integer that follows "<key>=" in `msg`. False if the key is
// missing or not followed by a digit.
bool ParseKeyedUint(const std::string& msg, const std::string& key, uint64_t* out) {
    const std::string needle = key + "=";
    const size_t pos = msg.rfind(needle);
    if (pos == std::string::npos) return false;
    const char* begin = msg.c_str() + pos + needle.size();
    if (*begin < '0' || *begin > '9') return false;
    *out = std::strtoull(begin, nullptr, 10);
    return true;
}

}  // namespace

Status PoolNsQuotaStatus(size_t current_count, size_t limit) {
    return PoolStatus(
        PoolErrorCode::kNsQuotaExceeded,
        "This instance allows at most " + std::to_string(limit) +
            " namespaces and currently has " + std::to_string(current_count) +
            ". Delete a namespace you no longer need, or ask an administrator to raise "
            "namespace.max_namespaces_per_instance, then retry. (current_count=" +
            std::to_string(current_count) + ", limit=" + std::to_string(limit) + ")");
}

Status PoolBudgetStatus(size_t budget_used, size_t budget_limit, size_t estimated_size) {
    return PoolStatus(
        PoolErrorCode::kNsResourceBudgetExceeded,
        "The memory budget is " + std::to_string(budget_limit) + " bytes, " +
            std::to_string(budget_used) + " bytes are in use, and this namespace is estimated at " +
            std::to_string(estimated_size) +
            " bytes. Delete namespaces you no longer need to free memory, then retry. "
            "(budget_used=" + std::to_string(budget_used) +
            ", budget_limit=" + std::to_string(budget_limit) +
            ", estimated_size=" + std::to_string(estimated_size) + ")");
}

std::optional<nlohmann::json> PoolStructuredDataFromStatus(const Status& status,
                                                           const std::string& namespace_id) {
    const std::string& msg = status.message();
    const std::string quota_token = PoolErrorCodeString(PoolErrorCode::kNsQuotaExceeded);
    const std::string budget_token = PoolErrorCodeString(PoolErrorCode::kNsResourceBudgetExceeded);
    uint64_t a = 0, b = 0, c = 0;
    if (msg.rfind(quota_token + ":", 0) == 0) {
        if (!ParseKeyedUint(msg, "current_count", &a) || !ParseKeyedUint(msg, "limit", &b)) {
            return std::nullopt;
        }
        return nlohmann::json{{"current_count", a}, {"limit", b}, {"namespace_id", namespace_id}};
    }
    if (msg.rfind(budget_token + ":", 0) == 0) {
        if (!ParseKeyedUint(msg, "budget_used", &a) || !ParseKeyedUint(msg, "budget_limit", &b) ||
            !ParseKeyedUint(msg, "estimated_size", &c)) {
            return std::nullopt;
        }
        return nlohmann::json{{"budget_used", a},
                              {"budget_limit", b},
                              {"estimated_size", c},
                              {"namespace_id", namespace_id}};
    }
    return std::nullopt;
}

}  // namespace cortrix::resource
