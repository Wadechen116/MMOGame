#pragma once
// WorldAuthority: network-free decisions of the live shared-world authority (owner: Claude lane).
//
// Model (single process per region; region = the whole map for now):
//   - The game process that holds the region lease (WorldService) is the ONLY writer of its monsters and ground
//     items. HP/position/AI stay in memory (single writer); life-cycle facts go to the DB first:
//       spawn / respawn  -> WorldStore::Append (entity upsert; respawn = same entity id, generation + 1)
//       kill             -> WorldStore::CommitKill (once per entity+generation; reward + drops atomic)
//       pickup           -> WorldStore::CommitPickup (CAS on the ground item + inventory insert, atomic)
//     Nothing is granted in memory before the DB answered Ok.
//   - Entity ids are globally stable and never reused:
//       monster  = (mapId << 32) | wireId           (wireId = spawn-table index + 1, the id clients see)
//       drop     = bit63 | mapId<<47 | monsterWire<<30 | generation<<4 | dropIndex
//     A drop id is derived from the (monster, generation) whose kill created it. CommitKill commits at most once
//     per (monster, generation) and generations only grow, so a drop id can never be reused, across restarts too,
//     without any DB counter. It is known before the commit, so an unknown (Io) outcome can be resolved by reading
//     the region back.
//       despawn          -> WorldStore::ExpireGroundItems (tombstone; batched per tick by ExpiryBatcher)
//   - Outcome classes for every world write: Committed (Ok), Refused (definitive, nothing written), Unknown (Io:
//     the DB decides; resolved by LoadRegion + an authoritative character reload), LeaseLost (fail-stop).
#include "IWorldStore.h"

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mmo::core::world {

constexpr uint64_t kWorldId = 1;
constexpr uint64_t kRegionId = 1;               // whole map = one region (for now)
constexpr uint32_t kRegionLeaseTtlMs = 10000;
constexpr uint32_t kRegionRenewMs = 3000;
constexpr uint32_t kRegionSafetyMarginMs = 3000; // fail-stop this long before the DB-clock expiry
constexpr uint32_t kMonsterKind = 2;             // core::EntityKind monster
constexpr uint32_t kEventSpawn = 10, kEventRespawn = 11;  // Append event types (kill=1, pickup=2 are store-defined)
constexpr uint32_t kMaxMapId = 0xffff;
constexpr uint32_t kMaxMonsterWire = (1u << 17) - 1;      // drop id field width
constexpr uint64_t kMaxDropGeneration = (1ull << 26) - 1;
constexpr uint32_t kMaxDropsPerKill = 16;

store::RegionKey RegionOf(uint32_t mapId);
uint64_t MonsterEntityId(uint32_t mapId, uint32_t wireId);
// False if the id is not a monster of this map.
bool MonsterWireOf(uint32_t mapId, uint64_t entityId, uint32_t& wireId);
// False if a field does not fit (then the kill drops nothing).
bool DropEntityId(uint32_t mapId, uint32_t monsterWire, uint64_t generation, uint32_t index, uint64_t& out);
bool DecodeDropEntityId(uint64_t id, uint32_t& mapId, uint32_t& monsterWire, uint64_t& generation, uint32_t& index);

// Opaque monster state blob stored with each entity version ("m1 <type> <x> <y> <hp>").
struct MonsterState {
    uint32_t type = 0;
    float x = 0, y = 0;
    int32_t hp = 0;
};
std::string EncodeMonsterState(const MonsterState& s);
bool DecodeMonsterState(const std::string& blob, MonsterState& out);

// Per-monster life known to be committed in the DB (game thread).
struct MonsterLife {
    uint64_t generation = 0;  // 0 = not persisted yet
    uint64_t version = 0;
    bool alive = true;
    bool hasState = false;
    MonsterState state;       // valid if hasState (restored position/hp)
    bool killPending = false;     // CommitKill posted, or outcome unknown: no respawn until resolved
    bool respawnPending = false;  // Append(respawnGeneration) posted; its reply decides
    uint64_t respawnGeneration = 0;
    int32_t checkpointHp = 0;     // durable HP checkpoint of this alive life at boot (schema v8), 0 = none
    bool hasCheckpointPos = false;  // durable position checkpoint of this alive life (schema v11)
    float checkpointX = 0, checkpointY = 0;
};
// HP of an alive monster restored at boot: its checkpoint clamped to 1..maxHp, else full maxHp (no checkpoint).
int32_t RestoredMonsterHp(const MonsterLife& life, int32_t maxHp);
// Position of an alive monster restored at boot (schema v11): true + (x, y) = its checkpointed position when present
// and strictly inside the map (0 < v < mapW/mapH); false = none (caller keeps the spawn / state position).
bool RestoredMonsterPos(const MonsterLife& life, float mapW, float mapH, float& x, float& y);

// Bounds the position-checkpoint dirty rate (game thread): a monster is re-marked only after it moved more than
// `threshold` units (Euclidean) from the position last marked for it. Index = monster wire id - 1.
class MonsterMoveThrottle {
public:
    explicit MonsterMoveThrottle(float threshold = 0.5f) : threshold_(threshold) {}
    void Reset(size_t monsterCount);
    // Records (x, y) as the last marked position of `index` (any mark: HP change, restore, respawn).
    void Note(size_t index, float x, float y);
    // True if `index` moved more than the threshold since its last mark (or was never marked); does NOT record.
    bool Moved(size_t index, float x, float y) const;
private:
    struct P { bool set = false; float x = 0, y = 0; };
    float threshold_;
    std::vector<P> last_;
};

struct RestoredItem {
    uint64_t entityId = 0, generation = 0;
    uint32_t monsterWire = 0;  // monster whose kill dropped it (0 = unknown id layout)
    int32_t itemId = 0, count = 0;
    bool hasPosition = false;  // stored drop position (schema v6); false for rows without one (0,0)
    float x = 0, y = 0;
    int64_t lootOwner = 0, lootPublicAtDbMs = 0;  // preserve durable reservation through the restore plan
};

// Startup plan from the region read at boot.
struct RegionPlan {
    std::vector<MonsterLife> monsters;  // index = wireId - 1, size = monsterCount
    std::vector<uint32_t> create;       // wire ids absent from the DB: persist as generation 1
    std::vector<RestoredItem> items;    // ground items still on the ground
    size_t ignored = 0;                 // DB entities outside this process' spawn table (left untouched)
};
RegionPlan PlanRegion(const store::RegionSnapshot& snap, uint32_t mapId, uint32_t monsterCount);
// Where a restored ground item is shown: its stored position when present and inside (0,mapW)x(0,mapH); else the
// dropping monster's patrol point (haveMonster); else the map center.
void PlaceRestoredItem(const RestoredItem& it, float mapW, float mapH, bool haveMonster, float monsterX, float monsterY,
                       float& x, float& y);

enum class WriteClass { Committed, Refused, Unknown, LeaseLost };
WriteClass Classify(store::WErr e);
bool IsWorldLeaseLoss(store::WErr e);

enum class PickupAction {
    Grant,          // Ok: apply the committed slot, remove the item for everyone
    Gone,           // AlreadyTaken / NotFound: remove locally, tell the player
    InventoryFull,  // item stays, error to the player
    Refused,        // other definitive refusal: item stays, error
    Unknown,        // Io: hold + reload the character, LoadRegion decides the item
    FailStop,       // lease lost
};
PickupAction ClassifyPickup(store::WErr e);

// Whether a committed grant (kill reward / pickup) may be applied to the in-memory character directly, together
// with dataVersion + 1. Otherwise the character is reloaded from the DB (the grant is already in the DB row).
// Direct application is only exact when no reload is in flight or pending (a reload read before or after the
// commit could otherwise be combined with the in-memory grant and double it).
bool GrantInMemory(bool online, bool sameCharacter, bool heldForReload, bool reloadInFlight, bool leaseLost);

// The world store refused the write because of the ACTOR (character lease / data_version precondition), not the
// region: fail closed (no reward), hold + reload the character, re-read the region. Never retried without a fence.
bool IsActorRefusal(store::WErr e);

// ---- per-character ordering of world grants (Codex 032 #1) ----
// A world grant (CommitKill reward / CommitPickup) is computed against the character's committed DB row
// (ActorFence::expectedDataVersion). It may only be posted when every ordinary save of that character is durable
// and the in-memory economy state equals the last posted snapshot; while it is deferred or in flight, the
// character's economy/item mutations are refused, so no older snapshot can race it and be rolled back.
struct GrantGateInput {
    bool online = false;           // the character is online in the session that earned the grant
    bool leaseLost = false;        // SaveCoordinator lost mark / local lease tracker lost
    bool leaseUsable = false;      // a published, unexpired local character lease of the session's epoch
    bool held = false;             // held for an authoritative reload
    bool fenced = false;           // a paid transaction (guild create) is in flight
    bool reloadInFlight = false;
    bool savesPending = false;     // an un-ACKed snapshot exists
    bool economyDirty = false;     // in-memory economy state differs from the last posted snapshot
    bool grantInFlight = false;    // another world grant of this character is posted and unanswered
    uint64_t waitedMs = 0, maxWaitMs = 0;
};
enum class GrantGate { Post, Wait, Refuse };
GrantGate GateWorldGrant(const GrantGateInput& in);
constexpr uint64_t kMaxGrantWaitMs = 5000;

// Applying a COMMITTED grant (Codex 031): in memory only when the reply belongs to the very session and lease epoch
// that posted it and the in-memory dataVersion is exactly the version the grant was computed against; otherwise the
// DB row (which already contains the grant) is reloaded. Never guesses.
enum class GrantApply {
    InMemory,  // apply the delta, dataVersion = expectedBefore + 1
    Reload,    // hold + reload from the DB
    Nothing,   // offline or lease lost: the DB row stands, nothing to do here
};
struct GrantApplyInput {
    bool online = false;
    bool sameSession = false;      // the online session is the one that posted the grant
    uint64_t postedEpoch = 0, currentEpoch = 0;  // character lease epochs at post / now
    bool leaseLost = false;
    bool held = false, reloadInFlight = false;
    int64_t memVersion = 0;        // in-memory dataVersion now
    int64_t expectedBefore = 0;    // ActorFence::expectedDataVersion of the request
    int64_t committedAfter = 0;    // outcome.characterDataVersion (0 = replay: unknown)
};
GrantApply DecideGrantApply(const GrantApplyInput& in);

// A kill whose outcome was unknown is committed iff the DB entity of that life is dead (or a later life exists).
bool KillCommittedIn(const store::RegionSnapshot& snap, uint64_t entityId, uint64_t generation);
bool ItemOnGroundIn(const store::RegionSnapshot& snap, uint64_t entityId);

// Local fail-stop rule: the lease is usable only while lost == false and now + margin < deadline (local clock).
bool LeaseUsable(bool lost, uint64_t nowMs, uint64_t deadlineMs, uint32_t marginMs);

// ---- authority metadata for the Gateway ingress snapshot ----
// Region-lease authority as seen by this process. Time domain: mmo::platform::NowMs() (monotonic, per host).
struct WorldAuthoritySnapshot {
    store::RegionKey region;      // (world, map, region)
    uint64_t ownerNode = 0;
    uint64_t ownerBoot = 0;
    uint64_t ownerEpoch = 0;      // region lease epoch (fence)
    uint64_t validUntilMs = 0;    // platform::NowMs() domain; 0 = never granted
    bool ready = false;           // see WorldService::GetAuthoritySnapshot; false for good after loss / fail-stop
};
// Last instant (exclusive) at which LeaseUsable(false, now, deadlineMs, marginMs) still holds: deadlineMs - marginMs;
// 0 if the deadline is within the margin. The authority snapshot publishes exactly this bound (never later).
uint64_t UsableDeadline(uint64_t deadlineMs, uint32_t marginMs);
// Registration health of a registered Map (platform::NowMs() domain). failed = heartbeat fail-stop (Refused or
// stale; sticky); deadlineMs = instant at which the heartbeat cutoff (last Ok reference + failAfterMs) is reached.
struct RegistrationHealth {
    bool failed = false;
    uint64_t deadlineMs = 0;
};
// Authority bound: min(world usable deadline, registration health deadline when registered).
uint64_t AuthorityValidUntil(uint64_t worldUsableDeadlineMs, bool registered, const RegistrationHealth& reg);

struct DropPlan {
    uint64_t entityId = 0;
    int32_t itemId = 0;
    int32_t count = 1;
    float x = 0, y = 0;
};
struct PendingKill {
    store::RequestId request;
    uint32_t monsterWire = 0;
    uint64_t entityId = 0, generation = 0;
    int64_t killerCharacterId = 0;
    uint32_t killerSession = 0;
    uint64_t leaseEpoch = 0;          // killer's character lease epoch in the posted ActorFence
    uint64_t leaseNode = 0, leaseBoot = 0;  // node / boot of the posted ActorFence (schema16 E1, Exp16 apply)
    int64_t expectedDataVersion = 0;  // ActorFence::expectedDataVersion
    int64_t exp = 0, gold = 0;
    std::vector<DropPlan> drops;
    // Schema17 party award (lane D2, --party-awards). party = false: the single-killer CommitKill path (unchanged).
    // party = true: posted as CommitKillParty16; `participants` = killer U eligible recipients, ascending CharId, each
    // with the session seen at death and the ActorFence it was posted with (filled when posted).
    struct Participant {
        int64_t characterId = 0;
        uint32_t session = 0;
        uint64_t leaseNode = 0, leaseBoot = 0, leaseEpoch = 0;
        int64_t expectedDataVersion = 0;
    };
    bool party = false;
    std::vector<Participant> participants;
};
struct PendingPickup {
    store::RequestId request;
    uint32_t itemWire = 0;
    uint64_t entityId = 0, generation = 0;
    int64_t characterId = 0;
    uint32_t session = 0;
    uint64_t leaseEpoch = 0;
    int64_t expectedDataVersion = 0;
    int32_t itemId = 0, count = 1;
};

// Bookkeeping of in-flight world writes (game thread). Every reply is matched by its RequestId and consumed once:
// a duplicated/replayed reply finds nothing and grants nothing.
class WorldLedger {
public:
    // The per-process nonce is drawn once here (CSPRNG mixed with a high-resolution clock): a process restarted
    // with the SAME boot id (standalone --boot-id) must never reuse a RequestId already stored in world_requests
    // (it would be refused with Conflict, or a kind+fingerprint match would be taken as already committed).
    explicit WorldLedger(uint64_t boot) : WorldLedger(boot, DrawProcessNonce()) {}
    // Test seam: inject the nonce.
    WorldLedger(uint64_t boot, uint32_t nonce) : boot_(boot), nonce_(nonce) {}
    // 128-bit request id: hi = boot id, lo = nonce << 32 | per-process counter (1..2^32-1). Unique per operation;
    // a retry of one operation reuses the id it was given (the id is stored in the pending entry, never redrawn).
    // Counter exhaustion is fail-stop (abort), never a wrap.
    store::RequestId NextRequest();
    // False (and nothing consumed) once the 32-bit counter is exhausted.
    bool TryNextRequest(store::RequestId& out);
    uint32_t Nonce() const { return nonce_; }
    void SetCounterForTest(uint32_t c) { counter_ = c; }
    static uint32_t DrawProcessNonce();

    void SetMonsters(std::vector<MonsterLife> m) { monsters_ = std::move(m); }
    MonsterLife* Monster(uint32_t wire) { return wire >= 1 && wire <= monsters_.size() ? &monsters_[wire - 1] : nullptr; }
    size_t MonsterCount() const { return monsters_.size(); }

    // False if the monster is unknown, not persisted, or its kill is already pending.
    bool BeginKill(const PendingKill& k);
    // First reply for this request: returns true and the kill. The monster stays killPending until ResolveKill.
    bool TakeKill(const store::RequestId& r, PendingKill& out);
    // The in-flight kill of this request (to record the posted ActorFence), or null.
    PendingKill* FindKill(const store::RequestId& r);
    // Outcome unknown: kept until a region read resolves it.
    void ParkUnknownKill(const PendingKill& k) { unknownKills_.push_back(k); }
    std::vector<PendingKill> TakeUnknownKills() { std::vector<PendingKill> v; v.swap(unknownKills_); return v; }
    size_t UnknownKillCount() const { return unknownKills_.size(); }
    void ResolveKill(uint32_t wire);  // monster may respawn again
    // The kill never reached the DB (deferred and refused, queue full, actor refusal): the life is alive again.
    void AbortKill(uint32_t wire);

    // False if a pickup of that item is already pending (second attempt is refused locally).
    bool BeginPickup(const PendingPickup& p);
    bool PickupPending(uint32_t itemWire) const { return pickupItems_.count(itemWire) != 0; }
    bool TakePickup(const store::RequestId& r, PendingPickup& out);
    void ParkUnknownPickup(const PendingPickup& p) { unknownPickups_.push_back(p); }
    std::vector<PendingPickup> TakeUnknownPickups() { std::vector<PendingPickup> v; v.swap(unknownPickups_); return v; }
    void ResolvePickup(uint32_t itemWire) { pickupItems_.erase(itemWire); }

    size_t InflightKills() const { return kills_.size(); }
    size_t InflightPickups() const { return pickups_.size(); }

private:
    struct Key {
        uint64_t hi, lo;
        bool operator==(const Key& o) const { return hi == o.hi && lo == o.lo; }
    };
    struct KeyHash { size_t operator()(const Key& k) const { return std::hash<uint64_t>()(k.hi * 0x9e3779b97f4a7c15ull ^ k.lo); } };
    uint64_t boot_;
    uint32_t nonce_;
    uint32_t counter_ = 0;
    std::vector<MonsterLife> monsters_;
    std::unordered_map<Key, PendingKill, KeyHash> kills_;
    std::unordered_map<Key, PendingPickup, KeyHash> pickups_;
    std::unordered_set<uint32_t> pickupItems_;  // item wire ids with a pending or unknown pickup
    std::vector<PendingKill> unknownKills_;
    std::vector<PendingPickup> unknownPickups_;
};

// Ground item despawn batching (game thread, no I/O). Items whose lifetime ended are hidden locally at once and
// queued here; at most ONE ExpireGroundItems request is in flight. Next() hands out the batch to post: an
// unanswered/unknown batch is re-posted with the SAME RequestId and the SAME items (the store answers a committed one
// as a replay), otherwise a new batch of up to maxBatch queued items gets a new RequestId. Nothing is handed out
// while the lease is not usable (the caller fail-stops then anyway).
enum class ExpireAction {
    Done,      // committed: the tombstones are in the DB
    Retry,     // Io (outcome unknown): same batch, same id, again after retryDelayMs
    Dropped,   // definitive refusal (NotFound / Conflict / InvalidInput ...): logged, batch forgotten
    FailStop,  // lease lost
    Stale,     // not the in-flight batch (duplicate reply): ignored
};
class ExpiryBatcher {
public:
    static constexpr size_t kDefaultMaxBacklog = 65536;
    explicit ExpiryBatcher(size_t maxBatch = 4096, uint32_t retryDelayMs = 1000, size_t maxBacklog = kDefaultMaxBacklog)
        : maxBatch_(maxBatch == 0 ? 1 : maxBatch), retryDelayMs_(retryDelayMs), maxBacklog_(maxBacklog == 0 ? 1 : maxBacklog) {}
    // Queues an item (true; also true if already queued or in the in-flight batch). False = backlog full (queued +
    // in-flight >= maxBacklog): the record is NOT stored and Overflowed() stays true; the caller must fail-stop the
    // world authority (an expiry is never silently dropped).
    bool Add(const store::ItemKey& k);
    bool Overflowed() const { return overflowed_; }
    size_t Backlog() const { return known_.size(); }
    // True if a batch should be posted now; fills id + items. Call Posted() / PostFailed() afterwards.
    bool Next(bool leaseUsable, uint64_t nowMs, const std::function<store::RequestId()>& newId, store::RequestId& id,
              std::vector<store::ItemKey>& items);
    void Posted() { posted_ = true; }
    void PostFailed(uint64_t nowMs) { posted_ = false; notBefore_ = nowMs + retryDelayMs_; }  // queue full
    ExpireAction OnReply(const store::RequestId& r, store::WErr e, uint64_t nowMs);
    size_t Queued() const { return queue_.size(); }
    bool HasBatch() const { return hasBatch_; }
    const std::vector<store::ItemKey>& Batch() const { return batch_; }

private:
    static uint64_t KeyOf(const store::ItemKey& k) { return k.entityId * 0x9e3779b97f4a7c15ull ^ k.generation; }
    bool Known(const store::ItemKey& k) const;
    size_t maxBatch_;
    uint32_t retryDelayMs_;
    size_t maxBacklog_;
    bool overflowed_ = false;
    std::vector<store::ItemKey> queue_;
    std::unordered_multimap<uint64_t, store::ItemKey> known_;  // queued + in-flight batch
    bool hasBatch_ = false, posted_ = false;
    uint64_t notBefore_ = 0;
    store::RequestId batchId_;
    std::vector<store::ItemKey> batch_;
};

// Wire id <-> DB identity of the ground items this process shows (game thread). The identity of an item whose
// pickup is pending outlives the local item (its reply needs it); FinalizePickup drops it once the pickup is decided
// and the local item is gone (e.g. it expired locally meanwhile), so nothing leaks.
class WorldItemIndex {
public:
    struct Item { uint64_t entityId = 0, generation = 0; };
    // False if the entity is already known (no duplicate on resync).
    bool Add(uint32_t wire, uint64_t entityId, uint64_t generation);
    bool KnowsEntity(uint64_t entityId) const { return wireOf_.count(entityId) != 0; }
    const Item* Find(uint32_t wire) const;
    // Drops the identity unless a pickup of the wire is pending.
    void Forget(uint32_t wire, bool pickupPending);
    // A pickup of `wire` was decided (no longer pending): drop the identity if the local item no longer exists.
    void FinalizePickup(uint32_t wire, bool locallyPresent) { if (!locallyPresent) Forget(wire, false); }
    size_t Size() const { return items_.size(); }
    std::vector<uint32_t> Wires() const;
private:
    std::unordered_map<uint32_t, Item> items_;
    std::unordered_map<uint64_t, uint32_t> wireOf_;
};

} // namespace mmo::core::world
