// PartyCore: same-map party membership, classic Dekaron lifecycle. Pure and deterministic: no I/O, no clock, no
// globals, no throw. The caller passes `now` (ms) to every call that cares about time.
//
// Rules
//   Identity    Members are characterDbId (int64 > 0); ids <= 0 -> InvalidId. Membership follows the character, so a
//               reconnecting character that is still a member keeps its party. OnCharacterOffline is the only
//               removal path for a disconnect.
//   PartyId     uint32 allocated by the core, starts at 1, never 0, never reused within one PartyCore. When the
//               32-bit space is exhausted, creation is refused (IdsExhausted).
//   Size        kMaxPartySize = 7. A party always has 1..7 members. It is deleted ONLY when its last member leaves,
//               is kicked or goes offline (there is no disband at 1 member).
//   Order       Members(p) is the single source of truth for snapshot and handover order: Members(p)[0] is ALWAYS
//               the leader; the rest keep their relative join order. Delegate moves the target to the front (everyone
//               else keeps relative order, so the old leader becomes index 1). When the leader leaves or goes offline,
//               Members(p)[1] becomes leader.
//   Create      Create(actor): partyless actor -> 1-member party, actor leader. Events Joined(actor),
//               LeaderChanged(actor). Refusals: InvalidId, AlreadyInParty, CapReached (maxParties), IdsExhausted.
//   Invite      Invite(inviter, target, now). Check order (every refusal changes nothing, creates nothing):
//                 a. ids <= 0 -> InvalidId; inviter == target -> SelfTarget; inviter in a party but not its leader
//                    -> NotLeader; inviter's party has 7 -> PartyFull; target in a party -> TargetInParty; target has
//                    an unexpired invite -> InvitePending (an expired one is replaced); live invites (expired ones
//                    not counted) at maxInvites -> CapReached; inviteId space exhausted -> IdsExhausted; partyless
//                    inviter and party cap / party id space exhausted -> CapReached / IdsExhausted.
//                 b. Only then, a partyless inviter auto-creates its party (as Create: Joined + LeaderChanged events).
//                    The auto-created party stays even if the invite is later declined or expires.
//                 c. Then the invite is recorded: party = inviter's party (never 0), expiresAt = now + inviteTtlMs.
//                    Valid while now < expiresAt. Expired invites removed on the way (the replaced one, and a purge
//                    when at the cap) are reported in droppedInvites.
//               On Ok, Outcome::inviteId is the new id: u32, starts at 1, monotonic, never 0, never reused. After
//               UINT32_MAX has been issued, further invites are refused (IdsExhausted).
//   Accept      Accept(invitee, inviteId, now) / Decline(invitee, inviteId, now): only the invitee acts on its own
//               invite. No invite -> NoInvite. Current id != inviteId -> InviteMismatch, NOTHING changes. now >=
//               expiresAt -> Expired (invite removed). Accept then re-checks defensively (removing the invite):
//               invitee in a party -> TargetInParty; party gone or inviter no longer its leader -> InviteStale;
//               party full -> PartyFull. On Ok: Joined(invitee). Decline removes the invite, no events.
//   Delegate    Delegate(leader, target): actor not in a party -> NotMember; not leader -> NotLeader; target ==
//               actor -> SelfTarget; target not in the same party -> NotMember. LeaderChanged(target); the old
//               leader's pending invites are dropped (droppedInvites).
//   Leave       Leave(id): not in a party -> NotMember. Left(id). A leaving leader hands over to the next member
//               in Members() order, i.e. index 1 (LeaderChanged). The last member leaving deletes the party (Left, then Disbanded).
//   Kick        Kick(leader, target): actor not in a party -> NotMember; not leader -> NotLeader; target == actor ->
//               SelfTarget; target not in actor's party -> NotMember. Kicked(target).
//   Offline     OnCharacterOffline(id, now): as Leave when in a party (Ok, no events when not), and drops every
//               pending invite from or to that character.
//   Invites     Invariant after every op, for every pending invite: its party exists, Leader(party) == inviter, the
//               target is partyless, target != inviter. Invites that break it are dropped eagerly by the op that
//               broke it. Every invite removed by an op, other than the one an Accept/Decline acts on, is listed in
//               Outcome::droppedInvites (so the server can send InviteClosed Invalidated). PurgeExpired returns its
//               own count instead.
//   Bounds      maxParties and maxInvites (Config). At a cap the call is refused (CapReached), never grows.
//   Events      Joined, Left, Kicked, LeaderChanged, Disbanded(party, who = 0). Refusals return no events and change
//               nothing, except that Accept/Decline refusals other than NoInvite/InviteMismatch/InvalidId remove the
//               acted-on invite.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

namespace mmo::core::party {

using CharId = int64_t;
using PartyId = uint32_t;

constexpr std::size_t kMaxPartySize = 7;  // user decision 2026-12-09: up to 7 (6 fits)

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
};

enum class EventKind : uint8_t { Joined, Left, Kicked, LeaderChanged, Disbanded };

struct Event {
    EventKind kind;
    PartyId party;
    CharId who;  // 0 for Disbanded
    bool operator==(const Event& o) const { return kind == o.kind && party == o.party && who == o.who; }
};

struct Outcome {
    Result result = Result::Ok;
    std::vector<Event> events;
    uint32_t inviteId = 0;  // set by a successful Invite only
    std::vector<uint32_t> droppedInvites;  // invites removed as a side effect (ascending order not guaranteed)
};

struct Config {
    int64_t inviteTtlMs = 30000;
    std::size_t maxParties = 4096;
    std::size_t maxInvites = 4096;
};

struct PendingInvite {
    uint32_t inviteId;
    CharId inviter;
    CharId target;
    PartyId party;  // inviter's party (never 0)
    int64_t expiresAtMs;
};

class PartyCore {
public:
    explicit PartyCore(Config cfg = {}) : cfg_(cfg) {}

    Outcome Create(CharId actor);
    Outcome Invite(CharId inviter, CharId target, int64_t nowMs);
    Outcome Accept(CharId invitee, uint32_t inviteId, int64_t nowMs);
    Outcome Decline(CharId invitee, uint32_t inviteId, int64_t nowMs);
    Outcome Leave(CharId who);
    Outcome Kick(CharId leader, CharId target);
    Outcome Delegate(CharId leader, CharId target);
    Outcome OnCharacterOffline(CharId who, int64_t nowMs);
    std::size_t PurgeExpired(int64_t nowMs);  // removes expired invites, returns count

    PartyId PartyOf(CharId id) const;                 // 0 if none
    std::vector<CharId> Members(PartyId p) const;     // join order; empty if no such party
    CharId Leader(PartyId p) const;                   // 0 if no such party
    bool IsMember(PartyId p, CharId id) const;
    const PendingInvite* InviteFor(CharId target) const;
    std::size_t PartyCount() const { return parties_.size(); }
    std::size_t InviteCount() const { return invites_.size(); }
    const std::map<PartyId, std::vector<CharId>>& Parties() const { return parties_; }
    const std::map<CharId, PendingInvite>& Invites() const { return invites_; }
    PartyId NextPartyIdForTest() const { return nextId_; }
    void SetNextPartyIdForTest(PartyId id) { nextId_ = id; }
    uint32_t NextInviteIdForTest() const { return nextInviteId_; }
    void SetNextInviteIdForTest(uint32_t id) { nextInviteId_ = id; }

private:
    PartyId NewParty(CharId leader, std::vector<Event>& ev);
    void RemoveMember(PartyId p, CharId who, EventKind why, std::vector<Event>& ev);
    void DropBrokenInvites(std::vector<uint32_t>& dropped);

    Config cfg_;
    PartyId nextId_ = 1;  // 0 = exhausted
    uint32_t nextInviteId_ = 1;  // 0 = exhausted
    std::map<PartyId, std::vector<CharId>> parties_;  // [0] = leader; rest in relative join order
    std::map<CharId, PartyId> memberOf_;
    std::map<CharId, PendingInvite> invites_;  // keyed by target
};

}  // namespace mmo::core::party
