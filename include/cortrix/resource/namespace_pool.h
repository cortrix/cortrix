#pragma once
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "cortrix/catalog/i_ns_router.h"
#include "cortrix/catalog/i_unit_router.h"
#include "cortrix/catalog/schema_provider.h"
#include "cortrix/common/result.h"
#include "cortrix/common/status.h"
#include "cortrix/resource/f05_config.h"
#include "cortrix/resource/namespace_resource_bundle.h"
#include "cortrix/resource/pool_error.h"
#include "cortrix/store/iindex_factory.h"
#include "cortrix/store/write_coordinator.h"

namespace cortrix::resource {

// ── Stats / report value types (F05 §3.2) ───────────────────────────────────

/// Rejected-create counters, nested to mirror the admin API JSON 1:1
/// (`rejected_creates_total.{ns_count_exceeded, memory_exceeded}`, §8.2) so the
/// C++ → JSON serialization needs no field-name mapping (§3.2 v1.0.1 m6).
struct RejectedCreatesTotal {
    size_t ns_count_exceeded = 0;
    size_t memory_exceeded = 0;
};

/// A-class fields (topic 6 default-exposed): admin API + Prometheus metric (§9).
struct PoolStats {
    size_t pool_size_current = 0;
    size_t pool_size_max = 0;
    size_t memory_budget_used_bytes = 0;
    size_t memory_budget_limit_bytes = 0;   ///< 0 = budget disabled
    RejectedCreatesTotal rejected_creates_total;
    size_t startup_load_failures = 0;
};

/// One admission rejection, kept in the recent-rejections ring buffer (C class,
/// §3.2 / §8.2 explain endpoint). `reason` is "ns_count_exceeded" or
/// "memory_exceeded" — the enumerable values from RejectedCreatesTotal (§10.1).
struct RejectionEvent {
    int64_t timestamp_ms = 0;
    std::string namespace_id;
    std::string reason;
    size_t budget_used = 0;
    size_t budget_limit = 0;
    size_t estimated_size = 0;
};

/// Why one namespace is not loaded. Recorded by the pool when StartupLoadAll or
/// ReloadNamespace fails for it, and dropped when a later ReloadNamespace or
/// AdmitCreate loads it, or when EvictForDelete removes it.
struct NamespaceLoadFailure {
    std::string namespace_id;
    /// Leading CX_ERR_* token of the failure Status: CX_ERR_NS_LOAD_FAILED, or
    /// CX_ERR_SCHEMA_VERSION_MISMATCH when the namespace's store.db was written
    /// by a newer binary than this one.
    std::string code;
    /// The failure Status message.
    std::string detail;
    /// Set only for CX_ERR_SCHEMA_VERSION_MISMATCH.
    std::optional<cortrix::catalog::SchemaVersionMismatchInfo> schema_mismatch;
};

/// Outcome of StartupLoadAll (F05 §6, S2). total = loaded + failed.
struct StartupReport {
    size_t total_namespaces = 0;
    size_t loaded_successfully = 0;
    size_t failed = 0;
    std::vector<std::string> failed_namespaces;
    /// One record per entry of failed_namespaces, in the same order.
    std::vector<NamespaceLoadFailure> failures;
    int64_t total_duration_ms = 0;
};

/// C-class debug snapshot (topic 6, only `/api/v1/system/pool/explain`, §8.2).
struct ExplainState {
    std::vector<std::string> active_namespaces;
    size_t memory_estimate_bytes = 0;
    std::vector<std::string> startup_failed_namespaces;
    /// Recorded load failures (startup and reload), ordered by namespace_id.
    std::vector<NamespaceLoadFailure> failures;
    std::vector<RejectionEvent> recent_rejections;  ///< most recent N=50
};

/// Factory that constructs a per-NS F25 WriteCoordinator (D3.5 C1 / §9.3). The
/// pool calls it during load with the NS's data_dir + tuning AND the three stores
/// the coordinator's Recover() needs — the pool resolves these in
/// LoadOneNamespaceInner (vector = the Unit's index cast to IVectorStore; metadata
/// + blob = the two narrow recover adapters the pool self-constructs, §9.2). The
/// factory news the WriteCoordinator over them and Init()s it; injecting it (vs
/// newing directly) keeps the pool testable with a stub coordinator. Returns a
/// Result so a construction/Init failure maps to CX_ERR_NS_LOAD_FAILED.
using WriteCoordinatorFactory =
    std::function<Result<std::unique_ptr<cortrix::store::WriteCoordinator>>(
        const std::string& data_dir,
        const cortrix::store::WriteCoordinatorConfig& config,
        cortrix::store::IVectorStore* vector_store,
        cortrix::store::IMetadataStore* metadata_store,
        cortrix::store::IBlobStore* blob_store)>;

// ── INamespacePool (F05 §3.2) ────────────────────────────────────────────────

/// NS resource pool contract (F05 §2.1). Manages per-NS runtime resource bundles
/// (index / WriteCoordinator / store.db) with NS-count + memory-budget admission
/// control. Phase 1: all-hot, no eviction (TD-F05-EVICTION is Phase 2).
///
/// Error model (CODING_CONVENTIONS §3 / F-FREEZE-1): the spec's
/// `Result<…, PoolError>` is read as Result<T> (value path) or plain Status
/// (void path). Every error Status carries a CX_ERR_NS_* token (PoolStatus());
/// the API/SDK boundary re-inflates the Agent-friendly body via MakePoolError().
class INamespacePool {
public:
    virtual ~INamespacePool() = default;

    // —— Create path (admission control) ——
    /// Called by F12.INSRouter.CreateNamespace after the catalog INSERT. Checks
    /// the memory-budget gate (if enabled), then loads the new NS into the pool.
    /// On success the NS is resident and Acquire will hit.
    /// The NS-count limit is not checked here: the router counts the catalog rows
    /// inside the insert transaction and reports a rejection through
    /// RecordNsCountRejection. Errors (as Status w/ CX_ERR_NS_* token):
    /// CX_ERR_NS_RESOURCE_BUDGET_EXCEEDED / CX_ERR_NS_LOAD_FAILED.
    virtual Status AdmitCreate(const std::string& namespace_id,
                               size_t estimated_size_bytes) = 0;

    /// Records a create that the router refused because the namespace count
    /// reached the limit (rejected_creates_total.ns_count_exceeded and the
    /// rejection log). The default does nothing.
    virtual void RecordNsCountRejection(const std::string& namespace_id) { (void)namespace_id; }

    // —— Access path ——
    /// Borrow a resident NS's bundle (Phase 1 always hot → O(1) hit) and take a
    /// reference on it: the returned pointer is owned by the pool and stays valid
    /// until the caller's paired Release(). A concurrent EvictForDelete will not
    /// pull the bundle out from under an outstanding borrow (it defers the erase to
    /// the last Release). Errors: CX_ERR_NS_NOT_FOUND (never created / load failed)
    /// or — when the NS is mid-delete (pending_delete) — CX_ERR_NS_NOT_FOUND as
    /// well (the NS is no longer acquirable). Every Ok() Acquire MUST be matched by
    /// exactly one Release (NamespaceFacade does this via RAII).
    virtual Result<NamespaceResourceBundle*> Acquire(
        const std::string& namespace_id) = 0;

    /// Drop the reference taken by a paired Acquire. If this was the last reference
    /// AND the NS is marked pending_delete (a DeleteNamespace raced an in-flight
    /// borrow), this call reaps the slot — releasing index / WriteCoordinator /
    /// store.db. (Phase 2 extends this seam with full drain/grace, §14
    /// TD-F05-EVICTION.) Calling Release for a non-resident NS is a safe no-op.
    virtual void Release(const std::string& namespace_id) = 0;

    // —— Startup path ——
    /// Eager-load every NS in the catalog at startup, 8 workers concurrent (§6).
    /// Partial failure is reported in the StartupReport (failed_namespaces) rather
    /// than aborting startup; failed NS are retried via ReloadNamespace.
    virtual Result<StartupReport> StartupLoadAll() = 0;

    /// Admin retry of a NS that failed to load (post-startup, §8.3.3). Status
    /// error: CX_ERR_NS_LOAD_FAILED if it still cannot be loaded, or
    /// CX_ERR_SCHEMA_VERSION_MISMATCH when its store.db records a schema version
    /// newer than this binary supports (not retryable with this binary; the
    /// values are available from GetLoadFailure).
    virtual Status ReloadNamespace(const std::string& namespace_id) = 0;

    // —— Unload path ——
    /// Drop a NS's resources from the pool. Called only by F12.DeleteNamespace
    /// (NS soft-delete, §13.1) and by the F12 admission rollback (§5.2) to undo a
    /// pool add when the catalog INSERT fails. Idempotent: absent NS returns Ok.
    /// If the NS still has outstanding Acquire references, the erase is DEFERRED:
    /// the slot is marked pending_delete (blocking new Acquires) and the resources
    /// are released by the last Release rather than here — so an in-flight borrow is
    /// never invalidated mid-request. Returns Ok either way (the delete is durably
    /// recorded in the catalog regardless; pool reclamation just completes when the
    /// last reader leaves).
    virtual Status EvictForDelete(const std::string& namespace_id) = 0;

    // —— State queries ——
    virtual PoolStats GetPoolStats() const = 0;
    virtual ExplainState GetExplainState() const = 0;

    /// The recorded reason `namespace_id` is not loaded, if its last startup
    /// load or reload failed. Default: no record (keeps test doubles source
    /// compatible).
    virtual std::optional<NamespaceLoadFailure> GetLoadFailure(
        const std::string& /*namespace_id*/) const {
        return std::nullopt;
    }
};

// ── DefaultNamespacePool (F05 §3.3) ──────────────────────────────────────────

/// One resident NS slot: the resource bundle plus the minimal Phase-1 lifecycle
/// gate that makes the §13.1 DeleteNamespace → EvictForDelete path safe against an
/// in-flight Acquire. `Acquire` hands out `&bundle` as a borrowed raw pointer that
/// a NamespaceFacade holds across a whole request; an unguarded EvictForDelete
/// erase would invalidate that pointer → UAF. So Acquire ++refcount, Release
/// --refcount (no longer a no-op), and EvictForDelete only erases when refcount==0
/// — otherwise it sets pending_delete and the last Release reaps the slot. Once
/// pending_delete is set, Acquire refuses the NS (it is being torn down), so the
/// count can only fall to zero. This is the minimal refcount gate; the full
/// drain/grace-period machinery is still Phase 2 (§14 TD-F05-EVICTION).
///
/// Concurrency: refcount/pending_delete are atomics so Acquire/Release can touch
/// them under the shared lock; the erase decision in EvictForDelete and the
/// last-Release reap both take the exclusive lock, which excludes every Acquire,
/// so no Acquire can be mid-flight when a slot is removed. Slots are node-stable
/// (`unordered_map` never moves elements), so the address handed out by Acquire
/// stays valid while a reader holds refcount.
struct NamespaceSlot {
    NamespaceResourceBundle bundle;
    std::atomic<int> refcount{0};
    std::atomic<bool> pending_delete{false};

    NamespaceSlot() = default;
    // Non-movable (atomics) — the slot is constructed in place in `bundles_` and
    // only its `bundle` field is move-assigned at load time. unordered_map keeps
    // node addresses stable, so this is exactly what the borrowed-pointer + atomic
    // refcount contract needs.
    NamespaceSlot(const NamespaceSlot&) = delete;
    NamespaceSlot& operator=(const NamespaceSlot&) = delete;
};

/// Phase-1 in-process implementation of INamespacePool. Resources are held in a
/// flat `bundles_` map under a shared_mutex (concurrent Acquire readers; exclusive
/// admit/load/evict writers). No LRU eviction in Phase 1 (topic 4 deleted); the
/// only runtime removal is DeleteNamespace → EvictForDelete, gated by the
/// per-slot refcount above.
class DefaultNamespacePool : public INamespacePool {
public:
    /// @param index_factory        borrowed F01 factory (Open per Unit)
    /// @param write_coord_factory  per-NS F25 coordinator factory (v1.0.2 §3.3)
    /// @param ns_router            borrowed F12 NS router (catalog NS list / lookup)
    /// @param unit_router          borrowed F12 Unit router (active Unit descriptor)
    /// @param config               global F05 config (§4.1; standalone passes it
    ///                             directly — the IGlobalConfig getter is D3.5)
    DefaultNamespacePool(cortrix::store::IIndexFactory* index_factory,
                         WriteCoordinatorFactory write_coord_factory,
                         cortrix::catalog::INSRouter* ns_router,
                         cortrix::catalog::IUnitRouter* unit_router,
                         F05Config config);

    /// Waits for every startup load that timed out and is still running in the
    /// background: those loads use this pool's members and dependencies.
    ~DefaultNamespacePool() override;

    Status AdmitCreate(const std::string& namespace_id,
                       size_t estimated_size_bytes) override;
    void RecordNsCountRejection(const std::string& namespace_id) override;
    Result<NamespaceResourceBundle*> Acquire(const std::string& namespace_id) override;
    void Release(const std::string& namespace_id) override;
    Result<StartupReport> StartupLoadAll() override;
    Status ReloadNamespace(const std::string& namespace_id) override;
    Status EvictForDelete(const std::string& namespace_id) override;
    PoolStats GetPoolStats() const override;
    ExplainState GetExplainState() const override;
    std::optional<NamespaceLoadFailure> GetLoadFailure(
        const std::string& namespace_id) const override;

private:
    // Sum of every resident bundle's memory estimate. Caller holds pool_mutex_.
    size_t CurrentMemoryUsedLocked() const;

    // Snapshot the resident pool under a shared lock and push size +
    // memory_budget_used to the §10.1 ns_pool gauges. Caller must NOT already hold
    // pool_mutex_ (takes a shared lock itself).
    void RefreshPoolGauges() const;

    // Append one rejection to the ring buffer (cap 50), under rejection_log_mutex_.
    void RecordRejection(const std::string& namespace_id, const char* reason,
                         size_t budget_used, size_t budget_limit,
                         size_t estimated_size);

    // Load one NS's resources into a bundle (no pool insert). Used by AdmitCreate,
    // ReloadNamespace, and StartupLoadAll. Returns the built bundle or a
    // CX_ERR_NS_LOAD_FAILED Status. Does not take pool_mutex_.
    // A store.db newer than this binary is the one failure that is not wrapped:
    // the migrator's CX_ERR_SCHEMA_VERSION_MISMATCH Status is returned as is and,
    // when `mismatch` is non-null, its values are written there.
    Result<NamespaceResourceBundle> LoadOneNamespaceInner(
        const std::string& ns_id,
        std::optional<cortrix::catalog::SchemaVersionMismatchInfo>* mismatch = nullptr);

    // Timeout-guarded wrapper around LoadOneNamespaceInner (§6.3 C1 fix). Runs the
    // inner load on a std::async task and waits up to load_timeout_ms_per_ns; a
    // timeout is reported as CX_ERR_NS_LOAD_FAILED without force-killing the
    // future (avoids partial-state corruption — the orphaned task finishes in the
    // background; this NS is simply not admitted and can be ReloadNamespace'd).
    // The orphaned task is counted in background_loads_ until it has finished and
    // its discarded result has been released.
    Result<NamespaceResourceBundle> LoadOneNamespace(
        const std::string& ns_id,
        std::optional<cortrix::catalog::SchemaVersionMismatchInfo>* mismatch = nullptr);

    // Block until no timed-out startup load of `namespace_id` is still running.
    // Two loads of one namespace at once contend for its store.db (the second one
    // fails with "database is locked"), so ReloadNamespace waits here first.
    void WaitForBackgroundLoad(const std::string& namespace_id);

    // Startup loads that timed out and are still running. Shared with the detached
    // waiter of each such load, so the waiter never touches the pool itself: it
    // waits for the load, releases the discarded result, then decrements by_ns.
    struct BackgroundLoads {
        std::mutex mu;
        std::condition_variable cv;
        std::unordered_map<std::string, int> by_ns;  // namespace -> loads running
    };
    std::shared_ptr<BackgroundLoads> background_loads_ =
        std::make_shared<BackgroundLoads>();

    // Record why `namespace_id` failed to load and emit F05_POOL_NS_LOAD_FAILED.
    // Takes pool_mutex_ exclusively; returns the stored record.
    NamespaceLoadFailure RecordLoadFailure(
        const std::string& namespace_id, const Status& status,
        const std::optional<cortrix::catalog::SchemaVersionMismatchInfo>& mismatch);

    mutable std::shared_mutex pool_mutex_;
    // Node-stable so the &slot.bundle pointer Acquire returns survives rehash; the
    // per-slot refcount/pending_delete gate the DeleteNamespace evict (NamespaceSlot).
    std::unordered_map<std::string, NamespaceSlot> bundles_;

    cortrix::store::IIndexFactory* index_factory_;
    WriteCoordinatorFactory write_coord_factory_;
    cortrix::catalog::INSRouter* ns_router_;
    // Held per the F05 §3.3 contract / topic 8 (F12 coordination boundary). The standalone load
    // path resolves the Unit through INSRouter::GetActiveUnit (the L0 catalog
    // contract returns the full UnitDescriptor directly, so a separate
    // IUnitRouter::GetUnit call is unnecessary here); this stays wired for the
    // D3.5 F12-N hook + Phase-2 multi-Unit (TD-F05-MULTI-UNIT) lookups.
    [[maybe_unused]] cortrix::catalog::IUnitRouter* unit_router_;
    F05Config config_;

    // Lock-free counters (A-class stats).
    std::atomic<size_t> rejected_ns_count_{0};
    std::atomic<size_t> rejected_memory_count_{0};
    std::atomic<size_t> startup_load_failures_{0};

    // C-class ring buffer of the most recent 50 rejections.
    static constexpr size_t kMaxRejectionLog = 50;
    mutable std::mutex rejection_log_mutex_;
    std::deque<RejectionEvent> recent_rejections_;

    // Startup-failed NS list (C-class explain), guarded by pool_mutex_.
    std::vector<std::string> startup_failed_namespaces_;

    // Why each not-loaded NS failed (startup or reload), guarded by pool_mutex_.
    std::map<std::string, NamespaceLoadFailure> load_failures_;
};

}  // namespace cortrix::resource
