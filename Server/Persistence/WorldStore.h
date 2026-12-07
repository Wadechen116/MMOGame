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
#include "IWorldStore.h"

namespace mmo::store {

class WorldStore final : public IWorldStore {
public:
    // Uses db's connection (one store per connection; one thread). db must outlive the store.
    explicit WorldStore(persist::Database& db) : db_(db) {}

    // Distributed enforcement (default OFF = standalone fixture). When ON, Acquire/Renew first require, inside the
    // same transaction, that the caller's boot is the ACTIVE registration of an enabled Map node in registry_nodes /
    // registry_node_policy (schema v4); otherwise NotOwner. A retired boot can therefore never (re)gain a lease.
    void SetRequireRegistration(bool on) { requireRegistration_ = on; }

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
    // stores the drops, appends the event, all in one transaction. Same RequestId again -> replayed outcome.
    WResult<KillOutcome> CommitKill(const Fence& f, uint64_t expectedSeq, const KillRequest& k) override;
    // Pickup: CAS on the ground item + inventory grant + request log + event in one transaction.
    WResult<PickupOutcome> CommitPickup(const Fence& f, uint64_t expectedSeq, const PickupRequest& p) override;

    WResult<RegionSnapshot> LoadRegion(const RegionKey& r) override;
    WResult<std::vector<Event>> ReadEvents(const RegionKey& r, uint64_t afterSeq, uint32_t max) override;

private:
    persist::Database& db_;
    bool requireRegistration_ = false;
};

} // namespace mmo::store
