// PartyAuthorityCore: the authoritative cross-map party state machine (docs/design/cross-map-party-design.md).
// Pure and deterministic: no I/O, no DB, no network, no clock, no globals, no throw. It models the logic the future
// PartyAuthority service runs inside one transaction per call; persistence, locking and isolation are out of scope.
// Tests: tests/persistence/party_authority_core_tests.cpp. Its seeded 10k-op run is an invariant and
// self-consistency check against this core's own reads, not an independent reference model; RequestExpired is
// covered only by a unit test.
//
// Identity
//   CharId    permanent CharacterId, int64 > 0 (<= 0 -> InvalidId).
//   PartyId   int64, persistent and global: starts at 1, monotonic, never 0, never reused. After INT64_MAX has
//             been issued, creation is refused (IdsExhausted). Same for inviteId (u64) and membershipEpoch (u64):
//             a join that would need an epoch after UINT64_MAX is refused with IdsExhausted.
//   Epoch     membershipEpoch: one global u64 counter; every join (Create, auto-create, Accept) takes a NEW value.
//             Leave + rejoin of the same party therefore yields a different epoch; old epochs never come back.
//   Gen       partyGeneration: 1 on creation, +1 on every membership or leader change (join, leave, kick,
//             delegate, leader handover counts as part of the leave). Invites and presence never change it.
//
// Lifecycle (identical to party::PartyCore, see PartyCore.h): 1..7 members, Members[0] is the leader; Create;
//   Invite auto-creates the inviter's party; Delegate moves the target to the front; a leaving leader hands over to
//   Members[1]; the party is deleted when empty; invites keyed by target with exact inviteId, valid while
//   now < expiresAt; invariant: every pending invite's inviter is the leader of its party and the target is
//   partyless. Check order and refusal codes follow PartyCore. OnCharacterOffline is NOT modelled: membership is
//   persistent and the online policy is still undecided by the design.
//
// Mutation contract (Create, Invite, Accept, Decline, Leave, Kick, Delegate)
//   Each carries RequestIdentity{actor, sessionGeneration, requestId > 0} and expectedGeneration. Players restart
//   requestId at 1 on reconnect, so dedupe is keyed by (actor, sessionGeneration, requestId); the high-water mark
//   and the cache are per (actor, sessionGeneration). Order:
//     1. actor <= 0, sessionGeneration == 0 or requestId == 0 -> InvalidId (not recorded).
//     2. requestId cached in that (actor, session) table -> same op + canonical body: the stored Outcome
//        (replayed = true), nothing changes; otherwise RequestConflict. This holds even after a later session
//        change, while the old table is still kept (the current and the previous kDedupeSessionsKept-1 sessions).
//     3. sessionGeneration != the actor's current authoritative presence (or no presence) -> StaleSession, not
//        recorded: an old-session request that never ran never runs.
//     4. requestId <= that session's high-water -> RequestExpired. Otherwise the request is new: it is executed,
//        its Outcome (refusals included) is recorded, the high-water advances, and the lowest id is evicted beyond
//        kDedupePerActor (64). The body excludes nowMs (a later retry is the same request).
//   Retention follows the finalized presence generations: FinalizePresence keeps the tables of exactly the new
//   sessionGeneration and the immediately previous finalized one (even if a session never sent a request) and drops
//   everything else, so memory per actor is bounded by kDedupeSessionsKept * kDedupePerActor.
//     5. expectedGeneration is compared to the ACTOR's current party generation (0 = the actor is partyless).
//        Mismatch -> StaleGeneration, nothing changes. So Create / auto-creating Invite / Accept / Decline expect 0.
//     6. Op rules as PartyCore.
//   Time: Config::inviteTtlMs is clamped to [1, 600000]. Invite refuses nowMs < 0 or nowMs + ttl > INT64_MAX with
//   InvalidTime (no saturation), checked before any auto-create or id allocation. Accept/Decline only compare.
//   Counters: a change that would bump a partyGeneration already at UINT64_MAX is refused (IdsExhausted) before
//   any mutation; likewise a join when the epoch counter is exhausted.
//   Refusals change no membership, generation, epoch, presence or id counter. As in PartyCore, an Accept/Decline
//   refused with Expired/TargetInParty/InviteStale/PartyFull removes the acted-on (dead) invite.
//   The dedupe table is bounded per actor; the number of actors tracked is not bounded here (the DB owns retention).
//
// Presence
//   FinalizePresence(char, node, boot, sessionGen): sessionGen must be strictly greater than the current one (or
//   > 0 when none), else StaleSession. Membership and epoch are untouched (a transfer keeps the party).
//
// Delivery authorization
//   AuthorizeDelivery(Grant{party, partyGeneration, sender{id, epoch, sessionGen}, recipient{...}}) is meant to be
//   called at publish time AND at delivery time (including retries). Ok only if EVERY field exactly matches the
//   current state: both are current members, epochs equal, partyGeneration equals the current generation, and both
//   sessionGenerations equal the current presence. Any generation bump (join, leave, kick, delegate) makes older
//   grants fail closed. Check order: InvalidId, NoSuchParty, SenderNotMember, RecipientNotMember,
//   SenderEpochMismatch, RecipientEpochMismatch, StaleGeneration, NoPresence, SessionMismatch (sender, then
//   recipient). This models LOGICAL state only: it does NOT provide PostgreSQL read freshness, leases, or the
//   scope-3 Social service.
//   Kick: after a successful Kick every later AuthorizeDelivery to or from the kicked member is refused, with no
//   window. Messages authorized before the Kick and already in flight are OUT OF SCOPE here (they cannot be
//   recalled; only the delivery-time re-check bounds them).
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

namespace mmo::core::partyauth {

using CharId = int64_t;
using PartyId = int64_t;

constexpr std::size_t kMaxPartySize = 7;
constexpr std::size_t kDedupePerActor = 64;        // per (actor, session)
constexpr std::size_t kDedupeSessionsKept = 2;     // current + immediately previous finalized session per actor
constexpr int64_t kMinInviteTtlMs = 1;
constexpr int64_t kMaxInviteTtlMs = 600000;  // Config::inviteTtlMs is clamped to [1, 600000] (same rule as Ready)

enum class Result : uint8_t {
    Ok,
    InvalidId,
    SelfTarget,
    NotLeader,
    NotMember,
    TargetInParty,
    PartyFull,
    InvitePending,
    NoInvite,
    Expired,
    InviteStale,
    CapReached,
    IdsExhausted,
    InviteMismatch,
    AlreadyInParty,
    StaleGeneration,
    RequestConflict,
    RequestExpired,
    StaleSession,
    InvalidTime,
    // AuthorizeDelivery only
    NoSuchParty,
    SenderNotMember,
    RecipientNotMember,
    SenderEpochMismatch,
    RecipientEpochMismatch,
    NoPresence,
    SessionMismatch,
};

enum class Op : uint8_t { Create, Invite, Accept, Decline, Leave, Kick, Delegate };

struct RequestIdentity {
    CharId actor = 0;
    uint64_t sessionGeneration = 0;
    uint64_t requestId = 0;
};

struct GrantParty {
    CharId id = 0;
    uint64_t membershipEpoch = 0;
    uint64_t sessionGeneration = 0;
};

struct Grant {
    PartyId party = 0;
    uint64_t partyGeneration = 0;
    GrantParty sender;
    GrantParty recipient;
};

struct RequestBody {
    Op op = Op::Create;
    CharId target = 0;
    uint64_t inviteId = 0;
    uint64_t expectedGeneration = 0;
    bool operator==(const RequestBody& o) const
    {
        return op == o.op && target == o.target && inviteId == o.inviteId && expectedGeneration == o.expectedGeneration;
    }
};

struct Outcome {
    Result result = Result::Ok;
    bool replayed = false;     // set on the returned copy of a dedupe hit only
    PartyId party = 0;         // party acted on (0 if none)
    uint64_t generation = 0;   // that party's generation after the op (0 if it does not exist)
    uint64_t inviteId = 0;     // successful Invite
    uint64_t epoch = 0;        // new membershipEpoch of the joiner (Create, auto-create, Accept)
    std::vector<uint64_t> droppedInvites;
    bool operator==(const Outcome& o) const
    {
        return result == o.result && party == o.party && generation == o.generation && inviteId == o.inviteId &&
               epoch == o.epoch && droppedInvites == o.droppedInvites;
    }
};

struct Config {
    int64_t inviteTtlMs = 30000;
    std::size_t maxParties = 1 << 20;
    std::size_t maxInvites = 1 << 20;
};

struct Member {
    CharId id;
    uint64_t epoch;
    bool operator==(const Member& o) const { return id == o.id && epoch == o.epoch; }
};

struct Party {
    std::vector<Member> members;  // [0] = leader, rest in relative join order
    uint64_t generation = 0;
    bool operator==(const Party& o) const { return members == o.members && generation == o.generation; }
};

struct PendingInvite {
    uint64_t inviteId;
    CharId inviter;
    CharId target;
    PartyId party;
    int64_t expiresAtMs;
    bool operator==(const PendingInvite& o) const
    {
        return inviteId == o.inviteId && inviter == o.inviter && target == o.target && party == o.party &&
               expiresAtMs == o.expiresAtMs;
    }
};

struct Presence {
    uint32_t node = 0;
    uint64_t boot = 0;
    uint64_t sessionGeneration = 0;
    bool operator==(const Presence& o) const
    {
        return node == o.node && boot == o.boot && sessionGeneration == o.sessionGeneration;
    }
};

class PartyAuthorityCore {
public:
    explicit PartyAuthorityCore(Config cfg = {}) : cfg_(Sanitize(cfg)) {}
    const Config& GetConfig() const { return cfg_; }

    Outcome Create(RequestIdentity rq, uint64_t expectedGeneration);
    Outcome Invite(RequestIdentity rq, uint64_t expectedGeneration, CharId target, int64_t nowMs);
    Outcome Accept(RequestIdentity rq, uint64_t expectedGeneration, uint64_t inviteId, int64_t nowMs);
    Outcome Decline(RequestIdentity rq, uint64_t expectedGeneration, uint64_t inviteId, int64_t nowMs);
    Outcome Leave(RequestIdentity rq, uint64_t expectedGeneration);
    Outcome Kick(RequestIdentity rq, uint64_t expectedGeneration, CharId target);
    Outcome Delegate(RequestIdentity rq, uint64_t expectedGeneration, CharId target);

    Result FinalizePresence(CharId who, uint32_t node, uint64_t boot, uint64_t sessionGeneration);
    Result AuthorizeDelivery(const Grant& g) const;
    Grant CurrentGrant(CharId sender, CharId recipient) const;  // grant matching current state (fields 0 if absent)

    PartyId PartyOf(CharId id) const;  // 0 if none
    const Party* FindParty(PartyId p) const;
    uint64_t Generation(PartyId p) const;  // 0 if no such party
    uint64_t EpochOf(CharId id) const;     // 0 if partyless
    CharId Leader(PartyId p) const;        // 0 if no such party
    std::vector<CharId> Members(PartyId p) const;
    const PendingInvite* InviteFor(CharId target) const;
    const Presence* PresenceOf(CharId id) const;
    const std::map<PartyId, Party>& Parties() const { return parties_; }
    const std::map<CharId, PendingInvite>& Invites() const { return invites_; }
    const std::map<CharId, Presence>& Presences() const { return presence_; }
    std::size_t DedupeSize(CharId actor) const;          // entries over all kept sessions
    std::size_t DedupeSessions(CharId actor) const;      // session tables kept

    PartyId NextPartyId() const { return nextPartyId_; }
    uint64_t NextInviteId() const { return nextInviteId_; }
    uint64_t NextEpoch() const { return nextEpoch_; }
    void SetNextPartyIdForTest(PartyId id) { nextPartyId_ = id; }
    void SetNextInviteIdForTest(uint64_t id) { nextInviteId_ = id; }
    void SetNextEpochForTest(uint64_t e) { nextEpoch_ = e; }
    void SetGenerationForTest(PartyId p, uint64_t g);

private:
    struct DedupeEntry {
        RequestBody body;
        Outcome outcome;
    };
    struct ActorDedupe {
        uint64_t highWater = 0;
        std::map<uint64_t, DedupeEntry> entries;  // at most kDedupePerActor, lowest id evicted first
    };

    template <class F> Outcome Run(RequestIdentity rq, const RequestBody& body, F&& exec);
    static Config Sanitize(Config c);
    bool GenExhausted(PartyId p) const;
    uint64_t ActorGen(CharId actor) const;
    void NewParty(CharId leader, Outcome& o);
    void AddMember(PartyId p, CharId who, Outcome& o);
    void RemoveMember(PartyId p, CharId who);
    void DropBrokenInvites(std::vector<uint64_t>& dropped);
    Outcome Done(PartyId p, Outcome o) const;

    Config cfg_;
    PartyId nextPartyId_ = 1;    // 0 = exhausted
    uint64_t nextInviteId_ = 1;  // 0 = exhausted
    uint64_t nextEpoch_ = 1;     // 0 = exhausted
    std::map<PartyId, Party> parties_;
    std::map<CharId, PartyId> memberOf_;
    std::map<CharId, PendingInvite> invites_;  // keyed by target
    std::map<CharId, Presence> presence_;
    std::map<CharId, std::map<uint64_t, ActorDedupe>> dedupe_;  // actor -> sessionGeneration -> table
};

}  // namespace mmo::core::partyauth
