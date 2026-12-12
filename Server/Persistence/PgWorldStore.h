#pragma once
// PostgreSQL backend of IWorldStore (owner: Claude lane). Same contract as the SQLite WorldStore:
// - region row locked with SELECT ... FOR UPDATE for every write (serializes writers across processes/PCs),
// - DB clock = clock_timestamp() (milliseconds), re-read at the end of each write for the final fence,
// - shared validation + canonical fingerprints from WorldStoreCommon.h.
// One instance = one connection = one thread.
#include "IWorldStore.h"
#include "PgConn.h"

#include <functional>
#include <memory>
#include <string>

namespace mmo::store {

class PgWorldStore final : public IWorldStore {
public:
    // conninfo without password (libpq takes it from PGPASSWORD / PGPASSFILE). Applies the PG schema if needed.
    static std::unique_ptr<PgWorldStore> Open(const std::string& conninfo, std::string& error);
    // v15 phase 3 C2: wraps a connection returned by store::OpenCappedPg (must carry the cap fence; else nullptr).
    // No schema work. Not wired into any server yet.
    static std::unique_ptr<PgWorldStore> AdoptCapped(std::unique_ptr<pg::Conn> c);

    WResult<Lease> Acquire(const RegionKey& r, const NodeIdentity& who, uint32_t ttlMs) override;
    WResult<Lease> Renew(const Fence& f, uint32_t ttlMs) override;
    WResult<persist::Unit> Release(const Fence& f) override;
    WResult<uint64_t> Append(const Fence& f, const RequestId& request, uint64_t expectedSeq, std::vector<Event> events,
                             const std::vector<EntityState>& upserts) override;
    WResult<KillOutcome> CommitKill(const Fence& f, uint64_t expectedSeq, const KillRequest& k) override;
    WResult<PickupOutcome> CommitPickup(const Fence& f, uint64_t expectedSeq, const PickupRequest& p) override;
    WResult<uint64_t> ExpireGroundItems(const Fence& f, const RequestId& request, uint64_t expectedSeq,
                                        const std::vector<ItemKey>& items) override;  // same contract as WorldStore
    WResult<uint32_t> CheckpointMonsterHp(const Fence& f, const std::vector<MonsterHp>& batch) override;  // as WorldStore
    WResult<RegionSnapshot> LoadRegion(const RegionKey& r) override;
    WResult<std::vector<Event>> ReadEvents(const RegionKey& r, uint64_t afterSeq, uint32_t max) override;
    WResult<RegionHead> ReadRegionHead(const RegionKey& r) override;

    pg::Conn& Connection() { return *conn_; }  // tests / unified backend only
    // Distributed enforcement (default OFF). When ON, Acquire/Renew first lock the caller's registry_nodes row
    // FOR SHARE (held to commit; lock order registry_nodes -> world_regions) and require active boot == caller boot,
    // policy enabled, role Map; otherwise NotOwner.
    void SetRequireRegistration(bool on) { requireRegistration_ = on; }
    // FIXTURES ONLY (never set by StoreFactory / the live server): see WorldStore::AllowUnfencedActorsForTests.
    void AllowUnfencedActorsForTests(bool on) { allowUnfencedActors_ = on; }
    // FIXTURES ONLY: see WorldStore::SetLootClockForTests (loot-window clock; leases keep the DB clock).
    void SetLootClockForTests(std::function<int64_t()> clock) { lootClock_ = std::move(clock); }

private:
    explicit PgWorldStore(std::unique_ptr<pg::Conn> c) : conn_(std::move(c)) {}
    std::unique_ptr<pg::Conn> conn_;
    bool requireRegistration_ = false;
    bool allowUnfencedActors_ = false;
    std::function<int64_t()> lootClock_;
    int64_t LootNow(int64_t dbNowMs) const { return lootClock_ ? lootClock_() : dbNowMs; }
};

// Production schema (C3f, R-09): ApplyPgSchema creates a fresh schema at this version and accepts exactly it.
constexpr int kPgProductionSchemaVersion = 15;
// Default (production) schema gate. Fresh schema (no mmo_schema_version, or version 0): created up to
// kPgProductionSchemaVersion. Exactly the production version: no change. Anything else is refused by a read-only
// probe BEFORE any lock/DDL/DML: 0 < v < production -> error starting "SchemaUpgradeRequired" (run
// `MMOGameServer --upgrade-schema postgres:<conninfo> --confirm-pg-backup-taken`); v > production -> refused.
bool ApplyPgSchema(pg::Conn& c, std::string& error);
// Explicit operator upgrade (C3f): requires confirmedBackup, which is ONLY the operator's own statement
// (--confirm-pg-backup-taken) that a PostgreSQL backup exists; this code verifies no backup and no restore. Applies
// ApplyPgSchemaUpTo(kPgProductionSchemaVersion) under the schema advisory lock. fromVersion = the version before.
// Schema gate only: NOT the ownership gate (C3d / C4 remain open).
bool UpgradePgSchemaExplicit(pg::Conn& c, bool confirmedBackup, int& fromVersion, std::string& error);
// Tests only: applies migrations up to `target` (upgrade tests build an old schema first). Same locking.
bool ApplyPgSchemaUpTo(pg::Conn& c, int target, std::string& error);
// v15 phase 3 C2 (R3 §2.3, R3.1 T1): ONE migration step from -> from+1 (same SQL as ApplyPgSchemaUpTo) inside the
// CALLER's transaction. Requires !c.Idle(); never BEGINs, COMMITs, rolls back or resets. The version bump is
// `WHERE version = from` and must affect exactly one row.
bool ApplyPgMigrationStepInTx(pg::Conn& c, int from, std::string& error);
int PgLatestSchemaVersion();

} // namespace mmo::store
