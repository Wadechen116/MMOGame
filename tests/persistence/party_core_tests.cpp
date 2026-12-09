// PartyCore (classic Dekaron lifecycle): every rule (positive + negative), Create, auto-create on Invite, Delegate,
// TTL boundaries, leader handover, last-leaver deletion, caps, id non-reuse, droppedInvites, reconnect, and a seeded
// randomized model test with invariants checked after every op.
#include "PartyCore.h"

#include <cstdio>
#include <map>
#include <random>
#include <set>

using namespace mmo::core::party;

static int g_pass = 0, g_fail = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static bool Has(const Outcome& o, EventKind k, CharId who)
{
    for (auto& e : o.events) if (e.kind == k && e.who == who) return true;
    return false;
}

static bool Invariants(const PartyCore& pc)
{
    std::map<CharId, int> seen;
    for (auto& [p, m] : pc.Parties()) {
        if (p == 0 || m.empty() || m.size() > kMaxPartySize) return false;
        if (pc.Leader(p) != m.front() || !pc.IsMember(p, pc.Leader(p))) return false;
        for (CharId c : m) { if (++seen[c] != 1 || pc.PartyOf(c) != p) return false; }
    }
    for (int64_t c = -1; c < 64; ++c)  // PartyOf agrees with membership (no stray PartyOf entries)
        if (pc.PartyOf(c) != 0 && !seen.count(c)) return false;
    for (auto& [t, v] : pc.Invites()) {
        if (t != v.target || v.inviter == v.target || v.party == 0) return false;
        if (pc.Members(v.party).empty() || pc.Leader(v.party) != v.inviter) return false;
        if (pc.PartyOf(v.target) != 0) return false;
    }
    return true;
}

static uint32_t CurId(const PartyCore& pc, CharId t) { auto* v = pc.InviteFor(t); return v ? v->inviteId : 0; }
static Outcome Acc(PartyCore& pc, CharId t, int64_t now) { return pc.Accept(t, CurId(pc, t), now); }
static Outcome Dec(PartyCore& pc, CharId t, int64_t now) { return pc.Decline(t, CurId(pc, t), now); }

static bool SameInvites(const std::map<CharId, PendingInvite>& a, const std::map<CharId, PendingInvite>& b)
{
    if (a.size() != b.size()) return false;
    for (auto& [t, v] : a) {
        auto it = b.find(t);
        if (it == b.end()) return false;
        const PendingInvite& w = it->second;
        if (v.inviteId != w.inviteId || v.inviter != w.inviter || v.target != w.target || v.party != w.party || v.expiresAtMs != w.expiresAtMs) return false;
    }
    return true;
}
static bool SameState(const PartyCore& a, const std::map<PartyId, std::vector<CharId>>& parties,
                      const std::map<CharId, PendingInvite>& inv, const std::map<PartyId, CharId>& leaders)
{
    if (a.Parties() != parties || !SameInvites(a.Invites(), inv)) return false;
    for (auto& [p, l] : leaders) if (a.Leader(p) != l) return false;
    return true;
}
static std::map<PartyId, CharId> Leaders(const PartyCore& pc)
{
    std::map<PartyId, CharId> r;
    for (auto& [p, m] : pc.Parties()) r[p] = pc.Leader(p);
    return r;
}
static std::set<uint32_t> Ids(const PartyCore& pc)
{
    std::set<uint32_t> r;
    for (auto& [t, v] : pc.Invites()) r.insert(v.inviteId);
    return r;
}
static std::set<uint32_t> AsSet(const std::vector<uint32_t>& v) { return { v.begin(), v.end() }; }

// Makes party {ids[0] (leader), ids[1], ...} at time 0.
static PartyId Make(PartyCore& pc, std::vector<CharId> ids)
{
    if (ids.size() == 1) pc.Create(ids[0]);
    for (std::size_t i = 1; i < ids.size(); ++i) {
        pc.Invite(ids[0], ids[i], 0);
        Acc(pc, ids[i], 0);
    }
    return pc.PartyOf(ids[0]);
}

int main()
{
    // Create: solo party, AlreadyInParty, InvalidId.
    {
        PartyCore pc({ 1000, 16, 16 });
        CHECK(pc.Create(0).result == Result::InvalidId && pc.Create(-3).result == Result::InvalidId);
        auto o = pc.Create(1);
        PartyId p = pc.PartyOf(1);
        CHECK(o.result == Result::Ok && p == 1 && pc.Leader(p) == 1 && (pc.Members(p) == std::vector<CharId>{ 1 }));
        CHECK(o.events.size() == 2 && o.events[0] == (Event{ EventKind::Joined, p, 1 }) && o.events[1] == (Event{ EventKind::LeaderChanged, p, 1 }));
        CHECK(o.droppedInvites.empty() && o.inviteId == 0);
        auto r = pc.Create(1);
        CHECK(r.result == Result::AlreadyInParty && r.events.empty() && pc.PartyCount() == 1);
        // A member (not leader) also cannot create.
        pc.Invite(1, 2, 0); Acc(pc, 2, 0);
        CHECK(pc.Create(2).result == Result::AlreadyInParty && pc.PartyCount() == 1);
        // Create drops invites to the creator and reports them.
        auto inv = pc.Invite(1, 3, 0);
        CHECK(inv.result == Result::Ok);
        auto c = pc.Create(3);
        CHECK(c.result == Result::Ok && pc.InviteFor(3) == nullptr && c.droppedInvites == std::vector<uint32_t>{ inv.inviteId });
        CHECK(pc.Leader(pc.PartyOf(3)) == 3 && pc.PartyCount() == 2);
        CHECK(Invariants(pc));
    }
    // Create caps: maxParties and party id exhaustion.
    {
        PartyCore pc({ 1000, 2, 16 });
        CHECK(pc.Create(1).result == Result::Ok && pc.Create(2).result == Result::Ok);
        auto o = pc.Create(3);
        CHECK(o.result == Result::CapReached && o.events.empty() && pc.PartyOf(3) == 0 && pc.PartyCount() == 2);
        pc.Leave(1);
        pc.SetNextPartyIdForTest(UINT32_MAX);
        CHECK(pc.Create(3).result == Result::Ok && pc.PartyOf(3) == UINT32_MAX && pc.NextPartyIdForTest() == 0);
        pc.Leave(3);
        o = pc.Create(4);
        CHECK(o.result == Result::IdsExhausted && o.events.empty() && pc.PartyOf(4) == 0);
        CHECK(Invariants(pc));
    }
    // Partyless invite auto-creates; decline / expiry keep the 1-member party.
    {
        PartyCore pc({ 1000, 16, 16 });
        auto o = pc.Invite(1, 2, 0);
        PartyId p = pc.PartyOf(1);
        CHECK(o.result == Result::Ok && o.inviteId == 1 && p == 1 && pc.Leader(p) == 1);
        CHECK(o.events.size() == 2 && Has(o, EventKind::Joined, 1) && Has(o, EventKind::LeaderChanged, 1));
        CHECK(pc.InviteFor(2)->party == p && pc.InviteFor(2)->inviter == 1);
        CHECK(Dec(pc, 2, 5).result == Result::Ok && pc.InviteCount() == 0);
        CHECK((pc.Members(p) == std::vector<CharId>{ 1 }) && pc.PartyCount() == 1);
        // Second invite from the now-leader: no new party, no events.
        o = pc.Invite(1, 3, 0);
        CHECK(o.result == Result::Ok && o.events.empty() && pc.InviteFor(3)->party == p && pc.PartyCount() == 1);
        CHECK(Acc(pc, 3, 1000).result == Result::Expired && pc.PartyOf(3) == 0);
        CHECK((pc.Members(p) == std::vector<CharId>{ 1 }));
        // Expiry by purge also keeps the party.
        pc.Invite(5, 6, 0);
        CHECK(pc.PurgeExpired(1000) == 1 && pc.PartyOf(5) != 0 && pc.Members(pc.PartyOf(5)).size() == 1);
        CHECK(Invariants(pc));
    }
    // Refused invites create nothing.
    {
        PartyCore pc({ 1000, 16, 16 });
        CHECK(pc.Invite(1, 1, 0).result == Result::SelfTarget);
        CHECK(pc.Invite(0, 2, 0).result == Result::InvalidId && pc.Invite(1, -2, 0).result == Result::InvalidId);
        CHECK(pc.PartyCount() == 0 && pc.PartyOf(1) == 0);
        Make(pc, { 2, 3 });
        auto o = pc.Invite(1, 3, 0);  // target in a party
        CHECK(o.result == Result::TargetInParty && o.events.empty() && pc.PartyOf(1) == 0 && pc.PartyCount() == 1);
        pc.Invite(2, 4, 0);
        o = pc.Invite(1, 4, 0);  // target has a pending invite
        CHECK(o.result == Result::InvitePending && pc.PartyOf(1) == 0 && pc.PartyCount() == 1);
        CHECK(pc.NextInviteIdForTest() == 3);  // refusals consume no ids
        // Full (inviter's party at 7): refused, nothing created or recorded.
        PartyId q = Make(pc, { 10, 11, 12, 13, 14, 15, 16 });
        CHECK(pc.Members(q).size() == 7);
        CHECK(pc.Invite(10, 17, 0).result == Result::PartyFull && pc.InviteFor(17) == nullptr);
        CHECK(pc.Invite(11, 17, 0).result == Result::NotLeader && pc.InviteFor(17) == nullptr);
        CHECK(Invariants(pc));
    }
    // Refused invite at caps creates nothing (party cap, invite cap, id exhaustion).
    {
        PartyCore pc({ 100, 1, 2 });
        pc.Create(1);
        auto o = pc.Invite(2, 3, 0);
        CHECK(o.result == Result::CapReached && pc.PartyOf(2) == 0 && pc.PartyCount() == 1);
        CHECK(pc.Invite(1, 3, 0).result == Result::Ok && pc.Invite(1, 4, 0).result == Result::Ok);
        CHECK(pc.Invite(1, 5, 0).result == Result::CapReached && pc.InviteCount() == 2);
        o = pc.Invite(1, 5, 100);  // all expired: replaced/purged at cap, reported
        CHECK(o.result == Result::Ok && pc.InviteCount() == 1 && AsSet(o.droppedInvites) == (std::set<uint32_t>{ 1, 2 }));
        PartyCore q({ 100, 4, 4 });
        q.SetNextInviteIdForTest(UINT32_MAX);
        CHECK(q.Invite(1, 2, 0).result == Result::Ok && q.NextInviteIdForTest() == 0);
        o = q.Invite(3, 4, 0);
        CHECK(o.result == Result::IdsExhausted && q.PartyOf(3) == 0 && q.PartyCount() == 1);
        q.SetNextPartyIdForTest(0);
        q.SetNextInviteIdForTest(50);
        o = q.Invite(3, 4, 0);
        CHECK(o.result == Result::IdsExhausted && q.PartyOf(3) == 0 && q.InviteFor(4) == nullptr && q.NextInviteIdForTest() == 50);
        CHECK(Invariants(pc) && Invariants(q));
    }
    // Basic join + one pending per target.
    {
        PartyCore pc({ 1000, 16, 16 });
        CHECK(pc.Invite(1, 2, 0).result == Result::Ok);
        CHECK(pc.Invite(3, 2, 0).result == Result::InvitePending && pc.PartyOf(3) == 0);
        CHECK(Acc(pc, 3, 0).result == Result::NoInvite && Dec(pc, 3, 0).result == Result::NoInvite);
        auto o = Acc(pc, 2, 10);
        PartyId p = pc.PartyOf(1);
        CHECK(o.result == Result::Ok && o.events.size() == 1 && Has(o, EventKind::Joined, 2) && o.droppedInvites.empty());
        CHECK((pc.Members(p) == std::vector<CharId>{ 1, 2 }) && pc.Leader(p) == 1 && pc.InviteCount() == 0);
        CHECK(pc.Invite(2, 3, 0).result == Result::NotLeader);
        CHECK(pc.Invite(4, 2, 0).result == Result::TargetInParty && pc.PartyOf(4) == 0);
        CHECK(Invariants(pc));
    }
    // Accepting an invite drops the invites TO nobody else, but a target that itself had a pending party+invites:
    // invitee 2 leads a solo party -> Accept refused (TargetInParty), since the invite was already dropped eagerly.
    {
        PartyCore pc({ 1000, 16, 16 });
        auto i1 = pc.Invite(1, 2, 0);
        auto o = pc.Invite(2, 3, 0);  // 2 auto-creates -> invite 1->2 dropped
        CHECK(o.result == Result::Ok && o.droppedInvites == std::vector<uint32_t>{ i1.inviteId });
        CHECK(pc.InviteFor(2) == nullptr && pc.Accept(2, i1.inviteId, 0).result == Result::NoInvite);
        CHECK(Invariants(pc));
    }
    // TTL boundaries at exact ms.
    {
        PartyCore pc({ 1000, 16, 16 });
        pc.Invite(1, 2, 500);
        CHECK(pc.InviteFor(2)->expiresAtMs == 1500);
        CHECK(pc.Invite(1, 2, 1499).result == Result::InvitePending);
        CHECK(Acc(pc, 2, 1500).result == Result::Expired && pc.InviteCount() == 0 && pc.PartyOf(2) == 0);
        pc.Invite(1, 2, 500);
        CHECK(Acc(pc, 2, 1499).result == Result::Ok);
        pc.Invite(1, 3, 0);
        CHECK(Dec(pc, 3, 1000).result == Result::Expired && pc.InviteCount() == 0);
        pc.Invite(1, 3, 0);
        CHECK(Dec(pc, 3, 999).result == Result::Ok);
        auto first = pc.Invite(1, 3, 0);
        auto o = pc.Invite(1, 3, 1000);  // expired invite replaced, old id reported
        CHECK(o.result == Result::Ok && o.inviteId == first.inviteId + 1 && o.droppedInvites == std::vector<uint32_t>{ first.inviteId });
        CHECK(pc.InviteFor(3)->expiresAtMs == 2000);
        CHECK(pc.PurgeExpired(1999) == 0 && pc.PurgeExpired(2000) == 1);
        CHECK(Invariants(pc));
    }
    // Fill to 7; 8th refused (invite and accept).
    {
        PartyCore pc({ 1000, 16, 16 });
        static_assert(kMaxPartySize == 7, "party size cap");
        PartyId p = Make(pc, { 1, 2, 3, 4, 5 });
        CHECK(pc.Members(p).size() == 5);
        CHECK(pc.Invite(1, 6, 0).result == Result::Ok && pc.Invite(1, 7, 0).result == Result::Ok && pc.Invite(1, 8, 0).result == Result::Ok);
        CHECK(Acc(pc, 6, 1).result == Result::Ok && pc.Members(p).size() == 6);
        CHECK(Acc(pc, 7, 1).result == Result::Ok && pc.Members(p).size() == 7);
        CHECK(Acc(pc, 8, 1).result == Result::PartyFull && pc.InviteCount() == 0 && pc.PartyOf(8) == 0);
        CHECK(pc.Invite(1, 9, 1).result == Result::PartyFull && pc.PartyOf(9) == 0);
        CHECK(pc.Members(p).size() == 7);
        // Leader leaves -> earliest joiner leads; kick down to the leader alone; the party survives at 1.
        CHECK(pc.Leave(1).result == Result::Ok && pc.Leader(p) == 2 && pc.Members(p).size() == 6);
        for (CharId v : { 3, 4, 5, 6, 7 }) CHECK(pc.Kick(2, v).result == Result::Ok);
        CHECK((pc.Members(p) == std::vector<CharId>{ 2 }) && pc.Leader(p) == 2 && pc.PartyCount() == 1);
        auto o = pc.Leave(2);
        CHECK(o.events.size() == 2 && o.events[0] == (Event{ EventKind::Left, p, 2 }) && o.events[1] == (Event{ EventKind::Disbanded, p, 0 }));
        CHECK(pc.PartyCount() == 0 && pc.Leader(p) == 0 && pc.Members(p).empty());
        CHECK(Invariants(pc));
    }
    // Leader handover order; the last leaver deletes the party.
    {
        PartyCore pc({ 1000, 16, 16 });
        PartyId p = Make(pc, { 10, 20, 30, 40 });
        auto o = pc.Leave(10);
        CHECK(o.result == Result::Ok && o.events.size() == 2 && o.events[0] == (Event{ EventKind::Left, p, 10 }) && o.events[1] == (Event{ EventKind::LeaderChanged, p, 20 }));
        CHECK(pc.Leader(p) == 20 && (pc.Members(p) == std::vector<CharId>{ 20, 30, 40 }));
        o = pc.Leave(30);
        CHECK(o.events.size() == 1 && Has(o, EventKind::Left, 30) && pc.Leader(p) == 20);
        o = pc.Leave(20);
        CHECK(o.events.size() == 2 && Has(o, EventKind::LeaderChanged, 40) && !Has(o, EventKind::Disbanded, 0));
        CHECK(pc.Leader(p) == 40 && pc.PartyOf(40) == p);
        o = pc.Leave(40);
        CHECK(Has(o, EventKind::Left, 40) && Has(o, EventKind::Disbanded, 0) && pc.PartyCount() == 0 && pc.PartyOf(40) == 0);
        CHECK(pc.Leave(40).result == Result::NotMember && pc.Leave(0).result == Result::InvalidId);
        CHECK(Invariants(pc));
    }
    // Members() order is the handover order: Delegate moves the target to the front, the rest keep relative order.
    {
        PartyCore pc({ 1000, 16, 16 });
        const CharId A = 1, B = 2, C = 3, D = 4;
        PartyId p = Make(pc, { A, B, C, D });
        CHECK((pc.Members(p) == std::vector<CharId>{ A, B, C, D }));
        CHECK(pc.Delegate(A, C).result == Result::Ok && pc.Leader(p) == C);
        CHECK((pc.Members(p) == std::vector<CharId>{ C, A, B, D }));
        auto o = pc.Leave(C);
        CHECK(Has(o, EventKind::LeaderChanged, A) && pc.Leader(p) == A);
        CHECK((pc.Members(p) == std::vector<CharId>{ A, B, D }));
        // Rejoin goes last; offline leader hands to index 1.
        pc.Invite(A, C, 0); Acc(pc, C, 0);
        CHECK((pc.Members(p) == std::vector<CharId>{ A, B, D, C }));
        CHECK(pc.Delegate(A, D).result == Result::Ok && (pc.Members(p) == std::vector<CharId>{ D, A, B, C }));
        o = pc.OnCharacterOffline(D, 0);
        CHECK(Has(o, EventKind::LeaderChanged, A) && (pc.Members(p) == std::vector<CharId>{ A, B, C }));
        CHECK(pc.Delegate(A, B).result == Result::Ok && (pc.Members(p) == std::vector<CharId>{ B, A, C }));
        CHECK(Invariants(pc));
    }
    // Delegate: allowed path, every refusal, old leader's invites dropped and reported, new leader can invite.
    {
        PartyCore pc({ 1000, 16, 16 });
        PartyId p = Make(pc, { 1, 2, 3 });
        Make(pc, { 7, 8 });
        auto i5 = pc.Invite(1, 5, 0), i6 = pc.Invite(1, 6, 0), i9 = pc.Invite(7, 9, 0);
        CHECK(i5.result == Result::Ok && i6.result == Result::Ok && i9.result == Result::Ok);
        auto inv0 = pc.Invites();
        auto lead0 = Leaders(pc);
        auto par0 = pc.Parties();
        for (auto r : { pc.Delegate(2, 3), pc.Delegate(1, 1), pc.Delegate(1, 99), pc.Delegate(1, 7),
                        pc.Delegate(99, 1), pc.Delegate(1, 0), pc.Delegate(-1, 2) }) {
            CHECK(r.result != Result::Ok && r.events.empty() && r.droppedInvites.empty());
        }
        CHECK(pc.Delegate(2, 3).result == Result::NotLeader);
        CHECK(pc.Delegate(1, 1).result == Result::SelfTarget);
        CHECK(pc.Delegate(1, 99).result == Result::NotMember);
        CHECK(pc.Delegate(1, 7).result == Result::NotMember);
        CHECK(pc.Delegate(99, 1).result == Result::NotMember);
        CHECK(pc.Delegate(1, 0).result == Result::InvalidId);
        CHECK(SameState(pc, par0, inv0, lead0));
        auto o = pc.Delegate(1, 3);
        CHECK(o.result == Result::Ok && o.events.size() == 1 && o.events[0] == (Event{ EventKind::LeaderChanged, p, 3 }));
        CHECK(AsSet(o.droppedInvites) == (std::set<uint32_t>{ i5.inviteId, i6.inviteId }) && o.droppedInvites.size() == 2);
        CHECK(pc.Leader(p) == 3 && pc.InviteFor(5) == nullptr && pc.InviteFor(6) == nullptr && pc.InviteFor(9) != nullptr);
        CHECK((pc.Members(p) == std::vector<CharId>{ 3, 1, 2 }));
        CHECK(pc.Accept(5, i5.inviteId, 0).result == Result::NoInvite);
        CHECK(pc.Invite(1, 5, 0).result == Result::NotLeader);
        auto n = pc.Invite(3, 5, 0);
        CHECK(n.result == Result::Ok && n.events.empty() && pc.InviteFor(5)->party == p);
        CHECK(Acc(pc, 5, 0).result == Result::Ok && pc.PartyOf(5) == p);
        CHECK(pc.Kick(1, 2).result == Result::NotLeader && pc.Kick(3, 1).result == Result::Ok);
        CHECK(Invariants(pc));
    }
    // Leave / Kick drop the leaver's invites and report them.
    {
        PartyCore pc({ 1000, 16, 16 });
        PartyId p = Make(pc, { 1, 2, 3 });
        auto i9 = pc.Invite(1, 9, 0);
        auto o = pc.Leave(1);
        CHECK(o.droppedInvites == std::vector<uint32_t>{ i9.inviteId } && pc.InviteFor(9) == nullptr && pc.Leader(p) == 2);
        CHECK(Acc(pc, 9, 0).result == Result::NoInvite);
        auto j = pc.Invite(2, 9, 0);
        o = pc.Leave(3);  // non-leader leaving: leader's invites stay
        CHECK(o.droppedInvites.empty() && pc.InviteFor(9) != nullptr);
        o = pc.Leave(2);  // last leaver: party gone, invite dropped
        CHECK(Has(o, EventKind::Disbanded, 0) && o.droppedInvites == std::vector<uint32_t>{ j.inviteId } && pc.InviteCount() == 0);
        CHECK(Invariants(pc));
    }
    // Kick rules.
    {
        PartyCore pc({ 1000, 16, 16 });
        PartyId p = Make(pc, { 1, 2, 3 });
        Make(pc, { 7, 8 });
        CHECK(pc.Kick(2, 3).result == Result::NotLeader);
        CHECK(pc.Kick(1, 1).result == Result::SelfTarget);
        CHECK(pc.Kick(1, 99).result == Result::NotMember);
        CHECK(pc.Kick(1, 7).result == Result::NotMember);
        CHECK(pc.Kick(99, 1).result == Result::NotMember);
        CHECK(pc.Kick(1, 0).result == Result::InvalidId);
        auto o = pc.Kick(1, 3);
        CHECK(o.result == Result::Ok && o.events.size() == 1 && Has(o, EventKind::Kicked, 3) && pc.PartyOf(3) == 0);
        o = pc.Kick(1, 2);
        CHECK(o.events.size() == 1 && Has(o, EventKind::Kicked, 2) && pc.PartyOf(1) == p && pc.Members(p).size() == 1);
        CHECK(pc.Kick(1, 1).result == Result::SelfTarget && pc.PartyOf(1) == p);  // solo leader cannot kick self
        CHECK(Invariants(pc));
    }
    // Reconnect + offline.
    {
        PartyCore pc({ 1000, 16, 16 });
        PartyId p = Make(pc, { 1, 2, 3 });
        CHECK(pc.PartyOf(2) == p && pc.IsMember(p, 2));  // reconnect keyed by character: nothing changes
        auto i5 = pc.Invite(1, 5, 0);
        CHECK(pc.Invite(2, 6, 0).result == Result::NotLeader);
        auto i7 = pc.Invite(6, 7, 0);  // 6 auto-creates
        auto o = pc.OnCharacterOffline(1, 10);
        CHECK(o.result == Result::Ok && Has(o, EventKind::Left, 1) && Has(o, EventKind::LeaderChanged, 2));
        CHECK(o.droppedInvites == std::vector<uint32_t>{ i5.inviteId });
        CHECK(pc.PartyOf(1) == 0 && pc.InviteFor(5) == nullptr && pc.InviteFor(7) != nullptr);
        o = pc.OnCharacterOffline(7, 10);  // partyless: invite to 7 dropped, no events
        CHECK(o.result == Result::Ok && o.events.empty() && o.droppedInvites == std::vector<uint32_t>{ i7.inviteId } && pc.InviteCount() == 0);
        CHECK(pc.PartyOf(6) != 0);  // 6's solo party survives
        o = pc.OnCharacterOffline(6, 10);  // last member offline: party deleted
        CHECK(Has(o, EventKind::Left, 6) && Has(o, EventKind::Disbanded, 0) && pc.PartyOf(6) == 0);
        CHECK(pc.Invite(9, 3, 0).result == Result::TargetInParty && pc.PartyOf(9) == 0);
        auto i8 = pc.Invite(9, 8, 0);
        o = pc.OnCharacterOffline(9, 10);
        CHECK(o.droppedInvites == std::vector<uint32_t>{ i8.inviteId } && pc.InviteCount() == 0 && pc.PartyCount() == 1);
        CHECK(pc.OnCharacterOffline(9, 10).result == Result::Ok);  // idempotent
        CHECK(pc.OnCharacterOffline(0, 0).result == Result::InvalidId);
        CHECK(pc.IsMember(p, 2) && pc.IsMember(p, 3) && !pc.IsMember(0, 2));
        CHECK(Invariants(pc));
    }
    // Party id non-reuse + exhaustion.
    {
        PartyCore pc({ 1000, 16, 16 });
        std::set<PartyId> ids;
        for (int i = 0; i < 50; ++i) {
            PartyId p = (i % 2) ? Make(pc, { 1, 2 }) : (pc.Create(1), pc.PartyOf(1));
            CHECK(p != 0 && ids.insert(p).second);
            pc.Leave(1);
            pc.Leave(2);
        }
        CHECK(pc.PartyCount() == 0);
        pc.SetNextPartyIdForTest(UINT32_MAX);
        CHECK(Make(pc, { 1, 2 }) == UINT32_MAX && pc.NextPartyIdForTest() == 0);
        CHECK(pc.Invite(3, 4, 0).result == Result::IdsExhausted && pc.PartyOf(3) == 0);
        CHECK(pc.Invite(1, 5, 0).result == Result::Ok && Acc(pc, 5, 0).result == Result::Ok);  // existing party needs no id
    }
    // Stale accept: A expires, B issued for same target; Accept(A) mismatches, B still acceptable.
    {
        PartyCore pc({ 1000, 16, 16 });
        auto a = pc.Invite(1, 2, 0);
        CHECK(a.result == Result::Ok && a.inviteId == 1 && pc.InviteFor(2)->inviteId == 1);
        auto b = pc.Invite(3, 2, 1000);
        CHECK(b.result == Result::Ok && b.inviteId == 2 && pc.InviteFor(2)->inviteId == 2 && b.droppedInvites == std::vector<uint32_t>{ 1 });
        auto par0 = pc.Parties(); auto inv0 = pc.Invites(); auto lead0 = Leaders(pc);
        auto o = pc.Accept(2, a.inviteId, 1001);
        CHECK(o.result == Result::InviteMismatch && o.events.empty() && o.droppedInvites.empty() && SameState(pc, par0, inv0, lead0));
        CHECK(pc.Accept(2, 0, 1001).result == Result::InviteMismatch && SameState(pc, par0, inv0, lead0));
        CHECK(pc.Accept(2, b.inviteId, 1001).result == Result::Ok && pc.Leader(pc.PartyOf(2)) == 3);
        auto c = pc.Invite(3, 5, 1001);
        PendingInvite before = *pc.InviteFor(5);
        CHECK(pc.Decline(5, c.inviteId + 7, 1002).result == Result::InviteMismatch);
        const PendingInvite* after = pc.InviteFor(5);
        CHECK(after && after->inviteId == before.inviteId && after->inviter == before.inviter && after->expiresAtMs == before.expiresAtMs && after->party == before.party);
        CHECK(pc.Decline(5, c.inviteId, 1002).result == Result::Ok && pc.InviteFor(5) == nullptr);
        CHECK(pc.Accept(5, c.inviteId, 1002).result == Result::NoInvite);
        CHECK(pc.Invite(9, 9, 0).inviteId == 0 && pc.NextInviteIdForTest() == c.inviteId + 1);
        CHECK(pc.Accept(0, 1, 0).result == Result::InvalidId && pc.Decline(-1, 1, 0).result == Result::InvalidId);
        CHECK(Invariants(pc));
    }
    // inviteId non-reuse across 50 invites + exhaustion.
    {
        PartyCore pc({ 10, 16, 16 });
        std::set<uint32_t> ids;
        int64_t now = 0;
        for (int i = 0; i < 50; ++i) {
            auto o = pc.Invite(1, 2 + (i % 3), now);
            CHECK(o.result == Result::Ok && o.inviteId != 0 && ids.insert(o.inviteId).second);
            if (i % 2) Dec(pc, 2 + (i % 3), now);
            now += 10;
        }
        pc.SetNextInviteIdForTest(UINT32_MAX);
        auto o = pc.Invite(1, 7, now);
        CHECK(o.result == Result::Ok && o.inviteId == UINT32_MAX && pc.NextInviteIdForTest() == 0);
        o = pc.Invite(1, 8, now);
        CHECK(o.result == Result::IdsExhausted && o.inviteId == 0 && pc.InviteFor(8) == nullptr);
        CHECK(Acc(pc, 7, now).result == Result::Ok);
    }
    // Randomized model test (10k ops, seeded).
    {
        PartyCore pc({ 50, 6, 8 });
        std::mt19937 rng(12345);
        int64_t now = 0;
        int okCount = 0, bad = 0, staleTried = 0, delegOk = 0, createOk = 0, droppedSeen = 0;
        for (int i = 0; i < 10000; ++i) {
            now += rng() % 7;
            CharId a = 1 + rng() % 12, b = 1 + rng() % 12;
            if (rng() % 50 == 0) a = 0;  // occasional invalid id
            const auto par0 = pc.Parties();
            const auto inv0 = pc.Invites();
            const auto lead0 = Leaders(pc);
            const std::set<uint32_t> ids0 = Ids(pc);
            uint32_t actedOn = 0;  // the invite an Accept/Decline acts on
            bool acceptDecline = false;
            Outcome o;
            switch (rng() % 13) {
            case 0: case 1: o = pc.Invite(a, b, now); break;
            case 2: case 3: actedOn = CurId(pc, a); acceptDecline = true; o = Acc(pc, a, now); break;
            case 4: actedOn = CurId(pc, a); acceptDecline = true; o = Dec(pc, a, now); break;
            case 5: o = (rng() % 2) ? pc.Leave(a) : pc.OnCharacterOffline(a, now); break;
            case 6: o = pc.Kick(a, b); break;
            case 7: o = pc.Create(a); if (o.result == Result::Ok) ++createOk; break;
            case 8: case 12: {  // delegate: pick b from a's party half the time
                if (pc.PartyOf(a) != 0 && rng() % 4) {  // mostly: a = its party's leader, b = a member of it
                    const PartyId ap = pc.PartyOf(a);
                    auto m = pc.Members(ap);
                    if (rng() % 3) a = pc.Leader(ap);
                    b = m[rng() % m.size()];
                    if (b == a && m.size() > 1 && rng() % 2) b = (m[0] == a) ? m[1] : m[0];
                }
                o = pc.Delegate(a, b);
                if (o.result == Result::Ok) ++delegOk;
                break;
            }
            default: {  // stale / random id on Accept or Decline
                uint32_t cur = CurId(pc, a);
                uint32_t id = rng() % (pc.NextInviteIdForTest() + 1);
                if (cur == 0 || id == cur) break;
                o = (rng() % 2) ? pc.Accept(a, id, now) : pc.Decline(a, id, now);
                ++staleTried;
                if (o.result != Result::InviteMismatch || !o.events.empty() || !o.droppedInvites.empty() || !SameState(pc, par0, inv0, lead0)) ++bad;
                break;
            }
            }
            if (o.result == Result::Ok) ++okCount;
            if (o.result != Result::Ok) {
                if (!o.events.empty() || !o.droppedInvites.empty()) ++bad;
                // Refusals change nothing, except Accept/Decline removing the acted-on invite.
                auto inv = inv0;
                if (acceptDecline && actedOn != 0 && pc.InviteFor(a) == nullptr) inv.erase(a);
                if (!SameState(pc, par0, inv, lead0)) { ++bad; std::printf("refusal changed state at op %d\n", i); }
            }
            // droppedInvites == exactly the invites that vanished, minus the one Accept/Decline acted on.
            std::set<uint32_t> vanished;
            const std::set<uint32_t> ids1 = Ids(pc);
            for (uint32_t id : ids0) if (!ids1.count(id) && !(acceptDecline && id == actedOn)) vanished.insert(id);
            if (AsSet(o.droppedInvites) != vanished || o.droppedInvites.size() != vanished.size()) { ++bad; std::printf("droppedInvites mismatch at op %d\n", i); }
            droppedSeen += (int)o.droppedInvites.size();
            if (!Invariants(pc)) { ++bad; std::printf("invariant broken at op %d\n", i); break; }
        }
        CHECK(bad == 0);
        CHECK(okCount > 1000);
        CHECK(staleTried > 100);
        CHECK(delegOk > 50 && createOk > 20 && droppedSeen > 50);
        std::printf("model: %d ok ops (create %d, delegate %d, dropped %d), parties=%zu invites=%zu\n", okCount, createOk, delegOk,
                    droppedSeen, pc.PartyCount(), pc.InviteCount());
    }
    std::printf("party_core_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
