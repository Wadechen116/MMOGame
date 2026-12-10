// PartyAuthorityCore: lifecycle rules (positive + negative), generation CAS, (actor, session, requestId) dedupe
// (replay / conflict / expired / stale session / reconnect), epochs, presence, delivery grants, clock and counter
// bounds, and a seeded 10k-op randomized run. The randomized run is an invariant and self-consistency check against
// the core's own reads, NOT an independent reference model; RequestExpired is covered only by TestDedupe.
#include "PartyAuthorityCore.h"

#include <cstdio>
#include <map>
#include <random>
#include <set>

using namespace mmo::core::partyauth;

static int g_pass = 0, g_fail = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

// Test driver: one per character, tracks its session and next request id.
struct World {
    PartyAuthorityCore pa;
    std::map<CharId, uint64_t> sess;
    std::map<CharId, uint64_t> req;
    explicit World(Config c = {}) : pa(c) {}
    void Login(CharId c)
    {
        uint64_t s = sess[c] + 1;
        pa.FinalizePresence(c, 1, 1, s);
        sess[c] = s;
        req[c] = 0;  // the client restarts requestId at 1
    }
    RequestIdentity Rq(CharId c) { return { c, sess[c], ++req[c] }; }
    uint64_t G(CharId c) const { return pa.Generation(pa.PartyOf(c)); }
    Outcome Create(CharId a) { return pa.Create(Rq(a), G(a)); }
    Outcome Invite(CharId a, CharId t, int64_t now = 0) { return pa.Invite(Rq(a), G(a), t, now); }
    Outcome Accept(CharId a, int64_t now = 0)
    {
        auto* v = pa.InviteFor(a);
        return pa.Accept(Rq(a), G(a), v ? v->inviteId : 0, now);
    }
    Outcome Leave(CharId a) { return pa.Leave(Rq(a), G(a)); }
    Outcome Kick(CharId a, CharId t) { return pa.Kick(Rq(a), G(a), t); }
    Outcome Delegate(CharId a, CharId t) { return pa.Delegate(Rq(a), G(a), t); }
    void Join(CharId leader, CharId t) { Invite(leader, t); Accept(t); }
};

static bool SameState(const PartyAuthorityCore& a, const PartyAuthorityCore& b)
{
    return a.Parties() == b.Parties() && a.Invites() == b.Invites() && a.Presences() == b.Presences() &&
           a.NextPartyId() == b.NextPartyId() && a.NextInviteId() == b.NextInviteId() && a.NextEpoch() == b.NextEpoch();
}

static void TestLifecycle()
{
    World w;
    for (CharId c = 1; c <= 10; ++c) w.Login(c);
    // Create
    Outcome o = w.Create(1);
    CHECK(o.result == Result::Ok && o.party == 1 && o.generation == 1 && o.epoch == 1);
    CHECK(w.Create(1).result == Result::AlreadyInParty);
    // Invite auto-creates
    o = w.Invite(2, 3);
    CHECK(o.result == Result::Ok && o.party == 2 && w.pa.Leader(2) == 2 && o.inviteId == 1);
    CHECK(w.Invite(2, 2).result == Result::SelfTarget);
    CHECK(w.Invite(2, 0).result == Result::InvalidId);
    CHECK(w.Invite(2, 3).result == Result::InvitePending);
    CHECK(w.Invite(4, 3).result == Result::InvitePending);
    CHECK(w.Invite(2, 1).result == Result::TargetInParty);
    // Accept
    o = w.Accept(3);
    CHECK(o.result == Result::Ok && w.pa.PartyOf(3) == 2 && o.generation == 2);
    CHECK(w.Invite(3, 4).result == Result::NotLeader);
    CHECK(w.Accept(4).result == Result::NoInvite);
    // Mismatch changes nothing
    w.Invite(2, 4);
    uint64_t id = w.pa.InviteFor(4)->inviteId;
    CHECK(w.pa.Accept(w.Rq(4), 0, id + 99, 0).result == Result::InviteMismatch && w.pa.InviteFor(4));
    CHECK(w.pa.Decline(w.Rq(4), 0, id, 0).result == Result::Ok && !w.pa.InviteFor(4));
    // Kick / Delegate rules
    CHECK(w.Kick(3, 2).result == Result::NotLeader);
    CHECK(w.Kick(2, 2).result == Result::SelfTarget);
    CHECK(w.Kick(2, 1).result == Result::NotMember);
    CHECK(w.Kick(4, 1).result == Result::NotMember);
    CHECK(w.Delegate(3, 2).result == Result::NotLeader);
    CHECK(w.Delegate(2, 2).result == Result::SelfTarget);
    CHECK(w.Delegate(2, 1).result == Result::NotMember);
    CHECK(w.Leave(4).result == Result::NotMember);
    // Leader leaves -> Members[1]
    w.Join(2, 5);
    CHECK((w.pa.Members(2) == std::vector<CharId>{ 2, 3, 5 }));
    CHECK(w.Leave(2).result == Result::Ok && (w.pa.Members(2) == std::vector<CharId>{ 3, 5 }) && w.pa.Leader(2) == 3);
    // Leader leaving drops its invites
    w.Invite(3, 6);
    o = w.Leave(3);
    CHECK(o.droppedInvites.size() == 1 && !w.pa.InviteFor(6));
    // Last leaves -> deleted; ids never reused
    CHECK(w.Leave(5).result == Result::Ok && !w.pa.FindParty(2));
    CHECK(w.Create(5).party == 3);
}

static void TestDelegateOrderAndCap()
{
    World w;
    for (CharId c = 1; c <= 9; ++c) w.Login(c);
    w.Create(1);
    for (CharId c = 2; c <= 6; ++c) w.Join(1, c);
    CHECK(w.Invite(1, 7).result == Result::Ok && w.Invite(1, 8).result == Result::Ok);
    CHECK(w.Accept(7).result == Result::Ok && w.pa.Members(1).size() == 7);
    PartyAuthorityCore before = w.pa;
    Outcome o = w.Accept(8);
    CHECK(o.result == Result::PartyFull && !w.pa.InviteFor(8) && w.pa.Parties() == before.Parties());
    CHECK(w.Invite(1, 9).result == Result::PartyFull);
    uint64_t g = w.G(1);
    CHECK(w.Delegate(1, 5).result == Result::Ok);
    CHECK((w.pa.Members(1) == std::vector<CharId>{ 5, 1, 2, 3, 4, 6, 7 }));
    CHECK(w.G(1) == g + 1);
    CHECK(w.Leave(5).result == Result::Ok && w.pa.Leader(1) == 1);
}

static void TestTtl()
{
    World w;
    for (CharId c = 1; c <= 4; ++c) w.Login(c);
    Config c;
    w.Invite(1, 2, 1000);
    CHECK(w.pa.InviteFor(2)->expiresAtMs == 1000 + c.inviteTtlMs);
    CHECK(w.Invite(1, 2, 1000 + c.inviteTtlMs - 1).result == Result::InvitePending);
    CHECK(w.Accept(2, 1000 + c.inviteTtlMs - 1).result == Result::Ok);  // now < expiresAt
    w.Invite(1, 3, 0);
    CHECK(w.Accept(3, c.inviteTtlMs).result == Result::Expired && !w.pa.InviteFor(3) && w.pa.PartyOf(3) == 0);
    w.Invite(1, 4, 0);
    Outcome o = w.Invite(1, 4, c.inviteTtlMs);  // expired invite is replaced
    CHECK(o.result == Result::Ok && o.droppedInvites.size() == 1);
    uint64_t newId = w.pa.InviteFor(4)->inviteId;
    CHECK(w.pa.Accept(w.Rq(4), 0, newId - 1, c.inviteTtlMs).result == Result::InviteMismatch);  // old id never accepted
    CHECK(w.pa.Decline(w.Rq(4), 0, newId, 2 * c.inviteTtlMs).result == Result::Expired);
}

static void TestStaleGeneration()
{
    World w;
    for (CharId c = 1; c <= 4; ++c) w.Login(c);
    w.Create(1);
    w.Join(1, 2);
    uint64_t g = w.G(1);
    PartyAuthorityCore before = w.pa;
    CHECK(w.pa.Kick(w.Rq(1), g - 1, 2).result == Result::StaleGeneration);
    CHECK(w.pa.Delegate(w.Rq(1), g + 1, 2).result == Result::StaleGeneration);
    CHECK(w.pa.Leave(w.Rq(2), g - 1).result == Result::StaleGeneration);
    CHECK(w.pa.Invite(w.Rq(1), 0, 3, 0).result == Result::StaleGeneration);
    CHECK(w.pa.Create(w.Rq(3), 5).result == Result::StaleGeneration);  // partyless expects 0
    CHECK(SameState(before, w.pa));
    CHECK(w.pa.Kick(w.Rq(1), g, 2).result == Result::Ok && w.G(1) == g + 1);
}

static void TestDedupe()
{
    World w;
    for (CharId c = 1; c <= 3; ++c) w.Login(c);
    RequestIdentity r1 = w.Rq(1);
    Outcome a = w.pa.Create(r1, 0);
    PartyAuthorityCore before = w.pa;
    Outcome b = w.pa.Create(r1, 0);
    CHECK(b.replayed && b == a && SameState(before, w.pa));
    CHECK(w.pa.Leave(r1, 1).result == Result::RequestConflict);   // other op
    CHECK(w.pa.Create(r1, 1).result == Result::RequestConflict);  // other body
    CHECK(SameState(before, w.pa));
    RequestIdentity r2 = w.Rq(1);  // a refusal is recorded too
    CHECK(w.pa.Kick(r2, 1, 9).result == Result::NotMember);
    CHECK(w.pa.Kick(r2, 1, 9).replayed);
    for (std::size_t i = 0; i < kDedupePerActor; ++i) w.pa.Kick(w.Rq(1), 1, 9);
    CHECK(w.pa.DedupeSize(1) == kDedupePerActor);
    CHECK(w.pa.Create(r1, 0).result == Result::RequestExpired);  // below high-water, evicted
    CHECK(w.pa.Kick({ 1, w.sess[1], 3 }, 1, 9).replayed);       // still cached
    w.pa.Create({ 2, w.sess[2], 10 }, 0);
    CHECK(w.pa.Leave({ 2, w.sess[2], 5 }, 1).result == Result::RequestExpired);  // gap that never ran
    CHECK(w.pa.Create({ 0, 1, 1 }, 0).result == Result::InvalidId);
    CHECK(w.pa.Create({ 3, w.sess[3], 0 }, 0).result == Result::InvalidId);
    CHECK(w.pa.Create({ 3, 0, 1 }, 0).result == Result::InvalidId);
}

static void TestSessions()
{
    World w;
    w.Login(1);
    w.Login(2);
    RequestIdentity old = w.Rq(1);  // (1, s1, 1)
    Outcome a = w.pa.Create(old, 0);
    RequestIdentity neverRan = w.Rq(1);  // (1, s1, 2), not sent before the reconnect
    w.Login(1);
    RequestIdentity fresh = w.Rq(1);
    CHECK(fresh.requestId == 1 && fresh.sessionGeneration == 2);
    Outcome b = w.pa.Invite(fresh, w.G(1), 2, 0);
    CHECK(b.result == Result::Ok && !b.replayed);  // id 1 reused in the new session runs normally
    CHECK(w.pa.Invite(fresh, b.generation, 2, 0).replayed);
    CHECK(w.pa.Leave(fresh, b.generation).result == Result::RequestConflict);
    PartyAuthorityCore before = w.pa;
    CHECK(w.pa.Leave(neverRan, 1).result == Result::StaleSession);
    Outcome r = w.pa.Create(old, 0);  // completed old-session request still replays
    CHECK(r.replayed && r == a && SameState(before, w.pa));
    CHECK(w.pa.Create({ 2, 7, 1 }, 0).result == Result::StaleSession);  // future session
    CHECK(w.pa.Create({ 3, 1, 1 }, 0).result == Result::StaleSession);  // no presence
    w.Login(1);
    w.Leave(1);
    w.Login(1);
    CHECK(w.pa.DedupeSessions(1) <= kDedupeSessionsKept);
    CHECK(w.pa.Create(old, 0).result == Result::StaleSession);  // s1 table dropped
}

static void TestPresence()
{
    World w;
    w.Login(1);
    w.Login(2);
    w.Create(1);
    w.Join(1, 2);
    uint64_t e = w.pa.EpochOf(2), g = w.G(1);
    CHECK(w.pa.FinalizePresence(2, 9, 9, 1) == Result::StaleSession);  // equal
    CHECK(w.pa.FinalizePresence(2, 9, 9, 0) == Result::StaleSession);  // lower
    CHECK(w.pa.FinalizePresence(0, 9, 9, 5) == Result::InvalidId);
    Grant before = w.pa.CurrentGrant(1, 2);
    CHECK(w.pa.AuthorizeDelivery(before) == Result::Ok);
    CHECK(w.pa.FinalizePresence(2, 7, 3, 2) == Result::Ok);  // transfer to node 7
    CHECK(w.pa.PresenceOf(2)->node == 7 && w.pa.PartyOf(2) == 1 && w.pa.EpochOf(2) == e && w.G(1) == g);
    CHECK(w.pa.AuthorizeDelivery(before) == Result::SessionMismatch);
    CHECK(w.pa.AuthorizeDelivery(w.pa.CurrentGrant(1, 2)) == Result::Ok);
}

static void TestAuthorize()
{
    World w;
    for (CharId c = 1; c <= 4; ++c) w.Login(c);
    w.Create(1);
    w.Join(1, 2);
    w.Join(1, 3);
    Grant g = w.pa.CurrentGrant(1, 2);
    CHECK(w.pa.AuthorizeDelivery(g) == Result::Ok);
    Grant x = g; x.sender.id = 0; CHECK(w.pa.AuthorizeDelivery(x) == Result::InvalidId);
    x = g; x.party = 99; CHECK(w.pa.AuthorizeDelivery(x) == Result::NoSuchParty);
    x = g; x.sender.id = 4; CHECK(w.pa.AuthorizeDelivery(x) == Result::SenderNotMember);
    x = g; x.recipient.id = 4; CHECK(w.pa.AuthorizeDelivery(x) == Result::RecipientNotMember);
    x = g; ++x.sender.membershipEpoch; CHECK(w.pa.AuthorizeDelivery(x) == Result::SenderEpochMismatch);
    x = g; ++x.recipient.membershipEpoch; CHECK(w.pa.AuthorizeDelivery(x) == Result::RecipientEpochMismatch);
    x = g; ++x.partyGeneration; CHECK(w.pa.AuthorizeDelivery(x) == Result::StaleGeneration);
    x = g; ++x.sender.sessionGeneration; CHECK(w.pa.AuthorizeDelivery(x) == Result::SessionMismatch);
    x = g; ++x.recipient.sessionGeneration; CHECK(w.pa.AuthorizeDelivery(x) == Result::SessionMismatch);
    CHECK(w.Delegate(1, 3).result == Result::Ok);  // Delegate invalidates an earlier grant
    CHECK(w.pa.AuthorizeDelivery(g) == Result::StaleGeneration);
    CHECK(w.pa.AuthorizeDelivery(w.pa.CurrentGrant(1, 2)) == Result::Ok);
    Grant toKicked = w.pa.CurrentGrant(3, 2), fromKicked = w.pa.CurrentGrant(2, 3);
    CHECK(w.Kick(3, 2).result == Result::Ok);
    CHECK(w.pa.AuthorizeDelivery(toKicked) == Result::RecipientNotMember);
    CHECK(w.pa.AuthorizeDelivery(fromKicked) == Result::SenderNotMember);
    w.Join(3, 2);  // rejoin: new epoch, the old one is refused
    CHECK(w.pa.EpochOf(2) != toKicked.recipient.membershipEpoch);
    toKicked.partyGeneration = w.G(3);
    CHECK(w.pa.AuthorizeDelivery(toKicked) == Result::RecipientEpochMismatch);
    CHECK(w.pa.AuthorizeDelivery(w.pa.CurrentGrant(3, 2)) == Result::Ok);
    uint64_t e = w.pa.EpochOf(2);
    w.Leave(2);
    w.Join(3, 2);
    CHECK(w.pa.EpochOf(2) > e);
}

static void TestExhaustion()
{
    World w;
    for (CharId c = 1; c <= 4; ++c) w.Login(c);
    w.pa.SetNextPartyIdForTest(INT64_MAX);
    CHECK(w.Create(1).party == INT64_MAX && w.pa.NextPartyId() == 0);
    CHECK(w.Create(2).result == Result::IdsExhausted);
    CHECK(w.Invite(2, 3).result == Result::IdsExhausted && w.pa.PartyOf(2) == 0);
    w.pa.SetNextEpochForTest(0);
    w.Invite(1, 3);
    PartyAuthorityCore before = w.pa;
    CHECK(w.Accept(3).result == Result::IdsExhausted && SameState(before, w.pa));
    w.pa.SetNextInviteIdForTest(0);
    CHECK(w.Invite(1, 4).result == Result::IdsExhausted);
    World c(Config{ 30000, 1, 1 });
    c.Login(1); c.Login(2); c.Login(3);
    c.Create(1);
    CHECK(c.Create(2).result == Result::CapReached);
    CHECK(c.Invite(1, 2).result == Result::Ok);
    CHECK(c.Invite(1, 3).result == Result::CapReached);
}

static void TestRetentionEmptySession()
{
    PartyAuthorityCore pa;
    CHECK(pa.FinalizePresence(1, 1, 1, 1) == Result::Ok);
    CHECK(pa.Create({ 1, 1, 1 }, 0).result == Result::Ok);
    CHECK(pa.FinalizePresence(1, 1, 1, 2) == Result::Ok);  // session 2 sends nothing
    CHECK(pa.Create({ 1, 1, 1 }, 0).replayed);              // previous session still replays
    CHECK(pa.FinalizePresence(1, 1, 1, 3) == Result::Ok);
    PartyAuthorityCore before = pa;
    CHECK(pa.Create({ 1, 1, 1 }, 0).result == Result::StaleSession);  // only 3 and 2 kept
    CHECK(SameState(before, pa) && pa.DedupeSessions(1) == 0);
}

static void TestClock()
{
    const int64_t bad[] = { INT64_MAX - 10, INT64_MIN, -1 };
    for (int64_t now : bad) {
        World w;
        w.Login(1);
        w.Login(2);
        PartyAuthorityCore before = w.pa;
        CHECK(w.Invite(1, 2, now).result == Result::InvalidTime);  // no auto-create, no id allocated
        CHECK(SameState(before, w.pa) && w.pa.PartyOf(1) == 0);
        w.Create(1);
        before = w.pa;
        CHECK(w.Invite(1, 2, now).result == Result::InvalidTime && SameState(before, w.pa));
        CHECK(w.pa.Accept(w.Rq(2), 0, 1, now).result == Result::NoInvite);  // compare-only paths are safe
    }
    World neg(Config{ -5, 16, 16 });
    CHECK(neg.pa.GetConfig().inviteTtlMs == kMinInviteTtlMs);
    World huge(Config{ INT64_MAX, 16, 16 });
    CHECK(huge.pa.GetConfig().inviteTtlMs == kMaxInviteTtlMs);
    huge.Login(1);
    huge.Login(2);
    CHECK(huge.Invite(1, 2, INT64_MAX - kMaxInviteTtlMs).result == Result::Ok);
    CHECK(huge.pa.InviteFor(2)->expiresAtMs == INT64_MAX);
    huge.Login(3);
    PartyAuthorityCore before = huge.pa;
    CHECK(huge.Invite(1, 3, INT64_MAX - kMaxInviteTtlMs + 1).result == Result::InvalidTime && SameState(before, huge.pa));
}

static void TestGenerationExhaustion()
{
    World w;
    for (CharId c = 1; c <= 4; ++c) w.Login(c);
    w.Create(1);
    w.Join(1, 2);
    w.Invite(1, 3);
    w.pa.SetGenerationForTest(1, UINT64_MAX);
    PartyAuthorityCore before = w.pa;
    CHECK(w.Accept(3).result == Result::IdsExhausted);
    CHECK(w.Leave(2).result == Result::IdsExhausted);
    CHECK(w.Kick(1, 2).result == Result::IdsExhausted);
    CHECK(w.Delegate(1, 2).result == Result::IdsExhausted);
    CHECK(SameState(before, w.pa) && w.pa.InviteFor(3));
}

static bool GrantEq(const Grant& a, const Grant& b)
{
    return a.party == b.party && a.partyGeneration == b.partyGeneration && a.sender.id == b.sender.id &&
           a.sender.membershipEpoch == b.sender.membershipEpoch && a.sender.sessionGeneration == b.sender.sessionGeneration &&
           a.recipient.id == b.recipient.id && a.recipient.membershipEpoch == b.recipient.membershipEpoch &&
           a.recipient.sessionGeneration == b.recipient.sessionGeneration;
}

static void TestModel()
{
    std::mt19937_64 rng(20261210);
    World w(Config{ 1000, 64, 64 });
    const CharId N = 24;
    for (CharId c = 1; c <= N; ++c) w.Login(c);
    std::set<PartyId> everParty;
    std::map<uint64_t, CharId> everEpoch;
    std::vector<Grant> oldGrants;
    std::vector<RequestIdentity> sent;
    int64_t now = 0;
    int okCount = 0, replays = 0, conflicts = 0, expired = 0, stale = 0;
    for (int step = 0; step < 10000; ++step) {
        now += static_cast<int64_t>(rng() % 200);
        PartyAuthorityCore before = w.pa;
        CharId a = 1 + static_cast<CharId>(rng() % N), t = 1 + static_cast<CharId>(rng() % N);
        int op = static_cast<int>(rng() % 9);
        uint64_t eg = w.G(a) + ((rng() % 10 == 0) ? 1 : 0);
        unsigned special = static_cast<unsigned>(rng() % 20);
        Outcome o;
        bool mutation = true, isReplay = false;
        if (special == 0 && !sent.empty()) {  // resend an earlier identity as a Create
            isReplay = true;
            RequestIdentity rq = sent[rng() % sent.size()];
            o = w.pa.Create(rq, 0);
            if (o.replayed) ++replays;
            else if (o.result == Result::RequestConflict) ++conflicts;
            else if (o.result == Result::RequestExpired) ++expired;
            else if (o.result == Result::StaleSession) ++stale;
            CHECK(o.replayed || o.result == Result::RequestConflict || o.result == Result::RequestExpired ||
                  o.result == Result::StaleSession);
            CHECK(SameState(before, w.pa));
        } else if (special == 1) {
            mutation = false;
            w.Login(a);  // reconnect or transfer
            CHECK(w.pa.Parties() == before.Parties() && w.pa.Invites() == before.Invites());
        } else {
            RequestIdentity rq = w.Rq(a);
            switch (op) {
            case 0: o = w.pa.Create(rq, eg); break;
            case 1: case 2: o = w.pa.Invite(rq, eg, t, now); break;
            case 3: case 4: { auto* v = w.pa.InviteFor(a); o = w.pa.Accept(rq, eg, v ? v->inviteId : rng() % 50, now); break; }
            case 5: { auto* v = w.pa.InviteFor(a); o = w.pa.Decline(rq, eg, v ? v->inviteId : 1, now); break; }
            case 6: o = w.pa.Leave(rq, eg); break;
            case 7: o = w.pa.Kick(rq, eg, t); break;
            default: o = w.pa.Delegate(rq, eg, t); break;
            }
            sent.push_back(rq);
            if (sent.size() > 512) sent.erase(sent.begin());
        }
        std::map<CharId, int> seen;
        for (auto& [p, x] : w.pa.Parties()) {
            CHECK(p > 0 && !x.members.empty() && x.members.size() <= kMaxPartySize);
            CHECK(w.pa.Leader(p) == x.members[0].id);
            const Party* bp = before.FindParty(p);
            for (auto& m : x.members) {
                CHECK(++seen[m.id] == 1 && w.pa.PartyOf(m.id) == p);
                auto ev = everEpoch.find(m.epoch);
                bool wasSame = false;
                if (bp) for (auto& bm : bp->members) if (bm.id == m.id && bm.epoch == m.epoch) wasSame = true;
                if (wasSame) CHECK(ev != everEpoch.end() && ev->second == m.id);
                else CHECK(ev == everEpoch.end());  // a fresh join takes a never-seen epoch
                everEpoch[m.epoch] = m.id;
            }
            if (!bp) { CHECK(!everParty.count(p) && x.generation == 1); everParty.insert(p); }
            else if (bp->members == x.members) CHECK(bp->generation == x.generation);
            else CHECK(x.generation > bp->generation);
        }
        for (auto& [tg, v] : w.pa.Invites())
            CHECK(w.pa.Leader(v.party) == v.inviter && w.pa.PartyOf(tg) == 0 && v.inviter != tg);
        if (mutation && (o.result != Result::Ok || o.replayed)) {
            bool inviteSideEffect = !isReplay && (op >= 3 && op <= 5) &&
                                    (o.result == Result::Expired || o.result == Result::TargetInParty ||
                                     o.result == Result::InviteStale || o.result == Result::PartyFull);
            CHECK(w.pa.Parties() == before.Parties() && w.pa.Presences() == before.Presences());
            CHECK(w.pa.NextPartyId() == before.NextPartyId() && w.pa.NextEpoch() == before.NextEpoch());
            if (!inviteSideEffect) CHECK(SameState(before, w.pa));
        }
        if (mutation && o.result == Result::Ok && !o.replayed) ++okCount;
        for (int k = 0; k < 4; ++k) {
            CharId s = 1 + static_cast<CharId>(rng() % N), r = 1 + static_cast<CharId>(rng() % N);
            Grant g = w.pa.CurrentGrant(s, r);
            bool members = g.party != 0 && w.pa.PartyOf(r) == g.party;
            CHECK((w.pa.AuthorizeDelivery(g) == Result::Ok) == members);
            if (members) {
                oldGrants.push_back(g);
                Grant x = g; x.recipient.membershipEpoch -= 1; CHECK(w.pa.AuthorizeDelivery(x) != Result::Ok);
                x = g; x.sender.membershipEpoch += 1; CHECK(w.pa.AuthorizeDelivery(x) != Result::Ok);
                x = g; x.recipient.sessionGeneration -= 1; CHECK(w.pa.AuthorizeDelivery(x) != Result::Ok);
                x = g; x.partyGeneration -= 1; CHECK(w.pa.AuthorizeDelivery(x) != Result::Ok);
            }
        }
        for (auto& g : oldGrants) {  // an old grant is Ok only while it equals the current state exactly
            Grant cur = w.pa.CurrentGrant(g.sender.id, g.recipient.id);
            bool same = GrantEq(cur, g) && w.pa.PartyOf(g.recipient.id) == g.party;
            CHECK((w.pa.AuthorizeDelivery(g) == Result::Ok) == same);
        }
        if (oldGrants.size() > 64) oldGrants.erase(oldGrants.begin(), oldGrants.begin() + 32);
        for (CharId c = 1; c <= N; ++c) CHECK(w.pa.DedupeSize(c) <= kDedupeSessionsKept * kDedupePerActor);
    }
    std::printf("model: ok=%d replays=%d conflicts=%d expired=%d staleSession=%d parties=%zu\n", okCount, replays,
                conflicts, expired, stale, everParty.size());
    CHECK(okCount > 500 && replays > 0 && conflicts > 0 && stale > 0);
}

int main()
{
    TestLifecycle();
    TestDelegateOrderAndCap();
    TestTtl();
    TestStaleGeneration();
    TestDedupe();
    TestSessions();
    TestPresence();
    TestAuthorize();
    TestExhaustion();
    TestRetentionEmptySession();
    TestClock();
    TestGenerationExhaustion();
    TestModel();
    std::printf("party_authority_core_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
