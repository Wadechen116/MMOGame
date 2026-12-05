#pragma once
// PostgreSQL backend of IWorldStore (owner: Claude lane). Same contract as the SQLite WorldStore:
// - region row locked with SELECT ... FOR UPDATE for every write (serializes writers across processes/PCs),
// - DB clock = clock_timestamp() (milliseconds), re-read at the end of each write for the final fence,
// - shared validation + canonical fingerprints from WorldStoreCommon.h.
// One instance = one connection = one thread.
#include "IWorldStore.h"
#include "PgConn.h"

#include <memory>
#include <string>

namespace mmo::store {

class PgWorldStore final : public IWorldStore {
public:
    // conninfo without password (libpq takes it from PGPASSWORD / PGPASSFILE). Applies the PG schema if needed.
    static std::unique_ptr<PgWorldStore> Open(const std::string& conninfo, std::string& error);

    WResult<Lease> Acquire(const RegionKey& r, const NodeIdentity& who, uint32_t ttlMs) override;
    WResult<Lease> Renew(const Fence& f, uint32_t ttlMs) override;
    WResult<persist::Unit> Release(const Fence& f) override;
    WResult<uint64_t> Append(const Fence& f, const RequestId& request, uint64_t expectedSeq, std::vector<Event> events,
                             const std::vector<EntityState>& upserts) override;
    WResult<KillOutcome> CommitKill(const Fence& f, uint64_t expectedSeq, const KillRequest& k) override;
    WResult<PickupOutcome> CommitPickup(const Fence& f, uint64_t expectedSeq, const PickupRequest& p) override;
    WResult<RegionSnapshot> LoadRegion(const RegionKey& r) override;
    WResult<std::vector<Event>> ReadEvents(const RegionKey& r, uint64_t afterSeq, uint32_t max) override;

    pg::Conn& Connection() { return *conn_; }  // tests / unified backend only

private:
    explicit PgWorldStore(std::unique_ptr<pg::Conn> c) : conn_(std::move(c)) {}
    std::unique_ptr<pg::Conn> conn_;
};

// Creates/upgrades the PG schema (mirror of SQLite v1-v3). Idempotent; serialized by an advisory lock.
bool ApplyPgSchema(pg::Conn& c, std::string& error);

} // namespace mmo::store
