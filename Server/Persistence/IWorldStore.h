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
};
struct GroundItem {
    uint64_t entityId = 0;
    uint64_t generation = 0;
    int32_t itemId = 0;
    int32_t count = 0;
};
struct RegionSnapshot {
    Lease lease;                       // current owner info (may be expired)
    std::vector<EntityState> entities; // entities of this region
    std::vector<GroundItem> items;     // items still on the ground
};

struct KillRequest {
    RequestId request;
    uint64_t entityId = 0, generation = 0;
    int64_t killerCharacterId = 0;
    int64_t expReward = 0, goldReward = 0;
    std::vector<GroundItem> drops;     // RNG already resolved by the owner; stored, never re-rolled
    std::string finalState;            // full post-death state blob (required): stored with alive=0 atomically
    std::string eventPayload;
};
struct KillOutcome {
    bool replayed = false;             // true: this kill was already committed by the same RequestId
    uint64_t seq = 0;                  // event sequence of the kill
};
struct PickupRequest {
    RequestId request;
    uint64_t entityId = 0, generation = 0;
    int64_t characterId = 0;
    int maxSlots = 0;
    std::string eventPayload;
};
struct PickupOutcome {
    bool replayed = false;
    uint64_t seq = 0;
    int slot = -1;                     // inventory slot that received the item
};

class IWorldStore {
public:
    virtual ~IWorldStore() = default;
    virtual WResult<Lease> Acquire(const RegionKey& r, const NodeIdentity& who, uint32_t ttlMs) = 0;
    virtual WResult<Lease> Renew(const Fence& f, uint32_t ttlMs) = 0;
    virtual WResult<persist::Unit> Release(const Fence& f) = 0;
    virtual WResult<uint64_t> Append(const Fence& f, const RequestId& request, uint64_t expectedSeq, std::vector<Event> events,
                                     const std::vector<EntityState>& upserts) = 0;
    virtual WResult<KillOutcome> CommitKill(const Fence& f, uint64_t expectedSeq, const KillRequest& k) = 0;
    virtual WResult<PickupOutcome> CommitPickup(const Fence& f, uint64_t expectedSeq, const PickupRequest& p) = 0;
    virtual WResult<RegionSnapshot> LoadRegion(const RegionKey& r) = 0;
    virtual WResult<std::vector<Event>> ReadEvents(const RegionKey& r, uint64_t afterSeq, uint32_t max) = 0;
};

} // namespace mmo::store
