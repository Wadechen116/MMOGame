#pragma once
// Authoritative shared-world store (owner: Claude lane). Contract: docs/design/service-contract.md.
//
// One logical world; each region has exactly one writer at a time, identified by (node, boot, epoch) and holding a
// lease whose expiry is judged by the DATABASE clock. Every authoritative write runs in ONE transaction that
// re-checks the lease (owner, boot, epoch, not expired) and the region's committed event sequence, so a stale or
// partitioned owner can never commit, even if its own lease check passed a moment earlier.
//
// Backends: SQLite (this file's implementation; single host, dev/tests; NOT multi-PC HA) and PostgreSQL (same
// semantics, next step). Callers must treat RetryLater/Io as "outcome unknown" and retry with the same RequestId.
#include "ExperienceProfile.h"
#include "../../Shared/ExperienceProgressionRules.h"
#include "IWorldStore.h"

#include <memory>
#include <optional>
#include <string>

#include <functional>

namespace mmo::store {

// Schema16 E3: the read-only Exp16 open validation of a SQLite handle (shared by WorldStore::Open(Exp16) and
// persist::SqliteGameStore::OpenProfile(Exp16)): the handle must come from OpenCapped(DbMode::V16), be idle, and hold
// schema 16, the exact approved mmo_exp_profile row, the canonical v16 contract (tables / triggers / CHECKs) and only
// characters on curve 16. Runs in one read transaction that is rolled back; writes nothing. false + error on refusal.
bool ValidateExp16Handle(persist::Database& db, std::string& error);
// Schema17 party award (lane D2): the read-only v17 validation of WorldStore::OpenParty17, shared with
// SqliteGameStore::OpenParty17 and the ready-proof opener (one definition). The handle must come from
// OpenCapped(DbMode::V17); schema exactly 17 + the v16 contract + the mmo_party17 marker + the party17 contract.
bool ValidateParty17Handle(persist::Database& db, std::string& error);

class WorldStore final : public IWorldStore {
public:
    // Uses db's connection (one store per connection; one thread). db must outlive the store.
    // TESTS ONLY (R-07 L2): Legacy store on any handle, capped or not. Production: OpenCapped / Open.
    WorldStore(persist::Database& db, persist::RawHandleForTest) : db_(db) {}
    // Schema16: explicit profile, chosen once. Legacy: the handle's schema must be <= 15 (a v16 file is refused) and
    // (R-07 L2) the handle must be capped and not ownership-lost.
    // Exp16: the handle must come from OpenCapped(DbMode::V16) and pass the read-only validation (schema 16, the exact
    // approved mmo_exp_profile row, and the canonical v16 definitions of mmo_exp_profile / mmo_exp16_migration /
    // world_kills / characters incl. their triggers and CHECKs). Any mismatch: nullptr + error, nothing written.
    static std::unique_ptr<WorldStore> Open(persist::Database& db, ExperienceProfile profile, std::string& error);
    // R-07 L1 (S7): the strict opener for capped deployments: refuses (nullptr + error) unless db.IsCapped() &&
    // !db.OwnershipLost(), then applies exactly Open(db, profile). R-07 L2: the default Legacy factory path opens
    // through OpenCappedAcquire(Legacy15) + OpenCapped; only the RawHandleForTest constructor takes a raw handle.
    static std::unique_ptr<WorldStore> OpenCapped(persist::Database& db, ExperienceProfile profile, std::string& error);
    ExperienceProfile Profile() const { return profile_; }
    // Schema17 (party award): Exp16 profile on a handle from OpenCapped(DbMode::V17) that passes the read-only v17
    // validation (everything Open(Exp16) checks except the version, which must be exactly 17, plus the mmo_party17
    // marker and the canonical party17 contract). Open(Exp16) itself still requires exactly 16 (unchanged).
    static std::unique_ptr<WorldStore> OpenParty17(persist::Database& db, std::string& error);
    bool Party17() const { return party17_; }
    // FIXTURES ONLY: observes CommitKillParty16's participant lock order ('c' characters row, 'l' character_leases row).
    void SetLockTraceForTests(std::function<void(char, int64_t)> f) { lockTrace_ = std::move(f); }

    // Distributed enforcement (default OFF = standalone fixture). When ON, Acquire/Renew first require, inside the
    // same transaction, that the caller's boot is the ACTIVE registration of an enabled Map node in registry_nodes /
    // registry_node_policy (schema v4); otherwise NotOwner. A retired boot can therefore never (re)gain a lease.
    void SetRequireRegistration(bool on) { requireRegistration_ = on; }
    // FIXTURES ONLY (never set by StoreFactory / the live server): CommitKill/CommitPickup accept an all-zero
    // ActorFence (no character-lease / data_version check). Default OFF: a missing actor fence is InvalidInput.
    void AllowUnfencedActorsForTests(bool on) { allowUnfencedActors_ = on; }
    // FIXTURES ONLY (never set by StoreFactory / the live server): replaces the DB clock for the loot windows (the
    // `created` stamp of CommitKill and the `now` of the CommitPickup loot decision) so tests can hit exact
    // millisecond boundaries. Lease fences keep using the DB clock. Empty function = DB clock (default).
    void SetLootClockForTests(std::function<int64_t()> clock) { lootClock_ = std::move(clock); }

    // Grants the lease if the region is unowned or the previous lease expired (by DB clock): epoch + 1,
    // committed sequence carried over. Same node+boot re-acquire of a valid lease returns it unchanged.
    WResult<Lease> Acquire(const RegionKey& r, const NodeIdentity& who, uint32_t ttlMs) override;
    // Extends a still-valid lease. An expired lease is never revived: the caller must stop and re-Acquire.
    WResult<Lease> Renew(const Fence& f, uint32_t ttlMs) override;
    // Ends the lease now (graceful handoff/drain). Epoch is kept; the next owner gets epoch + 1.
    WResult<persist::Unit> Release(const Fence& f) override;

    // Appends events + entity upserts atomically. expectedSeq must equal the committed sequence.
    // Entity upserts must not regress (generation, version). Returns the new committed sequence.
    // Same RequestId again -> returns the sequence it committed (safe retry after an unknown outcome).
    WResult<uint64_t> Append(const Fence& f, const RequestId& request, uint64_t expectedSeq, std::vector<Event> events,
                             const std::vector<EntityState>& upserts) override;
    // Monster death: unique per (world, entity, generation); marks the entity dead, grants exp/gold to the killer,
    // stores the drops (with their x,y), appends the event, all in one transaction. Same RequestId again -> replayed outcome.
    WResult<KillOutcome> CommitKill(const Fence& f, uint64_t expectedSeq, const KillRequest& k) override;
    // Loot windows (schema v13, KillRequest::lootEligible): each drop gets loot_owner = killer, the eligible set and
    // the absolute deadlines created + lootOwnerMs / + lootPublicMs, created = the DB clock read by this transaction.
    // Pickup: CAS on the ground item + inventory grant + request log + event in one transaction. The loot window
    // (LootAllows, IWorldStore.h) is decided against the DB clock of the same transaction before any write and
    // repeated in the CAS predicate: refused -> NotLootEligible, nothing written, the item stays.
    // Both: the ActorFence (IWorldStore.h) is checked after the characters row is read (lease row with a fresh DB
    // clock + data_version precondition) and the lease again right before COMMIT; ActorNotOwner / ActorLeaseExpired /
    // ActorVersionMismatch leave the DB unchanged. Outcomes carry the character's data_version after the grant.
    // A ground item whose count exceeds the shared stack bound (RepoRules kMaxItemStack) is never granted.
    WResult<PickupOutcome> CommitPickup(const Fence& f, uint64_t expectedSeq, const PickupRequest& p) override;

    // Ground item despawn (lifetime over). items: 1..4096 distinct (entityId, generation) keys, order irrelevant
    // (canonicalized: sorted). In ONE transaction: every item must exist (else NotFound) and lie in the fenced
    // region (else NotOwner); an untaken item gets taken_by = kTakenByExpired (tombstone: CommitPickup answers
    // AlreadyTaken, LoadRegion omits it, nothing ever revives it); an item already taken or already expired is a
    // no-op recorded in the event. Exactly one kEventExpire event is appended (even if every item was a no-op) and
    // the new committed sequence is returned. Same RequestId + same item set again -> the original sequence
    // (expectedSeq is not part of the fingerprint, like CommitKill); same id with another set -> Conflict.
    WResult<uint64_t> ExpireGroundItems(const Fence& f, const RequestId& request, uint64_t expectedSeq,
                                        const std::vector<ItemKey>& items) override;
    // Durable monster HP (schema v8), checkpointed in batches, never per hit. batch: ValidateHpBatch (1..1024 distinct
    // entities, hp >= 1). In ONE transaction under the region lease (owner, boot, epoch, unexpired; the committed
    // sequence is NOT required and NOT advanced, no event, no RequestId: a checkpoint is idempotent last-writer
    // state): each row is updated only if it is an ALIVE monster (kind 2) of the fenced region whose generation
    // equals the entry's; anything else (older/newer life, dead, other region, unknown id) is skipped silently, so a
    // checkpoint never resurrects or alters a killed/respawned monster (CommitKill stays the authority for death).
    // The entity's version/state are untouched. The fence is re-checked with a fresh DB clock right before COMMIT
    // (ExpiredLease -> nothing written). Returns the number of rows updated.
    // Schema v11: every entry also carries the monster position (x/y finite, |v| <= kMaxCoord, else the whole batch
    // is InvalidInput), written with the HP into cx/cy under the same rules; LoadRegion reports it as
    // checkpointX/Y (hasCheckpointPos) only together with a valid checkpointHp of the same life.
    WResult<uint32_t> CheckpointMonsterHp(const Fence& f, const std::vector<MonsterHp>& batch) override;
    // Schema17 party kill (IWorldStore.h KillPartyRequest). Unsupported unless opened by OpenParty17, and for Durable.
    // One BEGIN IMMEDIATE transaction: replay lookup by the ORIGINAL RequestId (Replayed / Conflict, never re-keyed) ->
    // region fence -> entity -> every participant's characters row (ascending CharId) -> every participant's lease
    // (same order) -> per-participant data_version / level / lease checks (any refusal: FenceFailed, all rolled back)
    // -> receipts + one UPDATE per character -> drops / event / request -> region fence and every participant lease
    // re-checked with a fresh DB clock -> COMMIT.
    WResult<KillPartyOutcome> CommitKillParty16(const Fence& f, uint64_t expectedSeq, const KillPartyRequest& p) override;
    WResult<RegionSnapshot> LoadRegion(const RegionKey& r) override;
    WResult<std::vector<Event>> ReadEvents(const RegionKey& r, uint64_t afterSeq, uint32_t max) override;
    WResult<RegionHead> ReadRegionHead(const RegionKey& r) override;

private:
    WorldStore(persist::Database& db, ExperienceProfile p);
    WResult<KillOutcome> CommitKill16(const Fence& f, uint64_t expectedSeq, const KillRequest& k);
    persist::Database& db_;
    const ExperienceProfile profile_ = ExperienceProfile::Legacy;
    const std::optional<ExperienceProgressionRules::Curve> curve16_;  // set iff Exp16
    bool requireRegistration_ = false;
    bool allowUnfencedActors_ = false;
    bool party17_ = false;
    std::function<void(char, int64_t)> lockTrace_;
    std::function<int64_t()> lootClock_;
    int64_t LootNow(int64_t dbNowMs) const { return lootClock_ ? lootClock_() : dbNowMs; }
};

} // namespace mmo::store
