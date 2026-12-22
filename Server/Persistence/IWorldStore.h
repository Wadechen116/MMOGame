#pragma once
// Backend-neutral shared-world store interface (owner: Claude lane). See WorldStore.h for the contract text.
// Authoritative shared-world store (owner: Claude lane). Contract: docs/design/service-contract.md.
//
// One logical world; each region has exactly one writer at a time, identified by (node, boot, epoch) and holding a
// lease whose expiry is judged by the DATABASE clock. Every authoritative write runs in ONE transaction that
// re-checks the lease (owner, boot, epoch, not expired) and the region's committed event sequence, so a stale or
// partitioned owner can never commit, even if its own lease check passed a moment earlier.
//
// Backends: SQLite (this file's implementation; single host, dev/tests; NOT multi-PC HA) and PostgreSQL (same
// semantics, next step). Callers must treat RetryLater/Io as "outcome unknown" and retry with the same RequestId.
#include "Persistence.h"  // persist::Unit

#include <cstdint>
#include <optional>
#include <variant>
#include <string>
#include <vector>

namespace mmo::store {

enum class WErr {
    Ok = 0,
    InvalidInput,
    NotOwner,       // lease held by another node/boot
    StaleEpoch,     // caller's epoch is not the current one
    ExpiredLease,   // caller's lease has expired by the DB clock (fail-stop: stop mutating)
    Conflict,       // expected sequence mismatch / version regression / same RequestId with different content
    NotFound,
    AlreadyTaken,   // ground item already picked up (by someone else)
    InventoryFull,  // rejected; nothing consumed
    LeaseHeld,      // acquire refused: another owner's lease is still valid
    Io,             // outcome unknown: retry with the same RequestId
    // Actor (character) fence of CommitKill/CommitPickup (appended; numbering above unchanged):
    ActorNotOwner,        // character lease missing or held by another node/boot/epoch
    ActorLeaseExpired,    // character lease expired by the DB clock
    ActorVersionMismatch, // characters.data_version != ActorFence::expectedDataVersion (a save/grant raced ahead)
    // Loot windows of CommitPickup (schema v13; appended): the picker may not take this ground item YET (owner
    // window or party window still running). Definitive refusal: nothing changed, the item stays on the ground.
    NotLootEligible,
    // v15 phase 3 C1 (appended): the per-transaction cap guard of a capped SQLite handle refused (schema/identity
    // changed behind the store). Not a domain refusal: nothing was written; stop using the database.
    OwnershipLost,
};
const char* ToString(WErr e);

template <typename T>
using WResult = std::variant<T, WErr>;

struct RegionKey {
    uint64_t world = 0, map = 0, region = 0;
};
struct NodeIdentity {
    uint64_t node = 0, boot = 0;  // boot changes on every process start: a restarted node never reuses a lease
};
struct Lease {
    RegionKey region;
    NodeIdentity owner;
    uint64_t epoch = 0;
    int64_t expiresAtMs = 0;      // DB clock
    int64_t dbNowMs = 0;          // DB clock at grant/renew (lets the caller compute a conservative local deadline)
    uint64_t committedSeq = 0;
};
// Proof of authority passed with every write.
struct Fence {
    RegionKey region;
    NodeIdentity owner;
    uint64_t epoch = 0;
};
struct RequestId {
    uint64_t hi = 0, lo = 0;  // 128-bit idempotency key, stable across retries
    bool operator==(const RequestId& o) const { return hi == o.hi && lo == o.lo; }
};

// Store-defined event types (appended by the store itself; Append callers use their own types >= 10).
constexpr uint32_t kEventKill = 1, kEventPickup = 2;
// ExpireGroundItems: payload = "expire" + for each item in canonical order (entityId asc, generation asc):
// u64 entityId, u64 generation, u8 outcome (all little endian), outcome 0 = expired now, 1 = already taken by a
// player (no-op), 2 = already expired (no-op). Fully determined by the request + the DB state at first commit.
constexpr uint32_t kEventExpire = 3;
constexpr int64_t kTakenByExpired = -1;  // world_ground_items.taken_by tombstone: despawned, never pickable/revived

struct Event {
    uint64_t seq = 0;    // assigned by the store: committedSeq + 1 ...
    uint64_t epoch = 0;  // assigned by the store: writer's epoch
    uint32_t type = 0;
    std::string payload;
};
struct EntityState {
    uint64_t entityId = 0;
    uint32_t kind = 0;          // 1 player 2 monster 3 item (matches core::EntityKind)
    uint64_t generation = 0;    // life generation; respawn keeps id, generation + 1
    uint64_t version = 0;       // monotonic within a generation
    bool alive = true;
    std::string state;          // opaque snapshot blob (hp, position, ...)
    // Schema v8 (LoadRegion only; ignored by Append): last HP checkpointed for THIS life of an alive monster by
    // CheckpointMonsterHp, 0 = none (a checkpoint of an older generation or of a dead monster is never reported).
    int32_t checkpointHp = 0;
    // Schema v11 (LoadRegion only): position checkpointed together with checkpointHp for THIS life of an alive
    // monster. hasCheckpointPos=false: none (no checkpoint, other generation, dead, or a v10-era HP-only row).
    bool hasCheckpointPos = false;
    float checkpointX = 0, checkpointY = 0;
};
struct GroundItem {
    uint64_t entityId = 0;
    uint64_t generation = 0;
    int32_t itemId = 0;
    int32_t count = 0;
    float x = 0, y = 0;                // where the item lies (stored since schema v6; 0,0 for older rows)
    // Loot windows (schema v13). LoadRegion only; ignored inside KillRequest::drops (the store derives them from
    // KillRequest::lootEligible / lootOwnerMs / lootPublicMs). lootOwner 0 = public item (no owner: rows written
    // before v13 and drops of a kill without a loot set). Deadlines are absolute DB-clock milliseconds.
    int64_t lootOwner = 0;
    int64_t lootOwnerUntilDbMs = 0, lootPublicAtDbMs = 0;
};
// Identity of one ground item (one life of a drop id).
struct ItemKey {
    uint64_t entityId = 0, generation = 0;
};
// One entry of CheckpointMonsterHp: the in-memory state of one monster life (hp >= 1; death is CommitKill's) and,
// since schema v11, its position (finite, |v| <= detail::kMaxCoord). Every entry writes hp AND position.
struct MonsterHp {
    uint64_t entityId = 0, generation = 0;
    int32_t hp = 0;
    float x = 0, y = 0;
};
using MonsterCheckpoint = MonsterHp;
struct RegionSnapshot {
    Lease lease;                       // current owner info (may be expired)
    std::vector<EntityState> entities; // entities of this region
    std::vector<GroundItem> items;     // items still on the ground
};

// Proof that the writer also holds the character lease of the rewarded character (killer / picker), plus the
// character's committed data_version the grant is computed against. Checked inside the world transaction under the
// characters row lock (lock order region -> entities/items -> characters -> character_leases) with a fresh DB
// clock, and again immediately before COMMIT. Required: characterId == killer/picker, node/boot/epoch != 0,
// expectedDataVersion >= 0. A store opened with AllowUnfencedActorsForTests(true) (fixtures only) also accepts an
// all-zero fence (no actor check). Not part of the RequestId fingerprint: a REPLAY of an already committed
// RequestId returns the original (historical) outcome WITHOUT re-checking the actor fence.
struct ActorFence {
    int64_t characterId = 0;
    uint64_t node = 0, boot = 0, epoch = 0;
    int64_t expectedDataVersion = -1;
    bool Empty() const { return characterId == 0 && node == 0 && boot == 0 && epoch == 0 && expectedDataVersion < 0; }
};

struct KillRequest {
    RequestId request;
    uint64_t entityId = 0, generation = 0;
    int64_t killerCharacterId = 0;
    int64_t expReward = 0, goldReward = 0;
    std::vector<GroundItem> drops;     // RNG already resolved by the owner; stored, never re-rolled
    std::string finalState;            // full post-death state blob (required): stored with alive=0 atomically
    std::string eventPayload;
    ActorFence actor;                  // last member: keeps positional aggregate initializers of older callers valid
    // Loot windows of the drops (schema v13), appended after `actor` for the same reason.
    // lootEligible: permanent CharacterIds of the killer's party AT KILL TIME (killer alone if partyless), at most
    //   kMaxLootEligible, distinct, > 0, and it must contain killerCharacterId. It is stored with every drop of this
    //   kill and never changes afterwards (a member who joins the party later is not eligible). Never a session id,
    //   never a party id (Map-local party ids are reused after a restart).
    // lootOwnerMs / lootPublicMs: window lengths, 0 <= lootOwnerMs <= lootPublicMs <= kMaxLootWindowMs. The store
    //   stamps created = DB clock of the kill transaction and persists the ABSOLUTE deadlines
    //   ownerUntil = created + lootOwnerMs and publicAt = created + lootPublicMs with each drop, so a restart or a
    //   region takeover never resets or extends them. CommitPickup then allows:
    //     now <  ownerUntil             : the owner (killerCharacterId) only
    //     ownerUntil <= now < publicAt  : the owner or a member of lootEligible
    //     publicAt <= now               : anyone
    // Empty lootEligible (and both lengths 0): the drops are public at once (pre-v13 behaviour; fixtures).
    std::vector<int64_t> lootEligible;
    int64_t lootOwnerMs = 0, lootPublicMs = 0;
};
constexpr size_t kMaxLootEligible = 7;             // party cap (PartyRules)
constexpr int64_t kMaxLootWindowMs = 3600000;      // sanity bound of a loot window length
// Schema16: one kill receipt's after-values (world_kills columns of the same names), as committed with the kill.
struct KillAfter {
    int64_t levelAfter = 0, expAfter = 0, expApplied = 0, expCapped = 0, goldAfter = 0, dataVersionAfter = 0;
};
struct KillOutcome {
    // Constructors keep every existing `KillOutcome{replayed, seq, characterDataVersion}` call site valid (and
    // -Wmissing-field-initializers clean) after the schema16 fields were appended.
    KillOutcome() = default;
    KillOutcome(bool replayed_, uint64_t seq_, int64_t characterDataVersion_)
        : replayed(replayed_), seq(seq_), characterDataVersion(characterDataVersion_) {}
    bool replayed = false;             // true: this kill was already committed by the same RequestId
    uint64_t seq = 0;                  // event sequence of the kill
    // Killer's characters.data_version right after this commit (the grant's before-version is this - 1).
    // 0 on replay (historical outcome; the current version is unknown -> caller reloads).
    int64_t characterDataVersion = 0;
    // Schema16 (appended; the fields above and their meaning are unchanged; only a V16-profile store sets these):
    //   after      : the receipt's after-values (world_kills legacy_v15 = 0). Fresh V16 commit: always present and
    //                validated against the world_kills_after_v16 CHECK; mustReload = false. Replay: diagnostics only.
    //                A legacy (v15) receipt: nullopt (never fabricated, never read as 0).
    //   mustReload : every V16 replay (legacy receipt included) sets it; it takes precedence over `after`: the caller
    //                applies NO after-value and reloads the current authoritative character state.
    // A legacy-profile (V15) store leaves both at their defaults (byte-identical behaviour).
    std::optional<KillAfter> after;
    bool mustReload = false;
};
// Schema17 (party EXP/gold award, build-reports/party-share-design/DESIGN-v2.md). One kill, one transaction, every
// eligible recipient of the death-time roster + the killer. EXP per recipient: Shared/LevelDifferenceExpRules.h
// ComposeApproved(base, eligibleN, monsterLevel, recipient's own level) (one floor, min 1 for base > 0). Gold:
// base/n each, the first base%n recipients by CharId +1; nobody eligible -> the killer gets the gold (user decision
// 2026-12-22). Store-side capping (gold UINT32_MAX, EXP curve 16 / INT64_MAX) is recorded per line, never moved.
enum class PartyAwardMode : uint8_t { LocalRoster = 1, Durable = 2 };  // Durable: not wired -> Unsupported
struct PartyAwardLine {
    int64_t characterId = 0;     // permanent CharacterId; lines strictly ascending by it
    int64_t level = 0;           // recipient's OWN level frozen at death (must equal the locked characters row)
    int64_t expIntended = 0;     // == ComposeApproved(...) (the store recomputes and refuses a mismatch)
    int64_t goldIntended = 0;    // == the equal split share (recomputed likewise)
    ActorFence fence;            // this recipient's character lease + expected data_version (killer: == base.actor)
};
struct KillPartyRequest {
    KillRequest base;            // base.expReward / goldReward = the MONSTER's values; base.actor = the killer's fence
    uint8_t mode = uint8_t(PartyAwardMode::LocalRoster);
    int64_t partyId = 0;                   // Durable only (must be 0 for LocalRoster)
    uint64_t expectedPartyGeneration = 0;  // Durable only (must be 0 for LocalRoster)
    int64_t monsterLevel = 0;              // 1..65535, frozen at death
    uint8_t eligibleN = 0;                 // frozen N == awards.size() (0 = explicit empty eligible set)
    std::vector<PartyAwardLine> awards;    // 0..7 lines
};
enum class PartyKillStatus : uint8_t {
    Committed,    // lines = the applied values of this commit (apply them, then reload is not needed)
    Replayed,     // same RequestId + same fingerprint already committed: mustReload; `historical` is diagnostics only
    Conflict,     // same RequestId, different content (or a different request kind): nothing written; NEVER re-key
    FenceFailed,  // one participant's lease / version / row refused: the whole transaction rolled back
    Unsupported,  // Durable mode, or a store/schema without schema 17: nothing written (fail closed)
};
enum class PartyAwardRole : uint8_t { Recipient = 1, KillerOnly = 2, KillerFallbackGold = 3 };
struct PartyAwardApplied {
    int64_t characterId = 0;
    uint8_t role = 0;  // PartyAwardRole
    int64_t expIntended = 0, expApplied = 0, goldIntended = 0, goldApplied = 0;
    KillAfter after;
};
struct KillPartyOutcome {
    PartyKillStatus status = PartyKillStatus::Unsupported;
    uint64_t seq = 0;
    std::vector<PartyAwardApplied> lines;       // Committed only, ascending CharId (killer included)
    std::vector<PartyAwardApplied> historical;  // Replayed only: stored receipts; NEVER to be applied
    bool mustReload = false;                    // Replayed: reload every participant
    int64_t failedCharacterId = 0;              // FenceFailed: the refused participant
    WErr failure = WErr::Ok;                    // FenceFailed: ActorNotOwner / ActorLeaseExpired / ActorVersionMismatch / NotFound
};

struct PickupRequest {
    RequestId request;
    uint64_t entityId = 0, generation = 0;
    int64_t characterId = 0;
    int maxSlots = 0;
    std::string eventPayload;
    ActorFence actor;                  // last member (see KillRequest)
};
struct PickupOutcome {
    bool replayed = false;
    uint64_t seq = 0;
    int slot = -1;                     // inventory slot that received the item
    int64_t characterDataVersion = 0;  // as KillOutcome::characterDataVersion
};

// Single-row view of a region's lease head (ReadRegionHead): no locks, never part of a write transaction.
// exists=false: no world_regions row yet (all other fields 0 except dbNowMs).
struct RegionHead {
    bool exists = false;
    NodeIdentity owner;
    uint64_t epoch = 0;
    int64_t leaseExpiresDbMs = 0;  // DB clock
    uint64_t committedSeq = 0;
    int64_t dbNowMs = 0;           // DB clock at the read
};

// Read-only part of the world store. A hot standby (Core RegionStandby) only ever holds this interface, so by type
// it cannot write, fence or acquire anything while it tails the owner.
class IWorldReader {
public:
    virtual ~IWorldReader() = default;
    virtual WResult<RegionSnapshot> LoadRegion(const RegionKey& r) = 0;
    virtual WResult<std::vector<Event>> ReadEvents(const RegionKey& r, uint64_t afterSeq, uint32_t max) = 0;
    // Lease owner/epoch/expiry + committed sequence + DB clock of one region in a single-row read (PG: autocommit
    // READ COMMITTED; SQLite: one short read). Takes no locks; never blocks or is blocked by a writer's region lock.
    virtual WResult<RegionHead> ReadRegionHead(const RegionKey& r) = 0;
};

class IWorldStore : public IWorldReader {
public:
    virtual WResult<Lease> Acquire(const RegionKey& r, const NodeIdentity& who, uint32_t ttlMs) = 0;
    virtual WResult<Lease> Renew(const Fence& f, uint32_t ttlMs) = 0;
    virtual WResult<persist::Unit> Release(const Fence& f) = 0;
    virtual WResult<uint64_t> Append(const Fence& f, const RequestId& request, uint64_t expectedSeq, std::vector<Event> events,
                                     const std::vector<EntityState>& upserts) = 0;
    virtual WResult<KillOutcome> CommitKill(const Fence& f, uint64_t expectedSeq, const KillRequest& k) = 0;
    virtual WResult<PickupOutcome> CommitPickup(const Fence& f, uint64_t expectedSeq, const PickupRequest& p) = 0;
    // Despawn of ground items that lay too long (see WorldStore.h for the full contract).
    virtual WResult<uint64_t> ExpireGroundItems(const Fence& f, const RequestId& request, uint64_t expectedSeq,
                                                const std::vector<ItemKey>& items) = 0;
    // Durable monster HP + position checkpoint (schema v8/v11; see WorldStore.h). Returns the number of rows updated.
    virtual WResult<uint32_t> CheckpointMonsterHp(const Fence& f, const std::vector<MonsterHp>& batch) = 0;
    // Schema17 party award (see KillPartyRequest). Default: Unsupported (fail closed) for every store that was not
    // opened on a validated schema 17 (WorldStore::OpenParty17 / PgWorldStore::OpenParty17).
    virtual WResult<KillPartyOutcome> CommitKillParty16(const Fence&, uint64_t, const KillPartyRequest&)
    {
        return KillPartyOutcome{};
    }
};

} // namespace mmo::store
