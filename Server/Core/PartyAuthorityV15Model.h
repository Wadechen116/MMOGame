// PartyAuthorityV15Model: a PURE in-memory reference model of the peer-authorized PartyAuthority DAL, schema v15
// (.claude/proposals/peer-auth-dal-v15-R5.1.md, "R5.1"). It is the oracle the future SQLite/PG v15 DAL is
// differentially tested against. No I/O, no DB, no threads, no globals, no throw; time and entropy are injected.
//
// What is modelled (one "transaction" = one attempt on a private copy of the whole State; success swaps it in,
// every refusal / restart / Io discards it, so a refusal never leaves a partial write):
//   context  registry (node -> active boot, role, registration epoch), policy (enabled, role), characters, leases
//            (owner, epoch, expires, party_epoch / party_end marker W1/W2 of R5.1 §7.1), transfer tickets
//            (state, expires, finalize_by, ended), plus fixture lease writers (Acquire/Renew/Release/RevokeBoot/
//            TransferIn/Claim/SetPolicy) that keep W1 exactly as R5.1 §7.1 requires.
//   party    the v14 PartyAuthorityCore lifecycle rules (re-implemented on the same partyauth types; a differential
//            test against PartyAuthorityCore proves equality where v15 does not change behaviour) plus
//            pending_election, the random election (§9.5), GEN-1 / GEN-2 (§9.5.1), dedupe keyed by
//            (actor, presenceSeq, requestId).
//   presence tombstone / online / offline / unbound, presence_seq, binding, offline_since, logout_intent (§6.2).
//   ops      the seven mutations (§5.1), FinalizeLoginPresence (§5.2), FinalizeTransferWithPresence (§5.3),
//            AuthorizeGrant / AuthorizeBoundDelivery (§5.4), RecordLogoutIntent (§9.2.1),
//            ReleasePresenceAndLease (§9.2, R5.1 order), SweepExpiredBindings (§9.6).
// Two clocks per transaction: now_d (decision, first read) and now_f (FC/FR, last read before commit). Lock waits are
// instantaneous in the model; the planner set + validation + bounded restart (§8.3) is modelled with a test hook
// that may change the committed state between "plan" and "lock".
// Not modelled (see the report / tests): SQL lock modes, deadlocks, G6 grant re-planning (no concurrency here).
#pragma once

#include "PartyAuthorityCore.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace mmo::core::partyauth::v15 {

// ---- Result codes 27..36 (appended after SessionMismatch = 26, R5.1 §4.1) on the existing partyauth::Result type.
constexpr Result kPeerUnauthorized = static_cast<Result>(27);
constexpr Result kNoCharacter = static_cast<Result>(28);
constexpr Result kLeaseNotOwner = static_cast<Result>(29);
constexpr Result kLeaseExpired = static_cast<Result>(30);
constexpr Result kBindingMismatch = static_cast<Result>(31);
constexpr Result kSenderUnbound = static_cast<Result>(32);
constexpr Result kRecipientUnbound = static_cast<Result>(33);
constexpr Result kLeaderPending = static_cast<Result>(34);
constexpr Result kTargetUnbound = static_cast<Result>(35);
constexpr Result kTransferDeadline = static_cast<Result>(36);
// The v15 dedupe CHECK: result BETWEEN 0 AND 26 OR result IN (34, 35).
inline bool RecordableResult(Result r)
{
    const auto v = static_cast<uint8_t>(r);
    return v <= 26 || v == 34 || v == 35;
}

constexpr uint8_t kRoleMap = 3;     // SocialStore.h:64
constexpr uint8_t kRoleSocial = 4;
constexpr int64_t kDefaultGraceMs = 300000;
constexpr int64_t kMinGraceMs = 1;
constexpr int64_t kMaxGraceMs = 300000;
constexpr int64_t kTransferFinalizeWindowMs = 30000;    // GameStore.h:138 (mirrored by hand; not static_asserted)
constexpr int64_t kMaxTransferTicketTtlMs = 600000;     // GameStore.h:136
constexpr int64_t kDefaultLeaseTtlMs = 30000;           // CharacterLease.h:24
constexpr uint64_t kMaxLeaseEpoch = 0x7fffffffffffffffULL;  // CharacterLeaseRules.h:11
constexpr int kMaxAttempts = 3;                         // §8.3 step 5
constexpr int kMaxDraws = 16;                           // §9.5 step 3
constexpr uint32_t kMaxSweepLimit = 64;                 // §9.6

int64_t ClampGraceMs(int64_t ms);  // 1..300000

struct PresenceReceipt;
struct BoundGrantDecision;
// Shape invariants of returned DTOs. The model checks them before returning (a violation would return Io, never
// a malformed DTO); tests assert them on every returned value.
//   receipt: non-Ok -> {seq 0, replayed 0, graceExpiredLeave 0}; Ok -> seq > 0; never (replayed && graceExpiredLeave).
//   grant:   non-Ok -> grant all zero; Ok -> party > 0, generation > 0, ids > 0, every side field non-zero.
bool ValidReceipt(const PresenceReceipt& r);
bool ValidGrantDecision(const BoundGrantDecision& d, CharId sender, CharId recipient);

// ---- injected inputs
class IDbClock {
public:
    virtual ~IDbClock() = default;
    virtual int64_t Now() = 0;  // DB clock ms; assumed non-decreasing
};
class IElectionEntropy {
public:
    virtual ~IElectionEntropy() = default;
    virtual bool Next64(uint64_t& out) = 0;  // false = entropy failure (-> Io)
};

// ---- DTOs (R5.1 §3)
struct PeerIdentity {
    uint64_t node = 0, boot = 0;
    bool operator==(const PeerIdentity& o) const { return node == o.node && boot == o.boot; }
};
struct ActorBinding {
    CharId actor = 0;
    uint64_t leaseEpoch = 0, sessionGeneration = 0, presenceSeq = 0;
};
struct MutationAuth {
    PeerIdentity map;
    ActorBinding who;
    uint64_t requestId = 0;
};
struct PresenceClaim {
    PeerIdentity map;
    CharId who = 0;
    uint64_t leaseEpoch = 0, sessionGeneration = 0;
};
struct PresenceReceipt {
    Result result = Result::Ok;
    uint64_t presenceSeq = 0;
    bool replayed = false;
    bool graceExpiredLeave = false;
    bool operator==(const PresenceReceipt& o) const
    {
        return result == o.result && presenceSeq == o.presenceSeq && replayed == o.replayed &&
               graceExpiredLeave == o.graceExpiredLeave;
    }
};
struct TransferFence {
    CharId character = 0;
    PeerIdentity owner;
    uint64_t epoch = 0;
};
struct BoundGrantParty {
    CharId id = 0;
    uint64_t membershipEpoch = 0, node = 0, boot = 0, leaseEpoch = 0, presenceSeq = 0;
    bool operator==(const BoundGrantParty& o) const
    {
        return id == o.id && membershipEpoch == o.membershipEpoch && node == o.node && boot == o.boot &&
               leaseEpoch == o.leaseEpoch && presenceSeq == o.presenceSeq;
    }
};
struct BoundGrant {
    PartyId party = 0;
    uint64_t partyGeneration = 0;
    BoundGrantParty sender, recipient;
    bool operator==(const BoundGrant& o) const
    {
        return party == o.party && partyGeneration == o.partyGeneration && sender == o.sender && recipient == o.recipient;
    }
};
struct BoundGrantDecision {
    Result result = Result::Ok;
    BoundGrant grant;  // valid only when Ok
};
enum class ReleaseMode : uint8_t { Leave, Offline };
enum class Status : uint8_t { Ok, InvalidInput, Io };
template <class T> struct PaResult {
    Status status = Status::Ok;
    T value{};
};
struct SweepReport {
    Result result = Result::Ok;  // PeerUnauthorized when the calling peer is not an allowed Map
    uint32_t examined = 0, markedOffline = 0, left = 0, tombstoned = 0, skipped = 0, integrity = 0, exhausted = 0;
    bool operator==(const SweepReport& o) const
    {
        return result == o.result && examined == o.examined && markedOffline == o.markedOffline && left == o.left &&
               tombstoned == o.tombstoned && skipped == o.skipped && integrity == o.integrity && exhausted == o.exhausted;
    }
};

// ---- stored rows
struct RegistryRow {
    uint64_t activeBoot = 0;
    uint8_t role = 0;
    uint64_t registrationEpoch = 0;
    bool operator==(const RegistryRow& o) const
    {
        return activeBoot == o.activeBoot && role == o.role && registrationEpoch == o.registrationEpoch;
    }
};
struct PolicyRow {
    bool enabled = false;
    uint8_t role = 0;
    bool operator==(const PolicyRow& o) const { return enabled == o.enabled && role == o.role; }
};
struct LeaseRow {
    uint64_t ownerNode = 0, ownerBoot = 0, epoch = 0;
    int64_t expiresDbMs = 0;
    uint64_t partyEpoch = 0;   // lease epoch of the last finalized binding (W2)
    int64_t partyEndDbMs = 0;  // first end of that binding (W1, set once); 0 = not ended
    bool operator==(const LeaseRow& o) const
    {
        return ownerNode == o.ownerNode && ownerBoot == o.ownerBoot && epoch == o.epoch && expiresDbMs == o.expiresDbMs &&
               partyEpoch == o.partyEpoch && partyEndDbMs == o.partyEndDbMs;
    }
};
enum class PresenceState : uint8_t { Tombstone = 0, Online = 1, Offline = 2, Unbound = 3 };
struct PresenceRow {
    PresenceState state = PresenceState::Tombstone;
    uint64_t node = 0, boot = 0, leaseEpoch = 0;
    uint64_t sessionGen = 0;   // boot-local; inert in states 0 and 3
    uint64_t presenceSeq = 0;  // durable, never reset
    int64_t offlineSinceDbMs = 0;
    bool logoutIntent = false;
    bool operator==(const PresenceRow& o) const
    {
        return state == o.state && node == o.node && boot == o.boot && leaseEpoch == o.leaseEpoch &&
               sessionGen == o.sessionGen && presenceSeq == o.presenceSeq && offlineSinceDbMs == o.offlineSinceDbMs &&
               logoutIntent == o.logoutIntent;
    }
};
enum class TicketState : uint8_t { Issued = 0, Claimed = 1, Finalized = 2, Invalidated = 3 };
struct TicketRow {
    CharId character = 0;
    TicketState state = TicketState::Issued;
    uint64_t sourceNode = 0, sourceBoot = 0, sourceEpoch = 0;
    int64_t issuedDbMs = 0, expiresDbMs = 0, claimedDbMs = 0, finalizeByDbMs = 0, endedDbMs = 0;
    uint64_t claimAttempt = 0, claimNode = 0, claimBoot = 0, claimEpoch = 0;
    bool operator==(const TicketRow& o) const
    {
        return character == o.character && state == o.state && sourceNode == o.sourceNode &&
               sourceBoot == o.sourceBoot && sourceEpoch == o.sourceEpoch && issuedDbMs == o.issuedDbMs &&
               expiresDbMs == o.expiresDbMs && claimedDbMs == o.claimedDbMs && finalizeByDbMs == o.finalizeByDbMs &&
               endedDbMs == o.endedDbMs && claimAttempt == o.claimAttempt && claimNode == o.claimNode &&
               claimBoot == o.claimBoot && claimEpoch == o.claimEpoch;
    }
};
struct PartyRow {
    Party party;  // members[0] = structural leader; generation
    bool pendingElection = false;
    bool operator==(const PartyRow& o) const { return party == o.party && pendingElection == o.pendingElection; }
};
struct DedupeEntry {
    RequestBody body;
    Outcome outcome;
    bool operator==(const DedupeEntry& o) const { return body == o.body && outcome == o.outcome; }
};
struct DedupeTable {
    uint64_t highWater = 0;
    std::map<uint64_t, DedupeEntry> entries;
    bool operator==(const DedupeTable& o) const { return highWater == o.highWater && entries == o.entries; }
};

// The complete stored state; operator== is the "complete snapshot" comparison of the acceptance plan.
struct State {
    std::map<uint64_t, RegistryRow> registry;
    std::map<uint64_t, PolicyRow> policy;
    std::set<CharId> characters;
    std::map<CharId, LeaseRow> leases;
    std::map<CharId, PresenceRow> presence;
    std::map<uint64_t, TicketRow> tickets;  // keyed by transfer id
    std::map<PartyId, PartyRow> parties;
    std::map<CharId, PartyId> memberOf;
    std::map<CharId, PendingInvite> invites;  // keyed by target
    std::map<CharId, std::map<uint64_t, DedupeTable>> dedupe;  // actor -> presenceSeq -> table
    PartyId nextPartyId = 1;     // 0 = exhausted
    uint64_t nextInviteId = 1;   // 0 = exhausted
    uint64_t nextEpoch = 1;      // 0 = exhausted
    uint64_t nextTicketId = 1;
    bool operator==(const State& o) const
    {
        return registry == o.registry && policy == o.policy && characters == o.characters && leases == o.leases &&
               presence == o.presence && tickets == o.tickets && parties == o.parties && memberOf == o.memberOf &&
               invites == o.invites && dedupe == o.dedupe && nextPartyId == o.nextPartyId &&
               nextInviteId == o.nextInviteId && nextEpoch == o.nextEpoch && nextTicketId == o.nextTicketId;
    }
    bool operator!=(const State& o) const { return !(*this == o); }
};

// R-39 Phase 0 leader policy (2026-12-28): an offline member - including the leader - keeps its membership for the
// grace period (graceMs, default 300000). Going offline (ReleasePresenceAndLease Offline, a Reconnect that ends the
// old binding, SweepExpiredBindings marking a dead binding offline) NEVER hands off leadership. Leadership moves
// only on an explicit Delegate / Leave / logout-intent leave (unchanged §9.5 election, pending_election fallback),
// or when the leader's grace expires and the leader is released (Reconnect or Sweep, "grace-expiry leave"):
//   1. random §9.5 election among the remaining ELIGIBLE (online, live binding) members;
//   2. none eligible: the remaining member with the smallest membership epoch (earliest joined; all remaining
//      members are still members, i.e. online or within their own grace) becomes leader, deterministically,
//      without pending_election;
//   3. no remaining member: the party is deleted (disband).
// Every successor change ends the old leadership term: all invites of the party are dropped (as an election does).
// I-LEAD: unless pending_election, the structural leader Members[0] is a current member whose presence is not a
// tombstone (Online, Offline or Unbound = within grace). It no longer requires Online.
// Test-only mutants of this policy (negative controls; production always uses None).
enum class LeaderGraceMutant : uint8_t {
    None,
    HandoffOnOffline,     // old behaviour: elect a successor when the leader goes offline
    NoExpiryHandoff,      // grace-expiry leave of the leader: no successor selection (next slot silently leads)
    ILeadRequiresOnline,  // old I-LEAD: the non-pending leader must be Online
    NoGraceFilterAtExpiry,  // f62d2c3 bug: the earliest-joined fallback ignores the heir's own grace deadline
    StaleOnlineNoOrigin,    // 9b54bce bug: a stored-Online heir whose binding lease expired counts as in grace with no
                            // deadline (its grace must run from the derived §9.3 origin, i.e. the lease expiry)
};

struct ModelConfig {
    Config party;                           // inviteTtl clamped like PartyAuthorityCore
    int64_t graceMs = kDefaultGraceMs;      // partyOfflineGraceMs, clamped to 1..300000
    int64_t leaseTtlMs = kDefaultLeaseTtlMs;
    LeaderGraceMutant mutantForTest = LeaderGraceMutant::None;
};

// Fixture lease-writer results (stand-ins for GameStore errors).
enum class EnvResult : uint8_t { Ok, InvalidInput, NotFound, Held, NotOwner, Expired, Overflow, TicketInvalid,
                                 TicketConsumed, TicketExpired, AlreadyClaimed };

// §9.3 origin computation for an online presence on binding B.
enum class OriginKind : uint8_t { Live, InFlight, Origin, Integrity };
struct OriginResult {
    OriginKind kind = OriginKind::Integrity;
    int64_t origin = 0;  // OriginKind::Origin
    int64_t h = 0;       // OriginKind::InFlight: H(T)
};

class PartyAuthorityV15Model {
public:
    PartyAuthorityV15Model(IDbClock& clock, IElectionEntropy& entropy, ModelConfig cfg = {});
    const ModelConfig& GetConfig() const { return cfg_; }

    // ---- context fixtures (each reads the DB clock at most once)
    void RegisterNode(uint64_t node, uint64_t boot, uint8_t role);  // epoch + 1, policy enabled; revokes an old boot
    void SetPolicy(uint64_t node, bool enabled, uint8_t role);      // revokes the active boot on disable / role change
    void AddCharacter(CharId c) { st_.characters.insert(c); }
    EnvResult AcquireLease(CharId c, PeerIdentity owner, uint64_t* epochOut = nullptr);
    EnvResult RenewLease(CharId c, PeerIdentity owner, uint64_t epoch);
    EnvResult ReleaseLease(CharId c, PeerIdentity owner, uint64_t epoch);
    void RevokeBoot(PeerIdentity boot);
    EnvResult TransferIn(CharId c, PeerIdentity owner, uint64_t epoch, int64_t ttlMs, uint64_t* ticketOut = nullptr);
    EnvResult ClaimTicket(uint64_t ticket, uint64_t attempt, PeerIdentity claimant, uint64_t* epochOut = nullptr);
    void MigrateFromV14ForTest();  // §7.2 steps 3-6 on the current state (one clock read = M)

    // ---- v15 DAL operations
    PaResult<Outcome> Create(const MutationAuth& a, uint64_t expectedGeneration);
    PaResult<Outcome> Invite(const MutationAuth& a, uint64_t expectedGeneration, CharId target);
    PaResult<Outcome> Accept(const MutationAuth& a, uint64_t expectedGeneration, uint64_t inviteId);
    PaResult<Outcome> Decline(const MutationAuth& a, uint64_t expectedGeneration, uint64_t inviteId);
    PaResult<Outcome> Leave(const MutationAuth& a, uint64_t expectedGeneration);
    PaResult<Outcome> Kick(const MutationAuth& a, uint64_t expectedGeneration, CharId target);
    PaResult<Outcome> Delegate(const MutationAuth& a, uint64_t expectedGeneration, CharId target);
    PaResult<PresenceReceipt> FinalizeLoginPresence(const PresenceClaim& c);
    PaResult<PresenceReceipt> FinalizeTransferWithPresence(PeerIdentity map, uint64_t ticket, uint64_t attempt,
                                                           const TransferFence& fence, uint64_t sessionGeneration);
    PaResult<Outcome> RecordLogoutIntent(const MutationAuth& a);
    PaResult<Outcome> ReleasePresenceAndLease(const MutationAuth& a, ReleaseMode mode);
    PaResult<SweepReport> SweepExpiredBindings(PeerIdentity map, uint32_t limit);
    PaResult<BoundGrantDecision> AuthorizeGrant(PeerIdentity social, CharId sender, CharId recipient);
    PaResult<Result> AuthorizeBoundDelivery(PeerIdentity social, const BoundGrant& g);

    // ---- snapshot reads (never authorization evidence)
    const State& GetState() const { return st_; }
    State& MutableStateForTest() { return st_; }
    PartyId PartyOf(CharId c) const;
    const PartyRow* FindParty(PartyId p) const;
    uint64_t Generation(PartyId p) const;
    bool PendingElection(PartyId p) const;  // dedicated accessor: Party::operator== does not include it (F49)
    CharId Leader(PartyId p) const;          // structural Members[0]; 0 if no party
    const PresenceRow* PresenceOf(CharId c) const;
    const LeaseRow* LeaseOf(CharId c) const;
    const TicketRow* Ticket(uint64_t id) const;
    const PendingInvite* InviteFor(CharId target) const;
    std::size_t DedupeSize(CharId actor) const;
    std::size_t DedupeSessions(CharId actor) const;
    OriginResult ComputeOrigin(CharId c, int64_t now) const;  // §9.3 on the committed state (tests)
    bool Eligible(CharId c, int64_t now) const;              // §8.3 step 6 on the committed state (tests)
    void SetGenerationForTest(PartyId p, uint64_t g);
    // Runs between the unlocked plan read and the "lock" of every planner-set op attempt (attempt = 0, 1, 2); it may
    // change the committed state as a concurrent transaction would.
    void SetPlanHookForTest(std::function<void(int attempt)> h) { planHook_ = std::move(h); }
    // Stored-state invariants (presence CHECKs, I-TOMB, I-LEAD, I-PB, I-END*, core lifecycle, dedupe bounds).
    bool CheckInvariants(std::string* why = nullptr) const;
    int LastAttempts() const { return lastAttempts_; }  // attempts used by the last planner-set op

private:
    struct Fc;
    struct Plan;
    enum class Flow : uint8_t { Commit, Rollback, Restart, Io };

    int64_t Now() { return clock_.Now(); }
    Plan MakePlan(CharId actor, PeerIdentity peer) const;
    bool PlanHolds(const Plan& p, const State& w, CharId actor) const;
    template <class T, class Body> PaResult<T> RunTx(CharId actor, PeerIdentity peer, bool plan, Body&& body);

    // helpers on a working state
    static bool NodeAllowed(const State& w, uint64_t node, uint64_t boot, uint8_t role);
    static Result CheckFence(const State& w, CharId c, PeerIdentity owner, uint64_t epoch, int64_t now);
    static bool EligibleIn(const State& w, CharId c, int64_t now);
    static void W1(LeaseRow& l, int64_t now);
    static bool ILead(const State& w, PartyId p, bool requireOnline);
    bool ILeadAll(const State& w) const;
    static bool ApplyGen(State& w, const std::map<PartyId, PartyRow>& s0);
    static void DropBrokenInvites(State& w, std::vector<uint64_t>& dropped);
    static PartyId PartyOfIn(const State& w, CharId c);
    static OriginResult OriginIn(const State& w, CharId c, int64_t now);
    static void Retain(State& w, CharId c, uint64_t newSeq, uint64_t oldSeq);
    int64_t Deadline(int64_t origin) const;
    bool WithinGraceIn(const State& w, CharId c, int64_t now, int64_t& d) const;
    bool Elect(State& w, PartyId p, CharId departing, int64_t now, Fc& fc, std::vector<uint64_t>& dropped,
               bool graceExpiry = false);
    bool OnOffline(State& w, CharId who, int64_t now, Fc& fc, std::vector<uint64_t>& dropped);
    bool LeaveParty(State& w, CharId who, int64_t now, Fc& fc, std::vector<uint64_t>& dropped, PartyId* partyOut,
                    bool graceExpiry = false);
    Flow Reconnect(State& w, CharId who, int64_t now, Fc& fc, bool& graceExpiredLeave, Result& refusal);
    Flow CheckFc(const State& w, const Fc& fc, int64_t nowF, Result& refusal) const;
    PaResult<Outcome> Mutate(const MutationAuth& a, const RequestBody& body,
                             const std::function<Outcome(State&, int64_t, Fc&, bool&)>& exec);
    PaResult<PresenceReceipt> BindNew(State& w, CharId who, PeerIdentity map, uint64_t leaseEpoch, uint64_t sg,
                                      const std::map<PartyId, PartyRow>& s0, Fc& fc, bool graceExpiredLeave,
                                      Flow& flow, Result& refusal);

    IDbClock& clock_;
    IElectionEntropy& entropy_;
    ModelConfig cfg_;
    State st_;
    std::function<void(int)> planHook_;
    int lastAttempts_ = 0;
};

}  // namespace mmo::core::partyauth::v15
