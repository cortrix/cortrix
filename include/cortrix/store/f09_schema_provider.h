#pragma once
#include <string>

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
    std::string FeatureName() const override { return "F09"; }
    int CurrentVersion() const override { return 2; }

    /// 0 → 2: create the per-Unit framework schema from kPerUnitFrameworkDdl.
    /// 1 → 2: drop blocks_fts, create it again from kBlocksFtsDdl and rebuild it
    /// from blocks; nothing else in the schema is touched. Any other (from, to) is
    /// a version mismatch.
    ///
    /// The step is one-way: a binary without the cortrix_cjk tokenizer cannot
    /// query or write a v2 store.
    Status Migrate(sqlite3* db, int from_ver, int to_ver) override;
};

}  // namespace cortrix::store
