// Registry decision logic shared by the SQLite and PostgreSQL backends (owner: Claude lane).
// Every rule from docs/design/registry-storage.md is enforced here, inside ONE backend transaction per call.
#include "RegistryStoreCommon.h"
#include "WorldStoreCommon.h"
#include "ExpiryClock.h"

#include <algorithm>
#include <limits>

namespace mmo::store::registry {

using namespace mmo::services;
namespace cd = mmo::services::control_codec_detail;

namespace {

// Rolls back unless committed (also on exceptions).
class Guard {
public:
    explicit Guard(RegistryTx& t) : t_(t) {}
    ~Guard() { if (open_) t_.Rollback(); }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
    bool Begin() { open_ = t_.Begin(); return open_; }
    bool Commit() { open_ = false; return t_.Commit(); }
private:
    RegistryTx& t_;
    bool open_ = false;
};

template <class M> std::string Canon(const M& m)
{
    const auto bytes = EncodeControl(ControlMessage(m));  // throws on invalid values
    return std::string(bytes.begin(), bytes.end());
}
std::string Bytes(const std::vector<uint8_t>& v) { return std::string(v.begin(), v.end()); }

bool ValidPeer(const AuthenticatedPeer& p) { return p.node && p.boot && cd::ValidRole(p.role); }
bool ValidId(const RegistryRequestId& id) { return (id.hi | id.lo) != 0; }
bool PolicyAllows(const PolicyRow& p, int role) { return p.exists && p.enabled && p.role == role; }
int RoleOf(ControlRole r) { return int(r); }
constexpr int kMapRole = int(ControlRole::Map);

// Same RequestId must mean the same authenticated caller, operation and canonical content.
bool SameRequest(const LogRow& log, const AuthenticatedPeer& p, ControlType type, const std::string& request)
{
    return log.node == p.node && log.boot == p.boot && log.role == RoleOf(p.role) && log.messageType == int(type) &&
           log.request == request;
}

LogRow MakeLog(const RegistryRequestId& id, const AuthenticatedPeer& p, ControlType type, const std::string& request,
               WireStatus status, const std::string& response)
{
    LogRow l;
    l.exists = true;
    l.hi = id.hi; l.lo = id.lo; l.node = p.node; l.boot = p.boot; l.role = RoleOf(p.role);
    l.messageType = int(type); l.status = int(status);
    l.request = request; l.response = response;
    return l;
}

uint32_t RemainingMs(int64_t expires, int64_t now)
{
    const int64_t left = expires - now;
    if (left <= 0) return 0;
    return left > int64_t(std::numeric_limits<uint32_t>::max()) ? std::numeric_limits<uint32_t>::max() : uint32_t(left);
}

RegisterNodeResult RegRefuse(WireStatus s) { return RegisterNodeResult{s, std::nullopt}; }

} // namespace

// ---------------------------------------------------------------- Register

RegisterNodeResult RegistryEngine::Register(const AuthenticatedPeer& peer, const RegistryRequestId& id, const RegisterNode& msg)
{
    try { return DoRegister(peer, id, msg); } catch (...) { return RegRefuse(WireStatus::RetryLater); }
}

RegisterNodeResult RegistryEngine::DoRegister(const AuthenticatedPeer& peer, const RegistryRequestId& id, const RegisterNode& msg)
{
    if (!ValidPeer(peer) || !ValidId(id) || !cd::Valid(msg)) return RegRefuse(WireStatus::InvalidInput);
    if (msg.role != peer.role) return RegRefuse(WireStatus::Unauthorized);
    const std::string request = Canon(msg);
    const auto retry = RegRefuse(WireStatus::RetryLater);

    RegistryTx& t = Tx();
    Guard g(t);
    if (!g.Begin()) return retry;
    // Node row EXCLUSIVE first (lock order); policy/admin changes take the same lock.
    std::vector<NodeRow> nodes;
    if (!t.LockNodes({peer.node}, true, nodes)) return retry;
    const NodeRow& n = nodes[0];
    if (!n.exists) return RegRefuse(WireStatus::Unauthorized);  // no deployment policy for this node
    PolicyRow policy;
    if (!t.ReadPolicy(peer.node, policy)) return retry;
    LogRow log;
    if (!t.ReadLog(id.hi, id.lo, log)) return retry;

    if (log.exists) {
        if (!SameRequest(log, peer, ControlType::RegisterNode, request)) return RegRefuse(WireStatus::Conflict);
        // Historical success never reactivates anything: the caller must STILL be the active registration.
        if (!PolicyAllows(policy, RoleOf(peer.role))) return RegRefuse(WireStatus::Unauthorized);
        ControlMessage prev;
        if (!DecodeControl(uint16_t(ControlType::RegisterNodeResult),
                           std::vector<uint8_t>(log.response.begin(), log.response.end()), prev))
            return retry;
        const auto& r = std::get<RegisterNodeResult>(prev);
        if (r.status != WireStatus::Ok || n.activeBoot != peer.boot || n.registrationEpoch != *r.registrationEpoch)
            return RegRefuse(WireStatus::StaleEpoch);
        return g.Commit() ? r : retry;
    }

    if (!PolicyAllows(policy, RoleOf(peer.role))) return RegRefuse(WireStatus::Unauthorized);

    // Same active boot: identical registration -> current epoch, no new generation; different data -> Conflict.
    if (n.activeBoot == peer.boot && n.registrationEpoch != 0) {
        if (n.registerPayload != request || n.role != RoleOf(peer.role)) return RegRefuse(WireStatus::Conflict);
        RegisterNodeResult ok{WireStatus::Ok, n.registrationEpoch};
        if (!t.InsertLog(MakeLog(id, peer, ControlType::RegisterNode, request, WireStatus::Ok, Canon(ok)))) return retry;
        return g.Commit() ? ok : retry;
    }

    // A boot that was ever admitted and is not active is retired forever.
    bool known = false;
    if (!t.BootKnown(peer.node, peer.boot, known)) return retry;
    if (known) return RegRefuse(WireStatus::StaleEpoch);

    AdmissionRow a;
    if (!t.ReadAdmission(peer.node, peer.boot, a)) return retry;
    int64_t now = 0;
    if (!t.Now(now)) return retry;  // after every lock this decision depends on
    if (!a.exists || a.consumed || a.role != RoleOf(peer.role) || a.expiresDbMs <= now)
        return RegRefuse(WireStatus::Unauthorized);
    // Admission bound to the epoch expected at issue time: a delayed older admission cannot retire a newer boot.
    if (a.expectedEpoch != n.registrationEpoch) return RegRefuse(WireStatus::StaleEpoch);
    if (n.registrationEpoch >= kMaxCounter) return RegRefuse(WireStatus::Conflict);  // epoch space exhausted
    const uint64_t epoch = n.registrationEpoch + 1;

    // Lock order inside: boots/admissions, then world_regions, then region_ready_proof.
    if (n.activeBoot && !t.RetireBoot(peer.node, n.activeBoot, now)) return retry;
    if (!t.InsertBoot(peer.node, peer.boot, epoch, now)) return retry;
    bool consumed = false;
    if (!t.ConsumeAdmission(peer.node, peer.boot, n.registrationEpoch, epoch, consumed)) return retry;
    if (!consumed) return RegRefuse(WireStatus::StaleEpoch);  // CAS lost (cannot happen under the node lock)
    // Immediate revocation of the old boot, committed atomically with the new registration.
    if (n.activeBoot && !t.RevokeBoot(peer.node, n.activeBoot)) return retry;
    if (!t.SetRegistration(peer.node, peer.boot, epoch, RoleOf(peer.role), Bytes(cd::EndpointBytes(msg.endpoint)),
                           msg.capacity, request))
        return retry;
    RegisterNodeResult ok{WireStatus::Ok, epoch};
    if (!t.InsertLog(MakeLog(id, peer, ControlType::RegisterNode, request, WireStatus::Ok, Canon(ok)))) return retry;
    return g.Commit() ? ok : retry;
}

// ---------------------------------------------------------------- Heartbeat

HeartbeatResult RegistryEngine::Heartbeat(const AuthenticatedPeer& peer, const RegistryRequestId& id, const services::Heartbeat& msg)
{
    try { return DoHeartbeat(peer, id, msg); } catch (...) { return HeartbeatResult{WireStatus::RetryLater}; }
}

HeartbeatResult RegistryEngine::DoHeartbeat(const AuthenticatedPeer& peer, const RegistryRequestId& id, const services::Heartbeat& msg)
{
    if (!ValidPeer(peer) || !ValidId(id) || !cd::Valid(msg) || msg.counter > kMaxCounter || msg.registrationEpoch > kMaxCounter)
        return HeartbeatResult{WireStatus::InvalidInput};
    const std::string request = Canon(msg);
    const HeartbeatResult retry{WireStatus::RetryLater};

    RegistryTx& t = Tx();
    Guard g(t);
    if (!g.Begin()) return retry;
    std::vector<NodeRow> nodes;
    if (!t.LockNodes({peer.node}, true, nodes)) return retry;
    const NodeRow& n = nodes[0];
    PolicyRow policy;
    if (!t.ReadPolicy(peer.node, policy)) return retry;
    // Current registration FIRST, also for replays.
    if (!n.exists || !PolicyAllows(policy, RoleOf(peer.role)) || n.role != RoleOf(peer.role))
        return HeartbeatResult{WireStatus::Unauthorized};
    if (n.registrationEpoch == 0 || n.activeBoot != peer.boot || n.registrationEpoch != msg.registrationEpoch)
        return HeartbeatResult{WireStatus::StaleEpoch};

    LogRow log;
    if (!t.ReadLog(id.hi, id.lo, log)) return retry;
    if (log.exists) {
        if (!SameRequest(log, peer, ControlType::Heartbeat, request)) return HeartbeatResult{WireStatus::Conflict};
        return g.Commit() ? HeartbeatResult{WireStatus(log.status)} : retry;  // replay: no state change
    }
    if (msg.counter < n.lastCounter) return HeartbeatResult{WireStatus::Conflict};
    if (msg.counter == n.lastCounter) {
        // Same counter: only the identical payload is the original success; nothing (health time included) changes.
        if (n.lastHeartbeatPayload != request) return HeartbeatResult{WireStatus::Conflict};
        // The new RequestId is still recorded (fingerprint binding), but no node state is touched.
        const HeartbeatResult ok{WireStatus::Ok};
        if (!t.InsertLog(MakeLog(id, peer, ControlType::Heartbeat, request, WireStatus::Ok, Canon(ok)))) return retry;
        return g.Commit() ? ok : retry;
    }
    int64_t now = 0;
    if (!t.Now(now)) return retry;
    if (!t.UpdateHeartbeat(peer.node, msg, request, now)) return retry;
    const HeartbeatResult ok{WireStatus::Ok};
    if (!t.InsertLog(MakeLog(id, peer, ControlType::Heartbeat, request, WireStatus::Ok, Canon(ok)))) return retry;
    return g.Commit() ? ok : retry;
}

// ---------------------------------------------------------------- Resolve

ResolveRegionResult RegistryEngine::Resolve(const AuthenticatedPeer& peer, const RegistryRequestId& id, uint64_t registrationEpoch,
                                            const ResolveRegion& msg)
{
    try { return DoResolve(peer, id, registrationEpoch, msg); }
    catch (...) {
        ResolveRegionResult r;
        r.status = WireStatus::RetryLater;
        r.region = msg.region;
        return r;
    }
}

ResolveRegionResult RegistryEngine::DoResolve(const AuthenticatedPeer& peer, const RegistryRequestId& id, uint64_t registrationEpoch,
                                              const ResolveRegion& msg)
{
    const auto refuse = [&](WireStatus s) {
        ResolveRegionResult r;
        r.status = s;
        r.region = msg.region;
        return r;
    };
    if (!ValidPeer(peer) || !ValidId(id) || !cd::Valid(msg) || registrationEpoch == 0 || registrationEpoch > kMaxCounter)
        return refuse(WireStatus::InvalidInput);
    const std::string request = Canon(msg);
    const RegionKey key{msg.region.world, msg.region.map, msg.region.region};

    RegistryTx& t = Tx();
    Guard g(t);
    if (!g.Begin()) return refuse(WireStatus::RetryLater);
    // Unlocked peek to learn the owner, so both node rows can be locked first in key order (lock order).
    LeaseRow peek;
    if (!t.ReadLease(key, false, peek)) return refuse(WireStatus::RetryLater);
    std::vector<uint64_t> ids{peer.node};
    if (peek.exists && peek.node && peek.node != peer.node) ids.push_back(peek.node);
    std::sort(ids.begin(), ids.end());
    std::vector<NodeRow> nodes;
    if (!t.LockNodes(ids, false, nodes)) return refuse(WireStatus::RetryLater);
    const auto nodeOf = [&](uint64_t node) -> const NodeRow* {
        for (size_t i = 0; i < ids.size(); i++)
            if (ids[i] == node) return &nodes[i];
        return nullptr;
    };

    // Caller's CURRENT registration, before anything else (including RequestId replays).
    const NodeRow* caller = nodeOf(peer.node);
    PolicyRow callerPolicy;
    if (!t.ReadPolicy(peer.node, callerPolicy)) return refuse(WireStatus::RetryLater);
    if (!caller->exists || !PolicyAllows(callerPolicy, RoleOf(peer.role)) || caller->role != RoleOf(peer.role))
        return refuse(WireStatus::Unauthorized);
    if (caller->registrationEpoch == 0 || caller->activeBoot != peer.boot || caller->registrationEpoch != registrationEpoch)
        return refuse(WireStatus::StaleEpoch);

    // RequestId dedup is ONLY for conflict detection: the answer is always recomputed from current state.
    LogRow log;
    if (!t.ReadLog(id.hi, id.lo, log)) return refuse(WireStatus::RetryLater);
    if (log.exists && !SameRequest(log, peer, ControlType::ResolveRegion, request)) return refuse(WireStatus::Conflict);

    ResolveRegionResult result = refuse(WireStatus::RetryLater);
    int64_t routeLeaseExpiry = 0, routeProofExpiry = 0, routeHeartbeatMs = 0;
    [&] {
        LeaseRow lease;
        if (!t.ReadLease(key, true, lease)) return;
        if (!lease.exists || lease.node == 0 || lease.epoch == 0) { result = refuse(WireStatus::NotFound); return; }
        if (lease.node != peek.node) return;  // owner changed between peek and lock: RetryLater
        ProofRow proof;
        if (!t.ReadProof(key, true, proof)) return;
        int64_t now = 0;
        if (!t.Now(now)) return;  // fresh DB clock after every lock
        const NodeRow* owner = nodeOf(lease.node);
        PolicyRow ownerPolicy;
        if (!owner || !t.ReadPolicy(lease.node, ownerPolicy)) return;
        if (!owner->exists || !PolicyAllows(ownerPolicy, kMapRole) || owner->role != kMapRole) return;
        if (owner->activeBoot != lease.boot || owner->registrationEpoch == 0) return;  // lease of a retired boot
        if (lease.expiresDbMs <= now) return;                                          // lease expired / revoked
        if (owner->draining || !owner->ready) return;                                  // not taking assignments
        if (owner->lastHeartbeatDbMs <= 0 || now - owner->lastHeartbeatDbMs >= int64_t(options_.heartbeatFreshMs)) return;
        // Ready proof of exactly this owner epoch and registration, still valid.
        if (!proof.exists || proof.ownerNode != lease.node || proof.ownerBoot != lease.boot ||
            proof.ownerEpoch != lease.epoch || proof.registrationEpoch != owner->registrationEpoch || proof.expiresDbMs <= now)
            return;
        // Endpoint from the SAME active registration as the lease owner (never spliced across boots).
        ControlMessage reg;
        if (!DecodeControl(uint16_t(ControlType::RegisterNode),
                           std::vector<uint8_t>(owner->registerPayload.begin(), owner->registerPayload.end()), reg))
            return;
        const uint32_t leaseLeft = RemainingMs(lease.expiresDbMs, now), proofLeft = RemainingMs(proof.expiresDbMs, now);
        if (!leaseLeft || !proofLeft) return;
        result.status = WireStatus::Ok;
        result.ownerNode = lease.node;
        result.ownerBoot = lease.boot;
        result.ownerEpoch = lease.epoch;
        result.committedSequence = lease.committedSeq;
        result.endpoint = std::get<RegisterNode>(reg).endpoint;
        result.ready = true;
        result.leaseRemainingMs = leaseLeft;
        result.proofRemainingMs = proofLeft;
        routeLeaseExpiry = lease.expiresDbMs;
        routeProofExpiry = proof.expiresDbMs;
        routeHeartbeatMs = owner->lastHeartbeatDbMs;
    }();
    if (!log.exists &&
        !t.InsertLog(MakeLog(id, peer, ControlType::ResolveRegion, request, result.status, Canon(result))))
        return refuse(WireStatus::RetryLater);
    if (result.status == WireStatus::Ok) {
        // A concurrent uncommitted RequestId insert can make InsertLog wait even though all route rows
        // are already locked. Recheck time after this final write; node/lease/proof values remain protected.
        int64_t now = 0;
        if (!t.Now(now) || routeLeaseExpiry <= now || routeProofExpiry <= now ||
            now - routeHeartbeatMs >= int64_t(options_.heartbeatFreshMs))
            return refuse(WireStatus::RetryLater);  // rolls back our log insert too
        result.leaseRemainingMs = RemainingMs(routeLeaseExpiry, now);
        result.proofRemainingMs = RemainingMs(routeProofExpiry, now);
        // Resolve logs bind only the fingerprint, never a replayable route; their historical response
        // is deliberately ignored above. Every successful response uses these freshly computed TTLs.
    }
    return g.Commit() ? result : refuse(WireStatus::RetryLater);
}

// ---------------------------------------------------------------- trusted operations

WErr RegistryEngine::SetPolicy(uint64_t node, ControlRole role, bool enabled)
{
    if (node == 0 || !cd::ValidRole(role)) return WErr::InvalidInput;
    RegistryTx& t = Tx();
    Guard g(t);
    if (!g.Begin()) return t.OwnershipLost() ? WErr::OwnershipLost : WErr::Io;
    std::vector<NodeRow> nodes;
    if (!t.EnsureNode(node) || !t.LockNodes({node}, true, nodes) || !nodes[0].exists) return WErr::Io;
    if (!t.WritePolicy(node, RoleOf(role), enabled)) return WErr::Io;
    // Disabling, or changing the role away from the registered one, revokes the active boot immediately.
    if (nodes[0].activeBoot && (!enabled || nodes[0].role != RoleOf(role)) && !t.RevokeBoot(node, nodes[0].activeBoot))
        return WErr::Io;
    return g.Commit() ? WErr::Ok : WErr::Io;
}

WErr RegistryEngine::IssueAdmission(uint64_t node, uint64_t boot, uint64_t grantId, ControlRole role,
                                    uint64_t expectedRegistrationEpoch, uint32_t ttlMs)
{
    if (!node || !boot || !grantId || grantId > kMaxCounter || !cd::ValidRole(role) || expectedRegistrationEpoch > kMaxCounter ||
        ttlMs == 0 || ttlMs > kMaxAdmissionTtlMs)
        return WErr::InvalidInput;
    RegistryTx& t = Tx();
    Guard g(t);
    if (!g.Begin()) return t.OwnershipLost() ? WErr::OwnershipLost : WErr::Io;
    std::vector<NodeRow> nodes;
    if (!t.LockNodes({node}, true, nodes)) return WErr::Io;
    if (!nodes[0].exists) return WErr::NotFound;
    int64_t now = 0, expires = 0;
    if (!t.Now(now)) return WErr::Io;
    // Fail closed before the write: no zero/negative clock, no signed overflow, never a saturated grant.
    if (!persist::expiry::CheckedExpiry(now, ttlMs, kMaxAdmissionTtlMs, expires)) return WErr::Io;
    bool duplicate = false;
    if (!t.InsertAdmission(node, boot, grantId, RoleOf(role), expectedRegistrationEpoch, expires, duplicate))
        return duplicate ? WErr::Conflict : WErr::Io;
    return g.Commit() ? WErr::Ok : WErr::Io;
}

WErr RegistryEngine::PublishReadyProof(const Fence& f, uint64_t registrationEpoch, uint64_t replayedThrough, uint32_t ttlMs)
{
    if (!f.region.world || !f.region.map || !f.region.region || !f.owner.node || !f.owner.boot || !f.epoch ||
        f.epoch > kMaxCounter || !registrationEpoch || registrationEpoch > kMaxCounter || replayedThrough > kMaxCounter ||
        ttlMs == 0 || ttlMs > detail::kMaxTtlMs)
        return WErr::InvalidInput;
    RegistryTx& t = Tx();
    Guard g(t);
    if (!g.Begin()) return t.OwnershipLost() ? WErr::OwnershipLost : WErr::Io;
    // Lock order: registry_nodes (SHARE) -> world_regions (SHARE) -> region_ready_proof.
    std::vector<NodeRow> nodes;
    if (!t.LockNodes({f.owner.node}, false, nodes)) return WErr::Io;
    const NodeRow& n = nodes[0];
    PolicyRow policy;
    if (!t.ReadPolicy(f.owner.node, policy)) return WErr::Io;
    if (!n.exists || !PolicyAllows(policy, kMapRole) || n.role != kMapRole || n.activeBoot != f.owner.boot)
        return WErr::NotOwner;
    if (n.registrationEpoch != registrationEpoch) return WErr::StaleEpoch;
    LeaseRow lease;
    if (!t.ReadLease(f.region, true, lease)) return WErr::Io;
    if (!lease.exists || lease.node != f.owner.node || lease.boot != f.owner.boot) return WErr::NotOwner;
    if (lease.epoch != f.epoch) return WErr::StaleEpoch;
    int64_t now = 0, proofExpires = 0;
    if (!t.Now(now)) return WErr::Io;
    // Fail closed before the write: no zero/negative clock, no signed overflow, never a saturated proof.
    if (!persist::expiry::CheckedExpiry(now, ttlMs, detail::kMaxTtlMs, proofExpires)) return WErr::Io;
    if (lease.expiresDbMs <= now) return WErr::ExpiredLease;
    if (replayedThrough > lease.committedSeq) return WErr::InvalidInput;  // cannot have replayed the future
    bool foreign = false;
    if (!t.ForeignEventsAfter(f.region, replayedThrough, f.epoch, foreign)) return WErr::Io;
    if (foreign) return WErr::Conflict;  // recovery barrier (older epochs' events) not reached
    ProofRow p;
    p.exists = true;
    p.ownerNode = f.owner.node; p.ownerBoot = f.owner.boot; p.ownerEpoch = f.epoch;
    p.registrationEpoch = registrationEpoch; p.replayedThrough = replayedThrough;
    p.expiresDbMs = std::min<int64_t>(proofExpires, lease.expiresDbMs);
    if (!t.UpsertProof(f.region, p)) return WErr::Io;
    // The proof row (or its INSERT/UPDATE trigger) may have blocked after the earlier clock read.
    // Never commit a successful publication whose lease or newly written proof already expired.
    if (!t.Now(now)) return WErr::Io;
    if (lease.expiresDbMs <= now || p.expiresDbMs <= now) return WErr::ExpiredLease;
    return g.Commit() ? WErr::Ok : WErr::Io;
}

} // namespace mmo::store::registry
