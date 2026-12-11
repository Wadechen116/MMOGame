#pragma once
// Persistent Registry storage (owner: Claude lane). Contract: docs/design/registry-storage.md (2026-12-07 amendments).
//
// The Registry decision logic is written ONCE (RegistryEngine, RegistryCore.cpp) against a small set of primitive
// row operations (RegistryTx). The SQLite (RegistryStore) and PostgreSQL (PgRegistryStore) backends only implement
// those primitives, so both engines give the same answers for the same history.
//
// Global lock order (every backend, every transaction):
//   registry_nodes -> registry_boots / registry_boot_admissions -> world_regions -> region_ready_proof
//   -> world_entities / world_ground_items -> characters -> character_leases -> inventory; several rows of one
//   table in key order. A character_leases row is locked only after its characters row (Acquire, fenced saves,
//   the ActorFence of WorldStore CommitKill/CommitPickup: region -> entity/ground item -> characters ->
//   character_leases) or without any characters row at all (Renew, Release, RevokeBoot); never a characters row
//   after a lease row.
// SQLite: every transaction is BEGIN IMMEDIATE (one writer per file), so the order is trivially respected.
// PostgreSQL: rows are locked explicitly (FOR UPDATE / FOR SHARE) in that order; a deadlock or serialization
// failure is a failed primitive -> RetryLater (outcome unknown, retry with the same RequestId).
#include "IWorldStore.h"
#include "../Services/RegistrySession.h"  // header-only: IRegistryBackend + ControlCodec types

#include <cstdint>
#include <string>
#include <vector>

namespace mmo::store::registry {

// Epoch/counter columns are stored bit-cast in signed 64-bit columns; values must stay below 2^63 so that the
// CHECK (x >= 0) constraints hold and increments never wrap.
constexpr uint64_t kMaxCounter = 0x7fffffffffffffffULL;
constexpr uint32_t kMaxAdmissionTtlMs = 24u * 3600u * 1000u;

struct NodeRow {
    bool exists = false;
    uint64_t node = 0, activeBoot = 0, registrationEpoch = 0, lastCounter = 0;
    int role = 0;
    std::string registerPayload;      // canonical RegisterNode bytes of the active registration
    std::string lastHeartbeatPayload; // canonical Heartbeat bytes of last_counter
    int64_t lastHeartbeatDbMs = 0;
    bool ready = false, draining = false;
};
struct PolicyRow {
    bool exists = false;
    int role = 0;
    bool enabled = false;
};
struct AdmissionRow {
    bool exists = false;
    int role = 0;
    uint64_t expectedEpoch = 0;
    int64_t expiresDbMs = 0;
    bool consumed = false;
};
struct LogRow {
    bool exists = false;
    uint64_t hi = 0, lo = 0, node = 0, boot = 0;
    int role = 0, messageType = 0, status = 0;
    std::string request, response;    // canonical ControlCodec payloads
};
struct LeaseRow {
    bool exists = false;
    uint64_t node = 0, boot = 0, epoch = 0, committedSeq = 0;
    int64_t expiresDbMs = 0;
};
struct ProofRow {
    bool exists = false;
    uint64_t ownerNode = 0, ownerBoot = 0, ownerEpoch = 0, registrationEpoch = 0, replayedThrough = 0;
    int64_t expiresDbMs = 0;
};

// Primitive row operations of one backend connection. Every method returns false on a database failure (the
// caller then answers RetryLater / Io). All methods except Begin run inside the transaction opened by Begin.
class RegistryTx {
public:
    virtual ~RegistryTx() = default;
    virtual bool Begin() = 0;                 // write transaction (SQLite: BEGIN IMMEDIATE)
    virtual bool Commit() = 0;                // true only if committed; on false the transaction is gone
    virtual void Rollback() = 0;              // no-op when no transaction is open
    virtual bool Now(int64_t& ms) = 0;        // fresh DB clock (call AFTER the locks the decision depends on)
    // ids sorted ascending + unique. exclusive: FOR UPDATE, else FOR SHARE. out[i] matches ids[i].
    virtual bool LockNodes(const std::vector<uint64_t>& ids, bool exclusive, std::vector<NodeRow>& out) = 0;
    virtual bool EnsureNode(uint64_t node) = 0;
    virtual bool ReadPolicy(uint64_t node, PolicyRow& out) = 0;
    virtual bool WritePolicy(uint64_t node, int role, bool enabled) = 0;
    virtual bool BootKnown(uint64_t node, uint64_t boot, bool& known) = 0;
    virtual bool ReadAdmission(uint64_t node, uint64_t boot, AdmissionRow& out) = 0;  // locks the row (PG)
    virtual bool InsertAdmission(uint64_t node, uint64_t boot, uint64_t grant, int role, uint64_t expectedEpoch,
                                 int64_t expiresDbMs, bool& duplicate) = 0;
    // CAS: consumes only an unconsumed admission whose expected epoch still equals expectedEpoch.
    virtual bool ConsumeAdmission(uint64_t node, uint64_t boot, uint64_t expectedEpoch, uint64_t newEpoch, bool& changed) = 0;
    virtual bool RetireBoot(uint64_t node, uint64_t boot, int64_t nowMs) = 0;
    virtual bool InsertBoot(uint64_t node, uint64_t boot, uint64_t epoch, int64_t nowMs) = 0;
    // New active registration; clears all heartbeat health/ready/counter state of the node.
    virtual bool SetRegistration(uint64_t node, uint64_t boot, uint64_t epoch, int role, const std::string& endpoint,
                                 uint32_t capacity, const std::string& registerPayload) = 0;
    // Immediate revocation of a boot: its region leases expire now (lease_expires_ms = 0), its proofs are deleted,
    // its character leases expire now (character_leases.expires_db_ms = 0).
    virtual bool RevokeBoot(uint64_t node, uint64_t boot) = 0;
    virtual bool UpdateHeartbeat(uint64_t node, const services::Heartbeat& hb, const std::string& payload, int64_t nowMs) = 0;
    virtual bool ReadLog(uint64_t hi, uint64_t lo, LogRow& out) = 0;
    virtual bool InsertLog(const LogRow& row) = 0;
    virtual bool ReadLease(const RegionKey& r, bool lock, LeaseRow& out) = 0;  // lock: FOR SHARE (PG)
    virtual bool ReadProof(const RegionKey& r, bool lock, ProofRow& out) = 0;  // lock: FOR SHARE (PG)
    // any = an event with seq > afterSeq written by an epoch other than `epoch` exists (recovery barrier not reached).
    virtual bool ForeignEventsAfter(const RegionKey& r, uint64_t afterSeq, uint64_t epoch, bool& any) = 0;
    virtual bool UpsertProof(const RegionKey& r, const ProofRow& p) = 0;
    // v15 phase 3 C3c: true when the backend's sticky ownership flag is set (the per-transaction cap guard or the
    // deployment fence refused). Lets a failed Begin report WErr::OwnershipLost instead of Io. Default: never.
    virtual bool OwnershipLost() const { return false; }
};

struct RegistryOptions {
    // A node's last heartbeat (DB clock) must be younger than this for Resolve to route to it.
    uint32_t heartbeatFreshMs = 10000;
};

// IRegistryBackend over persistent storage. Not thread-safe: one instance = one connection = one thread
// (several instances may share one database; the database serializes them).
class RegistryEngine : public services::IRegistryBackend {
public:
    services::RegisterNodeResult Register(const services::AuthenticatedPeer& peer, const services::RegistryRequestId& id,
                                          const services::RegisterNode& msg) override;
    services::HeartbeatResult Heartbeat(const services::AuthenticatedPeer& peer, const services::RegistryRequestId& id,
                                        const services::Heartbeat& msg) override;
    services::ResolveRegionResult Resolve(const services::AuthenticatedPeer& peer, const services::RegistryRequestId& id,
                                          uint64_t registrationEpoch, const services::ResolveRegion& msg) override;

    // Trusted deployment operations (NOT reachable from the control wire; tests seed with them).
    // Disabling a node immediately revokes its active boot's leases and ready proofs.
    WErr SetPolicy(uint64_t node, services::ControlRole role, bool enabled);
    // Admission for one future boot, bound to the registration epoch expected at issue time (first boot: 0).
    WErr IssueAdmission(uint64_t node, uint64_t boot, uint64_t grantId, services::ControlRole role,
                        uint64_t expectedRegistrationEpoch, uint32_t ttlMs);

    // Written by the region owner after LoadRegion + replay, in one fenced transaction. Requires: owner node/boot/
    // epoch == current lease, owner is the active Map registration at registrationEpoch, lease unexpired, and the
    // recovery barrier reached (no event after replayedThrough was written by an older epoch). Proof expiry =
    // min(now + ttlMs, lease expiry); lease Renew never extends it.
    WErr PublishReadyProof(const Fence& f, uint64_t registrationEpoch, uint64_t replayedThrough, uint32_t ttlMs);

    // v15 phase 3 C3c: sticky; true once this engine's connection lost database ownership. Wire answers stay
    // RetryLater (no protocol change); the service layer reads this flag (and the process OwnershipLatch).
    bool OwnershipLost() { return Tx().OwnershipLost(); }

protected:
    explicit RegistryEngine(RegistryOptions options) : options_(options) {}
    virtual RegistryTx& Tx() = 0;

private:
    services::RegisterNodeResult DoRegister(const services::AuthenticatedPeer&, const services::RegistryRequestId&,
                                            const services::RegisterNode&);
    services::HeartbeatResult DoHeartbeat(const services::AuthenticatedPeer&, const services::RegistryRequestId&,
                                          const services::Heartbeat&);
    services::ResolveRegionResult DoResolve(const services::AuthenticatedPeer&, const services::RegistryRequestId&,
                                            uint64_t, const services::ResolveRegion&);
    RegistryOptions options_;
};

} // namespace mmo::store::registry
