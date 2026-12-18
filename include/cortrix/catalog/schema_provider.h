#pragma once
#include <optional>
#include <string>
#include <vector>

#include "cortrix/common/status.h"

// Forward declaration of the SQLite handle; the full <sqlite3.h> is pulled in by
// the .cpp and by providers that emit DDL. Keeps this widely-included shared
// header dependency-light.
typedef struct sqlite3 sqlite3;

namespace cortrix::catalog {

/// A Feature's schema contribution (scaffolding D2-pre-5, interface SoT =
/// F12 §3.7). Each Feature (F12 / F06 / F09 / F25 / F03 / F21 / F38 / F41 /
/// MEM01) implements one and registers it with the SchemaMigrator.
class ISchemaProvider {
public:
    virtual ~ISchemaProvider() = default;

    /// Stable Feature identifier (key in the schema_version table).
    virtual std::string FeatureName() const = 0;

    /// Target schema version this build expects.
    virtual int CurrentVersion() const = 0;

    /// Apply the migration steps to move `db` from `from_ver` to `to_ver`.
    /// Runs inside the migrator's transaction; return an error Status to abort
    /// and roll back the whole batch. (Note: void-fallible → Status, not
    /// Result<void>, per CODING_CONVENTIONS §3.)
    virtual Status Migrate(sqlite3* db, int from_ver, int to_ver) = 0;
};

/// Operator guidance attached to every CX_ERR_SCHEMA_VERSION_MISMATCH raised
/// by the downgrade guard (Status message and structured_data.action_required).
inline constexpr char kSchemaVersionMismatchAction[] =
    "Use a binary at least as new as the data, or restore the data directory "
    "from a backup taken before the upgrade.";

/// Machine-readable values of a CX_ERR_SCHEMA_VERSION_MISMATCH raised by the
/// downgrade guard. Field names match the structured_data keys of that code.
struct SchemaVersionMismatchInfo {
    std::string feature_name;
    int expected_version = 0;  ///< highest version this binary supports
    int current_version = 0;   ///< version recorded in the data
};

/// Central schema-migration orchestrator (scaffolding D2-pre-5). Registers
/// providers, tracks per-Feature versions in a `schema_version` table, and runs
/// outstanding migrations in registration (dependency-topological) order inside
/// a single transaction — all-or-nothing.
///
/// Downgrade guard: before any migration runs, every registered provider is
/// checked. If the database records a version for a feature that is higher than
/// the provider's CurrentVersion() (the data was written by a newer binary), the
/// run fails with CX_ERR_SCHEMA_VERSION_MISMATCH and the database is left
/// untouched: no provider is migrated, not even one that needs an upgrade.
class SchemaMigrator {
public:
    SchemaMigrator() = default;

    /// Register a provider. Order is the migration order; F12 registers in the
    /// ARCH §1.3.bis.3 topological order (F12→F06→F09→F25→F03→F21→F38→F41→MEM01).
    void Register(ISchemaProvider* provider);

    /// Migrate the catalog database (catalog.db). Atomic across all providers.
    Status MigrateCatalog(sqlite3* db);

    /// Migrate a per-Unit database. Same engine, applied to the Unit's db.
    Status MigrateUnit(sqlite3* db, const std::string& unit_id);

    /// Current persisted version of `feature` in `db` (0 if never migrated).
    int CurrentVersion(sqlite3* db, const std::string& feature) const;

    /// Set when the last MigrateCatalog / MigrateUnit run was refused by the
    /// downgrade guard (first offending feature in registration order); empty
    /// otherwise. Reset at the start of every run.
    const std::optional<SchemaVersionMismatchInfo>& LastVersionMismatch() const {
        return last_version_mismatch_;
    }

private:
    Status RunProviders(sqlite3* db);

    std::vector<ISchemaProvider*> providers_;
    std::optional<SchemaVersionMismatchInfo> last_version_mismatch_;
};

}  // namespace cortrix::catalog
