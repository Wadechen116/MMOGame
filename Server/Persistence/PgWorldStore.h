#pragma once
// PostgreSQL backend of IWorldStore (owner: Claude lane). Same contract as the SQLite WorldStore:
// - region row locked with SELECT ... FOR UPDATE for every write (serializes writers across processes/PCs),
// - DB clock = clock_timestamp() (milliseconds), re-read at the end of each write for the final fence,
// - shared validation + canonical fingerprints from WorldStoreCommon.h.
// One instance = one connection = one thread.
#include "Exp16KillReceipt.h"
#include "Exp16Migration.h"
#include "ExperienceProfile.h"
#include "IWorldStore.h"
#include "PgConn.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace mmo::store {

// Schema16 (Codex 041): the experience profile of a store, chosen ONCE at Open / AdoptCapped, never per request.
//   Legacy : the existing behaviour (schema 15, u32 exp cap); the default everywhere; byte-identical V15 path.
//   Exp16  : requires schema 16 AND the exact approved mmo_exp_profile row (curve 16 = 10*L^3, max level 1000) AND
//            the validated v16 constraints; any mismatch refuses the open before any write. CommitKill then
//            normalizes with curve 16 and writes the world_kills after-values (Exp16KillReceipt.h) in the kill's
//            transaction; every replay returns mustReload = true.
// enum class ExperienceProfile { Legacy, Exp16 } is declared in ExperienceProfile.h (shared with the SQLite WorldStore).

class PgWorldStore final : public IWorldStore {
public:
    // conninfo without password (libpq takes it from PGPASSWORD / PGPASSFILE). Applies the PG schema if needed.
    static std::unique_ptr<PgWorldStore> Open(const std::string& conninfo, std::string& error);
    // v15 phase 3 C2: wraps a connection returned by store::OpenCappedPg (must carry the cap fence; else nullptr).
    // No schema work. Not wired into any server yet.
    static std::unique_ptr<PgWorldStore> AdoptCapped(std::unique_ptr<pg::Conn> c, const pg::CapExpect* expected);
    // Schema16: explicit profile. Legacy == the overloads above. Exp16: Open validates (read-only, no schema work) and
    // refuses on any mismatch (error set, nullptr). AdoptCapped(Exp16) refuses while no capped mode admits schema 16
    // (the fence's maxVersion must cover 16 and the same validation must pass).
    static std::unique_ptr<PgWorldStore> Open(const std::string& conninfo, ExperienceProfile profile, std::string& error);
    static std::unique_ptr<PgWorldStore> AdoptCapped(std::unique_ptr<pg::Conn> c, ExperienceProfile profile, std::string& error, const pg::CapExpect* expected);
    ExperienceProfile Profile() const { return profile_; }
    // Schema17 (party award): Exp16 profile on a schema at EXACTLY 17 that passes ValidatePgParty17Schema (read-only;
    // the v16 checks except the version, plus the mmo_party17 marker and the party17 tables/constraints/triggers).
    // Open(Exp16) still requires exactly 16 and Open(Legacy) exactly 15 (unchanged): a v17 schema is refused there.
    static std::unique_ptr<PgWorldStore> OpenParty17(const std::string& conninfo, std::string& error);
    // Schema17 runtime (party-PG lane): wraps a store::OpenCappedPg(DbMode::V17) connection. The fence must be exactly
    // 17..17, and ValidatePgParty17Schema must pass now and on every reconnect (chained OnConnect). Else nullptr + error.
    static std::unique_ptr<PgWorldStore> AdoptCappedParty17(std::unique_ptr<pg::Conn> c, std::string& error, const pg::CapExpect* expected);
    bool Party17() const { return party17_; }
    // FIXTURES ONLY: observes CommitKillParty16's participant lock order ('c' characters row, 'l' lease row).
    void SetLockTraceForTests(std::function<void(char, int64_t)> f) { lockTrace_ = std::move(f); }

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
    // Schema17 party kill: same contract as WorldStore::CommitKillParty16. Locks: region FOR UPDATE -> entity FOR UPDATE
    // -> all participants' characters rows in ONE `FOR UPDATE ... ORDER BY id` -> all their leases in ONE
    // `FOR UPDATE ... ORDER BY character_id` -> fresh clock; final region + lease re-check with fresh clocks.
    WResult<KillPartyOutcome> CommitKillParty16(const Fence& f, uint64_t expectedSeq, const KillPartyRequest& p) override;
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
    PgWorldStore(std::unique_ptr<pg::Conn> c, ExperienceProfile p)
        : conn_(std::move(c)), profile_(p),
          curve16_(p == ExperienceProfile::Exp16 ? std::optional<ExperienceProgressionRules::Curve>(Exp16Migration::BuildNewCurve())
                                                 : std::nullopt) {}
    WResult<KillOutcome> CommitKill16(const Fence& f, uint64_t expectedSeq, const KillRequest& k);
    std::unique_ptr<pg::Conn> conn_;
    const ExperienceProfile profile_ = ExperienceProfile::Legacy;
    const std::optional<ExperienceProgressionRules::Curve> curve16_;  // set iff Exp16 (immutable after open)
    bool requireRegistration_ = false;
    bool allowUnfencedActors_ = false;
    bool party17_ = false;
    std::function<void(char, int64_t)> lockTrace_;
    std::function<int64_t()> lootClock_;
    int64_t LootNow(int64_t dbNowMs) const { return lootClock_ ? lootClock_() : dbNowMs; }
};

// Production schema (C3f, R-09): ApplyPgSchema creates a fresh schema at this version and accepts exactly it.
constexpr int kPgProductionSchemaVersion = 15;
// Schema16 step C: v16 (EXP16 profile) exists in kPgMigrations but is NOT production. ApplyPgSchema / ApplyPgSchemaUpTo /
// ApplyPgMigrationStepInTx never reach it; only UpgradePgSchemaExplicit(to = 16) in PgExp16Upgrade.h does.
constexpr int kPgExp16SchemaVersion = 16;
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
// Schema16: read-only validation of a schema for the Exp16 profile (version exactly 16, the exact approved
// mmo_exp_profile row, validated v16 constraints, immutability triggers, legacy_v15 without default). Uses the
// connection's own search_path (the same resolution as every store statement). false + error on any mismatch.
bool ValidatePgExp16Schema(pg::Conn& c, std::string& error);
// Same checks inside the caller's open transaction (search_path bound to the target schema); never ends it.
bool ValidatePgExp16SchemaInTx(pg::Conn& c, std::string& error);
// Schema17 (party award): additive, explicit-only (PgParty17Upgrade.h). Never in kPgMigrations / ApplyPgSchema*.
constexpr int kPgParty17SchemaVersion = 17;
bool ValidatePgParty17SchemaInTx(pg::Conn& c, std::string& error);
bool ValidatePgParty17Schema(pg::Conn& c, std::string& error);  // own read-only REPEATABLE READ transaction
namespace detail17 {
bool RunPgParty17DdlInTx(pg::Conn& c, const std::string& schema, std::string& error);  // caller's open transaction
}  // namespace detail17
namespace detail16 {
// Schema16 step C internals (callers: PgExp16Upgrade.cpp only): kPgMigrations[15] / kPgExp16Finalize, every relation
// qualified with `schema`, inside the caller's open transaction.
bool RunPgExp16DdlInTx(pg::Conn& c, const std::string& schema, std::string& error);
bool RunPgExp16FinalizeInTx(pg::Conn& c, const std::string& schema, std::string& error);
}  // namespace detail16

} // namespace mmo::store
