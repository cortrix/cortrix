#pragma once
#include <string>
#include <utility>

#include "cortrix/catalog/schema_provider.h"

namespace cortrix::store {

/// F09's schema-migration contribution (F09 §4.4). [D3.5-B] F09 owns the per-Unit
/// FRAMEWORK schema (documents / blocks / blocks_fts + indices + triggers): its
/// 0 → 2 migration creates them from kPerUnitFrameworkDdl (the single DDL SoT,
/// also reused by CortrixStoreSqlite::Open's standalone owns-db path). Runs via
/// SchemaMigrator::MigrateUnit at F05 LoadOneNamespace (ARCH §1.3.bis.3 unified
/// schema governance). Version 2 switches blocks_fts to the cortrix_cjk tokenizer;
/// 1 → 2 rebuilds the index from the blocks table.
///
/// Implements the frozen cortrix::catalog::ISchemaProvider (D2-pre-5). Migrate
/// returns Status (F-FREEZE-1: no Result<void>) — the §4.4 sketch's Result<void>
/// is reconciled to the frozen interface signature.
class F09SchemaProvider : public cortrix::catalog::ISchemaProvider {
public:
    F09SchemaProvider() = default;
    /// `store_label` names the store in the log lines of the 1 -> 2 rebuild; the
    /// namespace pool passes the namespace id. Without it the lines carry the
    /// database file name.
    explicit F09SchemaProvider(std::string store_label)
        : store_label_(std::move(store_label)) {}

    std::string FeatureName() const override { return "F09"; }
    int CurrentVersion() const override { return 2; }

    /// 0 → 2: create the per-Unit framework schema from kPerUnitFrameworkDdl.
    /// 1 → 2: drop blocks_fts, create it again from kBlocksFtsDdl and rebuild it
    /// from blocks; nothing else in the schema is touched. Any other (from, to) is
    /// a version mismatch.
    ///
    /// The step is one-way: a binary without the cortrix_cjk tokenizer cannot
    /// query or write a v2 store.
    ///
    /// The rebuild runs before the namespace is served and its time grows with the
    /// store, so it logs one info line when it starts and one when it ends (store,
    /// passage count, duration).
    Status Migrate(sqlite3* db, int from_ver, int to_ver) override;

private:
    std::string store_label_;
};

}  // namespace cortrix::store
