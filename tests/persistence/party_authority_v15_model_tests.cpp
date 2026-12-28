// PartyAuthorityV15Model (R5.1 reference model): every rule with a deterministic DB clock and scripted entropy, a
// differential run against PartyAuthorityCore where v15 keeps v14 behaviour, and a randomized invariant fuzz.
#include "PartyAuthorityV15Model.h"

#include <cstdio>
#include <deque>
#include <limits>
#include <map>
#include <random>
#include <string>
#include <vector>

using namespace mmo::core::partyauth;
using namespace mmo::core::partyauth::v15;

static int g_pass = 0, g_fail = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();

struct TestClock : IDbClock {
    int64_t now = 1000;
    std::deque<int64_t> script;  // consumed by the next reads, then `now` stays at the last value
    int reads = 0;
    int64_t Now() override
    {
        ++reads;
        if (!script.empty()) { now = script.front(); script.pop_front(); }
        return now;
    }
};
struct TestEntropy : IElectionEntropy {
    std::deque<uint64_t> q;
    bool failWhenEmpty = false;
    uint64_t fallback = 0;  // idx 0 = the first eligible member in stored order
    int draws = 0;
    bool Next64(uint64_t& o) override
    {
        ++draws;
        if (q.empty()) {
            if (failWhenEmpty) return false;
            o = fallback;
            return true;
        }
        o = q.front();
        q.pop_front();
        return true;
    }
};

static const PeerIdentity A{ 1, 11 }, B{ 2, 21 }, S{ 9, 91 };

struct World {
    TestClock clk;
    TestEntropy ent;
    PartyAuthorityV15Model m;
    struct Sess { PeerIdentity map; uint64_t epoch = 0, sg = 0, seq = 0, req = 0; };
    std::map<CharId, Sess> s;
    uint64_t sgc = 0;
    PresenceReceipt last;
    explicit World(ModelConfig c = {}) : m(clk, ent, c)
    {
        m.RegisterNode(A.node, A.boot, kRoleMap);
        m.RegisterNode(B.node, B.boot, kRoleMap);
        m.RegisterNode(S.node, S.boot, kRoleSocial);
    }
    bool Login(CharId c, PeerIdentity map = A)
    {
        m.AddCharacter(c);
        uint64_t e = 0;
        if (m.AcquireLease(c, map, &e) != EnvResult::Ok) return false;
        const uint64_t sg = ++sgc;
        auto r = m.FinalizeLoginPresence({ map, c, e, sg });
        last = r.value;
        CHECK(ValidReceipt(r.value));
        if (r.status != Status::Ok || r.value.result != Result::Ok) return false;
        s[c] = Sess{ map, e, sg, r.value.presenceSeq, 0 };
        return true;
    }
    MutationAuth Au(CharId c)
    {
        Sess& x = s[c];
        return MutationAuth{ x.map, { c, x.epoch, x.sg, x.seq }, ++x.req };
    }
    MutationAuth Same(CharId c)  // same request id again
    {
        Sess& x = s[c];
        return MutationAuth{ x.map, { c, x.epoch, x.sg, x.seq }, x.req };
    }
    uint64_t G(CharId c) const { return m.Generation(m.PartyOf(c)); }
    Result Create(CharId c) { return m.Create(Au(c), G(c)).value.result; }
    Result Invite(CharId a, CharId t) { return m.Invite(Au(a), G(a), t).value.result; }
    Result Accept(CharId c)
    {
        auto* v = m.InviteFor(c);
        return m.Accept(Au(c), G(c), v ? v->inviteId : 0).value.result;
    }
    Result Leave(CharId c) { return m.Leave(Au(c), G(c)).value.result; }
    Result Kick(CharId a, CharId t) { return m.Kick(Au(a), G(a), t).value.result; }
    Result Delegate(CharId a, CharId t) { return m.Delegate(Au(a), G(a), t).value.result; }
    PaResult<Outcome> Release(CharId c, ReleaseMode md) { return m.ReleasePresenceAndLease(Au(c), md); }
    PaResult<Outcome> Intent(CharId c) { return m.RecordLogoutIntent(Au(c)); }
    void Renew(CharId c) { CHECK(m.RenewLease(c, s[c].map, s[c].epoch) == EnvResult::Ok); }
    void MakeParty(const std::vector<CharId>& v)
    {
        for (CharId c : v) if (!s.count(c)) CHECK(Login(c));
        CHECK(Create(v[0]) == Result::Ok);
        for (std::size_t i = 1; i < v.size(); ++i) {
            CHECK(Invite(v[0], v[i]) == Result::Ok);
            CHECK(Accept(v[i]) == Result::Ok);
        }
    }
    bool Inv() const
    {
        std::string why;
        const bool ok = m.CheckInvariants(&why);
        if (!ok) std::printf("invariant: %s\n", why.c_str());
        return ok;
    }
};

// ---------------------------------------------------------------------------------------------------------------

static void TestBasics()
{
    CHECK(static_cast<uint8_t>(kPeerUnauthorized) == 27 && static_cast<uint8_t>(kTransferDeadline) == 36);
    CHECK(static_cast<uint8_t>(Result::SessionMismatch) == 26);
    CHECK(RecordableResult(Result::Ok) && RecordableResult(Result::SessionMismatch) && RecordableResult(kLeaderPending) &&
          RecordableResult(kTargetUnbound) && !RecordableResult(kPeerUnauthorized) && !RecordableResult(kBindingMismatch) &&
          !RecordableResult(kTransferDeadline));
    CHECK(ClampGraceMs(0) == 1 && ClampGraceMs(-5) == 1 && ClampGraceMs(1) == 1 && ClampGraceMs(300000) == 300000 &&
          ClampGraceMs(300001) == 300000);
    TestClock c;
    TestEntropy e;
    CHECK(PartyAuthorityV15Model(c, e).GetConfig().graceMs == 300000);
    ModelConfig mc;
    mc.graceMs = 0;
    CHECK(PartyAuthorityV15Model(c, e, mc).GetConfig().graceMs == 1);
    mc.graceMs = 300001;
    mc.party.inviteTtlMs = 0;
    CHECK(PartyAuthorityV15Model(c, e, mc).GetConfig().graceMs == 300000);
    CHECK(PartyAuthorityV15Model(c, e, mc).GetConfig().party.inviteTtlMs == 1);
    // receipt / grant shape predicates
    PresenceReceipt r;
    r.result = Result::Ok;
    CHECK(!ValidReceipt(r));
    r.presenceSeq = 1;
    CHECK(ValidReceipt(r));
    r.replayed = r.graceExpiredLeave = true;
    CHECK(!ValidReceipt(r));
    r = PresenceReceipt{};
    r.result = kLeaseExpired;
    CHECK(ValidReceipt(r));
    r.presenceSeq = 4;
    CHECK(!ValidReceipt(r));
    BoundGrantDecision d;
    d.result = kSenderUnbound;
    CHECK(ValidGrantDecision(d, 1, 2));
    d.grant.party = 1;
    CHECK(!ValidGrantDecision(d, 1, 2));
}

// Differential: with every member live and entropy fixed at index 0, v15 equals PartyAuthorityCore (whose leaving
// leader hands over to Members[1]) on outcomes, parties and invites. Core's sessionGeneration := presenceSeq.
static void TestDifferentialCore()
{
    World w;
    PartyAuthorityCore core;
    std::map<CharId, uint64_t> req;
    for (CharId c = 1; c <= 12; ++c) {
        CHECK(w.Login(c));
        CHECK(core.FinalizePresence(c, 1, 11, w.s[c].seq) == Result::Ok);
    }
    std::mt19937_64 rng(1234);
    int mismatches = 0;
    for (int i = 0; i < 3000; ++i) {
        if (i % 50 == 49) {
            w.clk.now += int64_t(rng() % 20000);
            for (CharId c = 1; c <= 12; ++c) w.Renew(c);
        }
        const CharId a = CharId(rng() % 12 + 1), t = CharId(rng() % 13);
        const int op = int(rng() % 7);
        MutationAuth au = w.Au(a);
        RequestIdentity rq{ a, w.s[a].seq, au.requestId };
        const uint64_t ga = w.G(a), gc = core.Generation(core.PartyOf(a));
        CHECK(ga == gc);
        const int64_t now = w.clk.now;
        Outcome x, y;
        const PendingInvite* inv = core.InviteFor(a);
        const uint64_t iid = (rng() % 5 == 0) ? 999999 : (inv ? inv->inviteId : 0);
        switch (op) {
        case 0: x = w.m.Create(au, ga).value; y = core.Create(rq, gc); break;
        case 1: x = w.m.Invite(au, ga, t).value; y = core.Invite(rq, gc, t, now); break;
        case 2: x = w.m.Accept(au, ga, iid).value; y = core.Accept(rq, gc, iid, now); break;
        case 3: x = w.m.Decline(au, ga, iid).value; y = core.Decline(rq, gc, iid, now); break;
        case 4: x = w.m.Leave(au, ga).value; y = core.Leave(rq, gc); break;
        case 5: x = w.m.Kick(au, ga, t).value; y = core.Kick(rq, gc, t); break;
        default: x = w.m.Delegate(au, ga, t).value; y = core.Delegate(rq, gc, t); break;
        }
        if (!(x == y)) ++mismatches;
        std::map<PartyId, Party> mp;
        for (auto& kv : w.m.GetState().parties) mp[kv.first] = kv.second.party;
        if (!(mp == core.Parties()) || !(w.m.GetState().invites == core.Invites())) ++mismatches;
        if (!w.Inv()) ++mismatches;
    }
    CHECK(mismatches == 0);
}

static void TestCheckOrder()
{
    World w;
    w.MakeParty({ 1, 2 });
    const State before = w.m.GetState();
    MutationAuth au = w.Au(1);
    auto same = [&]() { return w.m.GetState() == before; };
    // peer: unknown node, wrong boot, social role, policy disabled, registration epoch 0
    MutationAuth x = au;
    x.map = PeerIdentity{ 7, 1 };
    CHECK(w.m.Invite(x, w.G(1), 3).value.result == kPeerUnauthorized && same());
    x.map = PeerIdentity{ 1, 99 };
    CHECK(w.m.Invite(x, w.G(1), 3).value.result == kPeerUnauthorized && same());
    x.map = S;
    CHECK(w.m.Invite(x, w.G(1), 3).value.result == kPeerUnauthorized && same());
    {
        World v;
        v.MakeParty({ 1, 2 });
        v.m.MutableStateForTest().policy[1].enabled = false;  // direct edit: policy only, lease kept
        const State b2 = v.m.GetState();
        CHECK(v.Invite(1, 3) == kPeerUnauthorized && v.m.GetState() == b2);
        v.m.MutableStateForTest().policy[1].enabled = true;
        v.m.MutableStateForTest().registry[1].registrationEpoch = 0;
        CHECK(v.Invite(1, 3) == kPeerUnauthorized);
        v.m.MutableStateForTest().registry[1].registrationEpoch = 1;
        v.m.MutableStateForTest().policy[1].role = kRoleSocial;
        CHECK(v.Invite(1, 3) == kPeerUnauthorized);
    }
    // character, lease, binding, session
    {
        World v;
        v.MakeParty({ 1, 2 });
        v.m.MutableStateForTest().characters.erase(1);
        CHECK(v.Invite(1, 3) == kNoCharacter);
    }
    x = au;
    x.who.leaseEpoch = 77;
    CHECK(w.m.Invite(x, w.G(1), 3).value.result == kLeaseNotOwner && same());
    x = au;
    x.map = B;  // registered Map, not the owner
    CHECK(w.m.Invite(x, w.G(1), 3).value.result == kLeaseNotOwner && same());
    x = au;
    x.who.presenceSeq = 99;
    CHECK(w.m.Invite(x, w.G(1), 3).value.result == Result::StaleSession && same());
    x = au;
    x.who.sessionGeneration = 99;
    CHECK(w.m.Invite(x, w.G(1), 3).value.result == Result::StaleSession && same());
    x = au;
    x.requestId = 0;
    CHECK(w.m.Invite(x, w.G(1), 3).value.result == Result::InvalidId && same());
    // expiry at exactly expires (CheckFence: expires <= now)
    const int64_t exp = w.m.LeaseOf(1)->expiresDbMs;
    w.clk.now = exp - 1;
    CHECK(w.m.Invite(au, w.G(1), 3).value.result == Result::Ok);  // 3 has no character: Invite still allowed (Core)
    MutationAuth au2 = w.Au(1);
    w.clk.now = exp;
    const State b3 = w.m.GetState();
    CHECK(w.m.Leave(au2, w.G(1)).value.result == kLeaseExpired && w.m.GetState() == b3);
    // a stored request is not replayed under an expired lease (fence before dedupe)
    CHECK(w.m.Invite(au, w.G(1), 3).value.result == kLeaseExpired);
    // binding: presence on another binding after a takeover by B
    {
        World v;
        v.MakeParty({ 1, 2 });
        MutationAuth old = v.Au(2);
        v.clk.now += 40000;  // 2's lease expired
        uint64_t e = 0;
        CHECK(v.m.AcquireLease(2, B, &e) == EnvResult::Ok && e == 2);
        old.map = B;
        old.who.leaseEpoch = e;  // lease ok for B, presence still on A
        CHECK(v.m.Leave(old, v.G(2)).value.result == kBindingMismatch);
    }
}

static void TestDedupeAndRetention()
{
    World w;
    CHECK(w.Login(1));
    CHECK(w.Login(2));
    MutationAuth au = w.Au(1);
    Outcome o = w.m.Create(au, 0).value;
    CHECK(o.result == Result::Ok && o.generation == 1);
    const State b = w.m.GetState();
    auto r = w.m.Create(au, 0).value;
    CHECK(r.replayed && r == o && w.m.GetState() == b);
    CHECK(w.m.Create(au, 5).value.result == Result::RequestConflict && w.m.GetState() == b);
    MutationAuth a3 = w.Au(1);
    a3.requestId = au.requestId;  // equal id
    CHECK(w.m.Create(a3, 0).value.replayed);
    CHECK(w.m.Create(w.Au(1), 0).value.result == Result::StaleGeneration);  // recorded refusal
    CHECK(w.m.DedupeSize(1) == 2);
    // Keep reconnect: same epoch, new sessionGeneration -> seq + 1, the old table is kept, older dropped
    const uint64_t seq1 = w.s[1].seq;
    auto k = w.m.FinalizeLoginPresence({ A, 1, w.s[1].epoch, w.s[1].sg + 100 });
    CHECK(k.value.result == Result::Ok && k.value.presenceSeq == seq1 + 1 && !k.value.replayed);
    CHECK(w.m.FinalizeLoginPresence({ A, 1, w.s[1].epoch, w.s[1].sg + 50 }).value.result == Result::StaleSession);
    MutationAuth stale = w.Au(1);  // old seq
    CHECK(w.m.Leave(stale, w.G(1)).value.result == Result::StaleSession);
    w.s[1].sg += 100;
    w.s[1].seq = k.value.presenceSeq;
    w.s[1].req = 0;
    CHECK(w.m.DedupeSessions(1) == 1);
    CHECK(w.Invite(1, 2) == Result::Ok);
    CHECK(w.m.DedupeSessions(1) == 2);
    auto k2 = w.m.FinalizeLoginPresence({ A, 1, w.s[1].epoch, w.s[1].sg + 1 });
    CHECK(k2.value.result == Result::Ok);
    CHECK(w.m.DedupeSessions(1) == 1);  // seq1 table dropped, (seq1+1) kept
    // high-water: RequestExpired, not recorded
    w.s[1].sg += 1;
    w.s[1].seq = k2.value.presenceSeq;
    w.s[1].req = 10;
    CHECK(w.Invite(1, 3) != Result::RequestExpired);
    MutationAuth low = w.Au(1);
    low.requestId = 5;
    const State b2 = w.m.GetState();
    CHECK(w.m.Leave(low, w.G(1)).value.result == Result::RequestExpired && w.m.GetState() == b2);
    // eviction bound
    for (int i = 0; i < 80; ++i) w.m.Leave(w.Au(1), 424242);
    CHECK(w.m.DedupeSize(1) <= kDedupePerActor * kDedupeSessionsKept);
    CHECK(w.Inv());
}

static void TestIdentityIndependence()
{
    World w;
    w.MakeParty({ 1, 2 });
    // node 1 reboots: boot 12, sessionGeneration restarts at 1 (boot-local), lease takeover, seq grows
    const uint64_t seq = w.s[2].seq;
    w.m.RegisterNode(1, 12, kRoleMap);  // revokes boot 11 leases (W1 marks the end)
    CHECK(w.m.LeaseOf(2)->expiresDbMs == 0 && w.m.LeaseOf(2)->partyEndDbMs == w.clk.now);
    const PeerIdentity A2{ 1, 12 };
    uint64_t e = 0;
    CHECK(w.m.AcquireLease(2, A2, &e) == EnvResult::Ok && e == w.s[2].epoch + 1);
    auto r = w.m.FinalizeLoginPresence({ A2, 2, e, 1 });
    CHECK(r.value.result == Result::Ok && r.value.presenceSeq == seq + 1);
    CHECK(w.m.PartyOf(2) != 0);  // within the grace: membership kept
    CHECK(w.m.LeaseOf(2)->partyEpoch == e && w.m.LeaseOf(2)->partyEndDbMs == 0);  // W2
    // presenceSeq at UINT64_MAX: IdsExhausted, bits kept, nothing changed
    World v;
    CHECK(v.Login(5));
    v.m.MutableStateForTest().presence[5].presenceSeq = kMax;
    const State b = v.m.GetState();
    auto x = v.m.FinalizeLoginPresence({ A, 5, v.s[5].epoch, v.s[5].sg + 1 });
    CHECK(x.status == Status::Ok && x.value.result == Result::IdsExhausted && x.value.presenceSeq == 0 &&
          v.m.GetState() == b);
    v.m.MutableStateForTest().presence[5].presenceSeq = kMax - 1;
    x = v.m.FinalizeLoginPresence({ A, 5, v.s[5].epoch, v.s[5].sg + 1 });
    CHECK(x.value.result == Result::Ok && x.value.presenceSeq == kMax);
}

// Grace boundaries at deadline-1, deadline, deadline+1 for sweep and for finalize.
static void TestGraceBoundaries()
{
    for (int64_t delta : { -1, 0, 1 }) {
        for (int path = 0; path < 2; ++path) {
            World w;
            w.MakeParty({ 1, 2, 3 });
            w.clk.now = 5000;
            auto r = w.Release(2, ReleaseMode::Offline);
            CHECK(r.value.result == Result::Ok);
            const int64_t S0 = w.m.PresenceOf(2)->offlineSinceDbMs;
            CHECK(S0 == 5000 && w.m.LeaseOf(2)->partyEndDbMs == 5000);
            const int64_t D = S0 + 300000;
            w.clk.now = D + delta;
            if (path == 0) {
                auto sw = w.m.SweepExpiredBindings(A, 64);
                CHECK(sw.status == Status::Ok);
                if (delta < 0) CHECK(w.m.PartyOf(2) != 0 && w.m.PresenceOf(2)->state == PresenceState::Offline);
                else CHECK(w.m.PartyOf(2) == 0 && w.m.PresenceOf(2)->state == PresenceState::Tombstone);
            } else {
                uint64_t e = 0;
                CHECK(w.m.AcquireLease(2, A, &e) == EnvResult::Ok);
                auto f = w.m.FinalizeLoginPresence({ A, 2, e, 500 });
                CHECK(f.value.result == Result::Ok && ValidReceipt(f.value));
                CHECK(f.value.graceExpiredLeave == (delta >= 0));
                CHECK((w.m.PartyOf(2) != 0) == (delta < 0));
            }
            CHECK(w.Inv());
        }
    }
}

// Crash at lease expiry X: a delayed sweep never extends the grace (G1); late sweep == early sweep.
static void TestDelayedSweepG1()
{
    auto setup = [](World& w) {
        w.MakeParty({ 1, 2, 3 });
        // 2 crashes: its lease is never renewed; 1 and 3 keep renewing
        return w.m.LeaseOf(2)->expiresDbMs;
    };
    World a, b;
    const int64_t X = setup(a);
    CHECK(setup(b) == X);
    auto keep = [](World& w, int64_t t) {
        for (int64_t s = w.clk.now; s < t; s += 20000) { w.clk.now = s; w.Renew(1); w.Renew(3); }
        w.clk.now = t;
        w.Renew(1);
        w.Renew(3);
    };
    keep(a, X + 240000);
    auto r1 = a.m.SweepExpiredBindings(A, 64);
    CHECK(r1.value.markedOffline == 1 && a.m.PresenceOf(2)->offlineSinceDbMs == X);
    keep(a, X + 300000 - 1);
    a.m.SweepExpiredBindings(A, 64);
    CHECK(a.m.PartyOf(2) != 0);
    keep(a, X + 300000);
    auto r2 = a.m.SweepExpiredBindings(A, 64);
    CHECK(r2.value.left == 1 && a.m.PartyOf(2) == 0);
    keep(b, X + 300000 + 600000);
    auto r3 = b.m.SweepExpiredBindings(A, 64);
    CHECK(r3.value.markedOffline == 0 && r3.value.left == 1 && b.m.PartyOf(2) == 0);
    // final membership and presence agree
    CHECK(a.m.GetState().memberOf == b.m.GetState().memberOf);
    CHECK(a.m.PresenceOf(2)->state == b.m.PresenceOf(2)->state && a.m.PresenceOf(2)->presenceSeq == b.m.PresenceOf(2)->presenceSeq);
    CHECK(a.Inv() && b.Inv());
}

// G1-E: sweep-then-finalize == finalize alone at a fixed evaluation time.
static void TestSweepThenFinalizeEquivalence()
{
    for (int64_t at : { int64_t(100000), int64_t(400000) }) {
        World a, b;
        for (World* w : { &a, &b }) {
            w->MakeParty({ 1, 2, 3 });  // 3 crashes: never renewed; 1 and 2 stay live
            for (int64_t t = 20000; t <= at; t += 20000) { w->clk.now = t; w->Renew(1); w->Renew(2); }
        }
        a.clk.now = b.clk.now = at;
        a.m.SweepExpiredBindings(A, 64);
        for (World* w : { &a, &b }) {
            uint64_t e = 0;
            CHECK(w->m.AcquireLease(3, A, &e) == EnvResult::Ok);
            auto f = w->m.FinalizeLoginPresence({ A, 3, e, 77 });
            CHECK(f.value.result == Result::Ok);
        }
        CHECK(a.m.GetState().memberOf == b.m.GetState().memberOf);
        CHECK(a.m.GetState().presence == b.m.GetState().presence);
        CHECK(a.m.GetState().leases == b.m.GetState().leases);
        CHECK(a.Inv() && b.Inv());
    }
}

// msg 085: unclaimed ticket expiring at 60 s, invalidating login at 600 s -> origin 60 s, deadline 360 s.
static void TestMsg085()
{
    for (int variant = 0; variant < 3; ++variant) {
        World w;
        w.clk.now = 0;
        w.MakeParty({ 1, 2 });
        uint64_t t = 0;
        CHECK(w.m.TransferIn(2, A, w.s[2].epoch, 60000, &t) == EnvResult::Ok);
        CHECK(w.m.ComputeOrigin(2, 59999).kind == OriginKind::InFlight);
        const OriginResult o1 = w.m.ComputeOrigin(2, 60000);
        CHECK(o1.kind == OriginKind::Origin && o1.origin == 60000);
        if (variant == 1) {  // early sweep (after H, before the deadline) writes the same origin
            w.clk.now = 200000;
            w.m.SweepExpiredBindings(A, 64);
            CHECK(w.m.PresenceOf(2)->state == PresenceState::Offline && w.m.PresenceOf(2)->offlineSinceDbMs == 60000);
        }
        w.clk.now = 600000;
        uint64_t e = 0;
        CHECK(w.m.AcquireLease(2, B, &e) == EnvResult::Ok);  // invalidates: ended = 600000
        CHECK(w.m.Ticket(t)->state == TicketState::Invalidated && w.m.Ticket(t)->endedDbMs == 600000);
        if (variant == 0) CHECK(w.m.ComputeOrigin(2, 600000).origin == 60000);  // min(H, ended)
        if (variant == 2) {  // late sweep after the invalidation: same origin, already past the deadline
            auto sw = w.m.SweepExpiredBindings(A, 64);
            CHECK(sw.value.left >= 1 && w.m.PartyOf(2) == 0);
        }
        auto f = w.m.FinalizeLoginPresence({ B, 2, e, 9 });
        CHECK(f.value.result == Result::Ok);
        CHECK(f.value.graceExpiredLeave == (variant != 2));
        CHECK(w.m.PartyOf(2) == 0 && w.m.PresenceOf(2)->state == PresenceState::Online);
        CHECK(w.Inv());
    }
    // (b) claimed ticket: F = claim + 30 s, much later invalidation -> origin F
    World w;
    w.clk.now = 10;
    w.MakeParty({ 1, 2 });
    uint64_t t = 0, ce = 0;
    CHECK(w.m.TransferIn(2, A, w.s[2].epoch, 60000, &t) == EnvResult::Ok);
    w.clk.now = 1000;
    CHECK(w.m.ClaimTicket(t, 7, B, &ce) == EnvResult::Ok && w.m.Ticket(t)->finalizeByDbMs == 31000);
    w.clk.now = 500000;
    uint64_t e = 0;
    CHECK(w.m.AcquireLease(2, A, &e) == EnvResult::Ok);
    CHECK(w.m.ComputeOrigin(2, 500000).origin == 31000);
    // T3 invalidated before H: origin = ended (< H)
    World v;
    v.clk.now = 10;
    v.MakeParty({ 1, 2 });
    CHECK(v.m.TransferIn(2, A, v.s[2].epoch, 60000, &t) == EnvResult::Ok);
    v.clk.now = 20000;
    CHECK(v.m.AcquireLease(2, A, &e) == EnvResult::Ok);
    CHECK(v.m.ComputeOrigin(2, 20000).origin == 20000);
}

// O9: the first end of the finalized binding survives takeovers and failed finalizes; release then takeover.
static void TestDurableMarker()
{
    World w;
    w.MakeParty({ 1, 2 });
    const uint64_t e5 = w.s[2].epoch;
    const int64_t X = w.m.LeaseOf(2)->expiresDbMs;
    w.clk.now = X + 1000;
    uint64_t e = 0;
    CHECK(w.m.AcquireLease(2, B, &e) == EnvResult::Ok && e == e5 + 1);
    CHECK(w.m.LeaseOf(2)->partyEndDbMs == X);  // LEAST(expires, now) = expires
    w.clk.now = X + 40000;
    CHECK(w.m.AcquireLease(2, A, &e) == EnvResult::Ok && e == e5 + 2);
    CHECK(w.m.LeaseOf(2)->partyEndDbMs == X);  // not overwritten
    w.clk.now = X + 120000;
    CHECK(w.m.AcquireLease(2, A, &e) == EnvResult::Ok);
    auto f = w.m.FinalizeLoginPresence({ A, 2, e, 30 });
    CHECK(f.value.result == Result::Ok && !f.value.graceExpiredLeave && w.m.PartyOf(2) != 0);
    CHECK(w.m.LeaseOf(2)->partyEpoch == e && w.m.LeaseOf(2)->partyEndDbMs == 0);
    // Release then takeover: W1 at release, the takeover's W1 never writes over it
    World v;
    v.MakeParty({ 1, 2 });
    v.clk.now = 7000;
    CHECK(v.m.ReleaseLease(2, A, v.s[2].epoch) == EnvResult::Ok && v.m.LeaseOf(2)->partyEndDbMs == 7000);
    v.clk.now = 9000;
    CHECK(v.m.AcquireLease(2, B) == EnvResult::Ok && v.m.LeaseOf(2)->partyEndDbMs == 7000);
    CHECK(v.m.ComputeOrigin(2, 9000).origin == 7000);
    CHECK(v.Inv());
    // W1 never overwrites a set marker, even if the same epoch still carried a positive expiry (fixture row)
    World z;
    z.MakeParty({ 1, 2 });
    z.m.MutableStateForTest().leases[2].partyEndDbMs = 500;
    z.clk.now = 6000;
    CHECK(z.m.ReleaseLease(2, A, z.s[2].epoch) == EnvResult::Ok && z.m.LeaseOf(2)->partyEndDbMs == 500);
    // RevokeBoot then takeover; TransferIn then Claim: set once
    World u;
    u.MakeParty({ 1, 2 });
    u.clk.now = 3000;
    u.m.RevokeBoot(A);
    CHECK(u.m.LeaseOf(2)->partyEndDbMs == 3000);
    u.clk.now = 4000;
    CHECK(u.m.AcquireLease(2, B) == EnvResult::Ok && u.m.LeaseOf(2)->partyEndDbMs == 3000);
    World t;
    t.MakeParty({ 1, 2 });
    t.clk.now = 3000;
    uint64_t tk = 0;
    CHECK(t.m.TransferIn(2, A, t.s[2].epoch, 60000, &tk) == EnvResult::Ok && t.m.LeaseOf(2)->partyEndDbMs == 3000);
    t.clk.now = 3500;
    CHECK(t.m.ClaimTicket(tk, 1, B) == EnvResult::Ok && t.m.LeaseOf(2)->partyEndDbMs == 3000);
    CHECK(t.Inv());
}

// Leader disconnect -> random handoff with scripted entropy, rejection sampling, exclusions.
static void TestElection()
{
    {
        World w;
        w.MakeParty({ 1, 2, 3, 4 });
        const uint64_t g = w.G(1);
        // n = 3 (2,3,4): 2^64 mod 3 = 1, so UINT64_MAX is the only rejected value
        w.ent.q = { kMax, kMax - 1 };  // reject, then (MAX-1) % 3 = 2 -> member 4
        // R-39 Phase 0: going offline keeps the leader; the election is driven by the leader's explicit Leave.
        const PartyId p = w.m.PartyOf(1);
        auto off = w.Release(1, ReleaseMode::Offline);
        CHECK(off.value.result == Result::Ok && w.ent.draws == 0 && w.m.Leader(p) == 1 && w.m.Generation(p) == g);
        CHECK(w.m.PresenceOf(1)->state == PresenceState::Offline && w.m.PartyOf(1) == p);
        uint64_t e = 0;  // reconnect within grace: still the leader
        CHECK(w.m.AcquireLease(1, A, &e) == EnvResult::Ok);
        auto fin = w.m.FinalizeLoginPresence({ A, 1, e, 99 });
        CHECK(fin.value.result == Result::Ok && w.m.Leader(p) == 1 && w.m.Generation(p) == g);
        w.s[1] = World::Sess{ A, e, 99, fin.value.presenceSeq, 0 };
        auto r = w.Release(1, ReleaseMode::Leave);
        CHECK(r.status == Status::Ok && r.value.result == Result::Ok && w.ent.draws == 2);
        CHECK(w.m.Leader(p) == 4 && !w.m.PendingElection(p) && w.m.Generation(p) == g + 1);
        CHECK(w.m.PresenceOf(1)->state == PresenceState::Tombstone && w.m.PartyOf(1) == 0);
        CHECK(w.Inv());
    }
    {   // n = 6: rem = 2^64 mod 6 = 4; MAX-4 accepted, MAX-3 rejected
        World w;
        w.MakeParty({ 1, 2, 3, 4, 5, 6, 7 });
        w.ent.q = { kMax - 3, kMax - 2, kMax - 1, kMax, kMax - 4 };
        CHECK(w.Release(1, ReleaseMode::Leave).value.result == Result::Ok);
        CHECK(w.ent.draws == 5);
        const uint64_t idx = (kMax - 4) % 6;  // eligible order 2..7
        CHECK(w.m.Leader(w.m.PartyOf(2)) == CharId(2 + idx));
    }
    {   // n = 2: rem = 0, MAX accepted -> index 1
        World w;
        w.MakeParty({ 1, 2, 3 });
        w.ent.q = { kMax };
        CHECK(w.Release(1, ReleaseMode::Leave).value.result == Result::Ok && w.m.Leader(w.m.PartyOf(2)) == 3);
    }
    {   // 16 rejections -> Io, nothing changed; entropy failure -> Io
        World w;
        w.MakeParty({ 1, 2, 3, 4 });
        const State b = w.m.GetState();
        for (int i = 0; i < 16; ++i) w.ent.q.push_back(kMax);
        w.ent.q.push_back(0);  // a 17th draw would be accepted; it must never be taken
        auto r = w.Release(1, ReleaseMode::Leave);
        CHECK(r.status == Status::Io && w.m.GetState() == b && w.ent.draws == 16);
        w.ent.q.clear();
        w.ent.failWhenEmpty = true;
        CHECK(w.Release(1, ReleaseMode::Leave).status == Status::Io && w.m.GetState() == b);
        w.ent.failWhenEmpty = false;
        // committed elections are never rerolled: a retry of the same release is refused by the fence
        MutationAuth au = w.Au(1);
        CHECK(w.m.ReleasePresenceAndLease(au, ReleaseMode::Leave).value.result == Result::Ok);
        const int d = w.ent.draws;
        const CharId leader = w.m.Leader(w.m.PartyOf(2));
        CHECK(w.m.ReleasePresenceAndLease(au, ReleaseMode::Leave).value.result == kLeaseExpired);
        CHECK(w.ent.draws == d && w.m.Leader(w.m.PartyOf(2)) == leader);
    }
    {   // exclusions: offline, in transfer, unregistered node, expired lease, logout intent -> pending
        World w;
        w.MakeParty({ 1, 2, 3, 4, 5, 6 });
        CHECK(w.Release(2, ReleaseMode::Offline).value.result == Result::Ok);  // offline
        CHECK(w.m.TransferIn(3, A, w.s[3].epoch, 60000) == EnvResult::Ok);   // in transfer
        CHECK(w.Login(7, B));
        w.m.MutableStateForTest().presence[4].node = 2;  // forge: 4 claims node B -> lease owner mismatch
        w.m.MutableStateForTest().leases[4].ownerNode = 2;
        w.m.MutableStateForTest().registry[2].registrationEpoch = 0;  // node 2 not allowed
        w.m.MutableStateForTest().leases[5].expiresDbMs = w.clk.now;  // expired
        CHECK(w.Intent(6).value.result == Result::Ok);  // 6 leaves (intent)
        const PartyId p = w.m.PartyOf(1);
        const uint64_t g = w.m.Generation(p);
        const int d = w.ent.draws;
        CHECK(w.Release(1, ReleaseMode::Leave).value.result == Result::Ok);  // explicit leave: old rule (pending)
        CHECK(w.m.PendingElection(p) && w.m.PartyOf(1) == 0 && w.m.Generation(p) == g + 1 && w.ent.draws == d);
        CHECK(w.Inv());
    }
}

// All members offline -> pending; leader-only ops refused; first returning member elects.
static void TestPendingAndElectOnReturn()
{
    World w;
    w.MakeParty({ 1, 2, 3 });
    CHECK(w.Login(4));
    CHECK(w.Invite(1, 4) == Result::Ok);  // invite issued before the pending state
    CHECK(w.Release(2, ReleaseMode::Offline).value.result == Result::Ok);
    CHECK(w.Release(3, ReleaseMode::Offline).value.result == Result::Ok);
    const PartyId p = w.m.PartyOf(1);
    const uint64_t g = w.m.Generation(p);
    CHECK(w.Release(1, ReleaseMode::Offline).value.result == Result::Ok);
    // R-39 Phase 0: an all-offline party keeps its offline leader (no pending, no generation change) ...
    CHECK(!w.m.PendingElection(p) && w.m.Generation(p) == g && w.m.Leader(p) == 1 && w.m.InviteFor(4));
    // ... pending_election now arises only from an explicit leader Leave or the v14 migration: fixture (migration).
    w.m.MutableStateForTest().parties[p].pendingElection = true;
    w.m.MutableStateForTest().parties[p].party.generation = g + 1;
    // O13(b): Accept into a pending party -> LeaderPending, recorded, invite kept, nothing else changed
    const std::size_t ds = w.m.DedupeSize(4);
    CHECK(w.Accept(4) == kLeaderPending && w.m.InviteFor(4) && w.m.DedupeSize(4) == ds + 1 && w.m.PartyOf(4) == 0);
    CHECK(w.m.Generation(p) == g + 1);
    // 3 returns: elected (only eligible member), pending cleared, +1, all old invites dropped
    uint64_t e = 0;
    CHECK(w.m.AcquireLease(3, A, &e) == EnvResult::Ok);
    auto f = w.m.FinalizeLoginPresence({ A, 3, e, 50 });
    CHECK(f.value.result == Result::Ok && w.m.Leader(p) == 3 && !w.m.PendingElection(p) && w.m.Generation(p) == g + 2);
    CHECK(!w.m.InviteFor(4));
    CHECK(w.Inv());
    // LeaderPending for Invite / Kick / Delegate (fixture: pending set directly on a live leader)
    World v;
    v.MakeParty({ 1, 2, 3 });
    CHECK(v.Login(4));
    const PartyId q = v.m.PartyOf(1);
    v.m.MutableStateForTest().parties[q].pendingElection = true;
    const uint64_t gq = v.m.Generation(q);
    const std::size_t d1 = v.m.DedupeSize(1);
    CHECK(v.Invite(1, 4) == kLeaderPending);
    CHECK(v.Kick(1, 2) == kLeaderPending);
    CHECK(v.Delegate(1, 2) == kLeaderPending);
    CHECK(v.Kick(1, 1) == Result::SelfTarget);  // Core checks precede LeaderPending
    CHECK(v.Kick(2, 3) == Result::NotLeader);
    CHECK(v.m.Generation(q) == gq && v.m.DedupeSize(1) == d1 + 4);
    CHECK(v.Leave(2) == Result::Ok);  // a non-leader may still leave
}

// Migration: every member unbound with origin M, every party pending; elect-on-return; late members removed.
static void TestMigration()
{
    World w;
    w.MakeParty({ 1, 2, 3 });
    CHECK(w.Login(9));
    w.clk.now = 50000;
    w.m.MigrateFromV14ForTest();
    const PartyId p = w.m.PartyOf(1);
    CHECK(w.m.PendingElection(p) && w.m.PresenceOf(2)->state == PresenceState::Unbound &&
          w.m.PresenceOf(2)->offlineSinceDbMs == 50000 && w.m.PresenceOf(9)->state == PresenceState::Tombstone);
    CHECK(w.Inv());
    // a migrated member has no authority
    CHECK(w.Leave(2) == kLeaseExpired);
    w.clk.now = 60000;
    uint64_t e = 0;
    CHECK(w.m.AcquireLease(2, B, &e) == EnvResult::Ok);
    CHECK(w.m.FinalizeLoginPresence({ B, 2, e, 1 }).value.result == Result::Ok);
    CHECK(w.m.Leader(p) == 2 && !w.m.PendingElection(p));
    w.s[2] = World::Sess{ B, e, 1, w.m.PresenceOf(2)->presenceSeq, 0 };
    // M + g: members 1 and 3 never came back -> removed by the sweep
    for (int64_t t = 60000; t < 350000; t += 20000) { w.clk.now = t; w.Renew(2); }
    w.clk.now = 350000;
    w.Renew(2);
    auto sw = w.m.SweepExpiredBindings(B, 64);
    CHECK(sw.value.left == 2);
    CHECK(w.m.PartyOf(1) == 0 && w.m.PartyOf(3) == 0 && w.m.PartyOf(2) == p);
    CHECK(w.Inv());
}

// R4-C02: leader's lease expired, no sweep; the invitee still accepts; after the sweep the invite is gone.
static void TestC02()
{
    World w;
    w.MakeParty({ 1, 2, 3 });
    CHECK(w.Login(4));
    CHECK(w.Login(5));
    w.clk.now = 20000;
    w.Renew(2); w.Renew(3); w.Renew(4); w.Renew(5);
    CHECK(w.Invite(1, 4) == Result::Ok);
    const int64_t ea = w.m.LeaseOf(1)->expiresDbMs;
    w.clk.now = ea;  // leader 1 expired
    // O13(a): the expired inviter cannot issue a new invite; nothing recorded
    const State b = w.m.GetState();
    CHECK(w.Invite(1, 5) == kLeaseExpired && w.m.GetState() == b);
    CHECK(w.Accept(4) == Result::Ok);
    const PartyId p = w.m.PartyOf(1);
    CHECK(w.m.PartyOf(4) == p && w.m.PresenceOf(1)->state == PresenceState::Online && !w.m.PendingElection(p));
    CHECK(w.Inv());
    // a refused client op by a member of a party with a dead leader writes nothing and never elects
    MutationAuth bad = w.Au(2);
    bad.who.leaseEpoch = 99;
    const State b2 = w.m.GetState();
    const int d = w.ent.draws;
    CHECK(w.m.Leave(bad, w.G(2)).value.result == kLeaseNotOwner && w.m.GetState() == b2 && w.ent.draws == d);
    // after the first sweep: 1 offline but still the leader (R-39 Phase 0: no election on going offline)
    auto sw = w.m.SweepExpiredBindings(A, 64);
    CHECK(sw.value.markedOffline >= 1 && w.m.Leader(p) == 1 && w.ent.draws == d);
    CHECK(w.m.PresenceOf(1)->offlineSinceDbMs == ea);
    CHECK(w.Inv());
}

// Delegate target expiry at the final clock (R4-C01 / A1).
static void TestDelegateTarget()
{
    for (int c = 0; c < 4; ++c) {
        World w;
        w.MakeParty({ 1, 2, 3 });
        w.clk.now = 10000;
        w.Renew(1);  // actor expires at 40000; target 2 expires at 31000
        const int64_t E = w.m.LeaseOf(2)->expiresDbMs;
        const PartyId p = w.m.PartyOf(1);
        const State b = w.m.GetState();
        MutationAuth au = w.Au(1);
        if (c == 0) {  // now_d < E <= now_f: TargetUnbound, full rollback
            w.clk.script = { E - 5, E };
            auto r = w.m.Delegate(au, w.G(1), 2);
            CHECK(r.value.result == kTargetUnbound && w.m.GetState() == b);
            // a retry of the same request now records TargetUnbound at M9
            w.clk.script.clear();
            w.clk.now = E;
            auto r2 = w.m.Delegate(au, w.G(1), 2);
            CHECK(r2.value.result == kTargetUnbound && !r2.value.replayed && w.m.DedupeSize(1) == b.dedupe.at(1).begin()->second.entries.size() + 1);
            CHECK(w.m.Delegate(au, w.G(1), 2).value.replayed);
        } else if (c == 1) {  // now_f = E - 1: Ok
            w.clk.script = { E - 5, E - 1 };
            CHECK(w.m.Delegate(au, w.G(1), 2).value.result == Result::Ok && w.m.Leader(p) == 2);
        } else if (c == 2) {  // actor and target both expired at now_f: actor precedence
            const int64_t Ea = w.m.LeaseOf(1)->expiresDbMs;
            w.m.MutableStateForTest().leases[2].expiresDbMs = Ea;
            const State b2 = w.m.GetState();
            w.clk.script = { Ea - 5, Ea };
            CHECK(w.m.Delegate(au, w.G(1), 2).value.result == kLeaseExpired && w.m.GetState() == b2);
        } else {  // offline target: recorded TargetUnbound at now_d
            CHECK(w.Release(3, ReleaseMode::Offline).value.result == Result::Ok);
            CHECK(w.Delegate(1, 3) == kTargetUnbound && w.m.Leader(p) == 1);
        }
        CHECK(w.Inv());
    }
}

// GEN-1 / GEN-2 at UINT64_MAX - 1 and UINT64_MAX for every transition kind.
static void TestGeneration()
{
    enum Sc { OffLeader, OffPending, IntentLeader, LeaveLeader, FinalizeClears, FinalizeExpiry, SweepElect, DelegateOk,
              DelegateUnbound, LastLeave, OffNonLeader, KickNonLeader, Count };
    for (int sc = 0; sc < Count; ++sc) {
        for (uint64_t g : { kMax - 1, kMax }) {
            World w;
            if (sc == LastLeave) w.MakeParty({ 1 }); else w.MakeParty({ 1, 2, 3 });
            const PartyId p = w.m.PartyOf(1);
            // pre-steps at a normal generation
            if (sc == OffPending || sc == FinalizeClears) {
                CHECK(w.Release(2, ReleaseMode::Offline).value.result == Result::Ok);
                CHECK(w.Release(3, ReleaseMode::Offline).value.result == Result::Ok);
            }
            if (sc == FinalizeClears) {  // R-39 Phase 0: offline keeps the leader; pending via the migration fixture
                CHECK(w.Release(1, ReleaseMode::Offline).value.result == Result::Ok && !w.m.PendingElection(p));
                w.m.MutableStateForTest().parties[p].pendingElection = true;
            }
            if (sc == FinalizeExpiry) {
                CHECK(w.Release(3, ReleaseMode::Offline).value.result == Result::Ok);
                w.clk.now += 300000;
            }
            if (sc == SweepElect) {
                w.clk.now = w.m.LeaseOf(1)->expiresDbMs - 1;
                w.Renew(2); w.Renew(3);
                w.clk.now += 1;  // 1 expired (crash)
            }
            if (sc == DelegateUnbound) CHECK(w.Release(2, ReleaseMode::Offline).value.result == Result::Ok);
            w.m.SetGenerationForTest(p, g);
            const State b = w.m.GetState();
            bool recorded = false;
            Result r = Result::Ok;
            Status st = Status::Ok;
            bool presenceOnly = false;
            switch (sc) {
            case OffLeader: case OffPending:  // R-39 Phase 0: presence-only (no election, no generation change)
                r = w.Release(1, ReleaseMode::Offline).value.result; presenceOnly = true; break;
            case IntentLeader: r = w.Intent(1).value.result; break;
            case LeaveLeader: r = w.Leave(1); recorded = true; break;
            case FinalizeClears: case FinalizeExpiry: {
                uint64_t e = 0;
                CHECK(w.m.AcquireLease(3, A, &e) == EnvResult::Ok);
                const State b2 = w.m.GetState();
                auto f = w.m.FinalizeLoginPresence({ A, 3, e, 1000 });
                r = f.value.result;
                CHECK(ValidReceipt(f.value));
                if (g == kMax) CHECK(w.m.GetState() == b2);
                break;
            }
            case SweepElect: {
                auto s = w.m.SweepExpiredBindings(A, 64);
                st = s.status;
                presenceOnly = true;  // R-39 Phase 0: marking the dead leader offline is presence-only
                r = s.value.markedOffline == 1 && s.value.exhausted == 0 ? Result::Ok : Result::InvalidId;
                break;
            }
            case DelegateOk: r = w.Delegate(1, 2); recorded = true; break;
            case DelegateUnbound: r = w.Delegate(1, 2); recorded = true; break;  // IdsExhausted precedes TargetUnbound
            case LastLeave: r = w.Leave(1); recorded = true; break;
            case OffNonLeader: r = w.Release(2, ReleaseMode::Offline).value.result; presenceOnly = true; break;
            case KickNonLeader: r = w.Kick(1, 2); recorded = true; break;
            }
            CHECK(st == Status::Ok);
            const bool expectOk = presenceOnly || g == kMax - 1;
            if (sc == DelegateUnbound && g == kMax - 1) {
                CHECK(r == kTargetUnbound && w.m.Generation(p) == g);
            } else if (expectOk) {
                CHECK(r == Result::Ok);
                if (presenceOnly) CHECK(w.m.Generation(p) == g);
                else if (sc != LastLeave) CHECK(w.m.Generation(p) == kMax);
                else CHECK(!w.m.FindParty(p));
            } else {
                CHECK(r == Result::IdsExhausted);
                if (recorded) {
                    State x = w.m.GetState();
                    x.dedupe = b.dedupe;
                    CHECK(x == b);
                } else if (sc != FinalizeClears && sc != FinalizeExpiry) {
                    CHECK(w.m.GetState() == b);
                }
                if (sc == OffLeader) CHECK(w.m.LeaseOf(1)->expiresDbMs > 0);  // lease still live after the refusal
            }
            CHECK(w.Inv());
        }
    }
    // GEN-2: a deletion counts as a change, also on composite paths (intent, release Leave, sweep Leave)
    for (int k = 0; k < 3; ++k) {
        for (uint64_t g : { kMax - 1, kMax }) {
            World w;
            w.MakeParty({ 1 });
            const PartyId p = w.m.PartyOf(1);
            if (k == 2) CHECK(w.Release(1, ReleaseMode::Offline).value.result == Result::Ok);
            w.m.SetGenerationForTest(p, g);
            const State b = w.m.GetState();
            Result r = Result::Ok;
            if (k == 0) r = w.Intent(1).value.result;
            else if (k == 1) r = w.Release(1, ReleaseMode::Leave).value.result;
            else {
                w.clk.now += 400000;
                auto sw = w.m.SweepExpiredBindings(A, 64);
                r = sw.value.exhausted == 1 ? Result::IdsExhausted : (sw.value.left == 1 ? Result::Ok : Result::InvalidId);
            }
            if (g == kMax) CHECK(r == Result::IdsExhausted && w.m.GetState() == b);
            else CHECK(r == Result::Ok && !w.m.FindParty(p));
        }
    }
    // leader Leave with an eligible peer bumps exactly once
    World w;
    w.MakeParty({ 1, 2, 3 });
    const PartyId p = w.m.PartyOf(1);
    const uint64_t g = w.m.Generation(p);
    CHECK(w.Leave(1) == Result::Ok && w.m.Generation(p) == g + 1 && w.m.Leader(p) == 2);
}

// Logout intent and its replays (R4-C04 / A4), the TTL race, foreign peers.
static void TestLogout()
{
    {
        World w;
        w.MakeParty({ 1, 2, 3 });
        const PartyId p = w.m.PartyOf(1);
        MutationAuth au = w.Au(1);
        auto r = w.m.RecordLogoutIntent(au);
        CHECK(r.value.result == Result::Ok && !r.value.replayed && w.m.PartyOf(1) == 0 && w.m.Leader(p) == 2);
        CHECK(w.m.PresenceOf(1)->logoutIntent && w.m.PresenceOf(1)->state == PresenceState::Online);
        const State b = w.m.GetState();
        auto rr = w.m.RecordLogoutIntent(au);  // lost-commit retry
        CHECK(rr.value.result == Result::Ok && rr.value.replayed && w.m.GetState() == b);
        CHECK(w.Create(1) == kBindingMismatch);
        auto gr = w.m.AuthorizeGrant(S, 1, 2);
        CHECK(gr.value.result == kSenderUnbound && ValidGrantDecision(gr.value, 1, 2));
        // identical and Keep finalize replays refused, nothing written
        auto f1 = w.m.FinalizeLoginPresence({ A, 1, w.s[1].epoch, w.s[1].sg });
        auto f2 = w.m.FinalizeLoginPresence({ A, 1, w.s[1].epoch, w.s[1].sg + 1 });
        CHECK(f1.value.result == kBindingMismatch && f2.value.result == kBindingMismatch && ValidReceipt(f1.value) &&
              ValidReceipt(f2.value) && w.m.GetState() == b);
        // partyless release: PS = {actor}; one attempt, tombstone, marker = now_f
        int hookCalls = 0;
        w.m.SetPlanHookForTest([&](int) { ++hookCalls; });
        auto rel = w.Release(1, ReleaseMode::Leave);
        w.m.SetPlanHookForTest(nullptr);
        CHECK(rel.value.result == Result::Ok && hookCalls == 1 && w.m.LastAttempts() == 1);
        CHECK(w.m.PresenceOf(1)->state == PresenceState::Tombstone && w.m.LeaseOf(1)->expiresDbMs == 0 &&
              w.m.LeaseOf(1)->partyEndDbMs == w.clk.now);
        // a new login (takeover, new epoch) finalizes normally
        uint64_t e = 0;
        CHECK(w.m.AcquireLease(1, A, &e) == EnvResult::Ok && e == w.s[1].epoch + 1);
        CHECK(w.m.FinalizeLoginPresence({ A, 1, e, 777 }).value.result == Result::Ok);
        CHECK(w.Inv());
    }
    {   // TTL race: intent, lease lapses, release refused, sweep tombstones (no grace, no election)
        World w;
        w.MakeParty({ 1, 2 });
        CHECK(w.Intent(2).value.result == Result::Ok);
        w.clk.now = w.m.LeaseOf(2)->expiresDbMs;
        CHECK(w.Release(2, ReleaseMode::Leave).value.result == kLeaseExpired);
        const int d = w.ent.draws;
        auto sw = w.m.SweepExpiredBindings(A, 64);
        CHECK(sw.value.tombstoned >= 1 && w.m.PresenceOf(2)->state == PresenceState::Tombstone && w.ent.draws == d);
        CHECK(w.Inv());
    }
    {   // intent on an expired lease; foreign peer
        World w;
        w.MakeParty({ 1, 2 });
        const State b = w.m.GetState();
        MutationAuth f = w.Au(2);
        f.map = B;
        CHECK(w.m.RecordLogoutIntent(f).value.result == kLeaseNotOwner && w.m.GetState() == b);
        w.clk.now = w.m.LeaseOf(2)->expiresDbMs;
        const State b2 = w.m.GetState();
        CHECK(w.Intent(2).value.result == kLeaseExpired && w.m.GetState() == b2 && w.m.PartyOf(2) != 0);
    }
    {   // applied transfer finalize replay after an intent -> BindingMismatch
        World w;
        w.MakeParty({ 1, 2 });
        uint64_t t = 0, ce = 0;
        CHECK(w.m.TransferIn(2, A, w.s[2].epoch, 60000, &t) == EnvResult::Ok);
        CHECK(w.m.ClaimTicket(t, 5, B, &ce) == EnvResult::Ok);
        const TransferFence fe{ 2, B, ce };
        auto f = w.m.FinalizeTransferWithPresence(B, t, 5, fe, 40);
        CHECK(f.value.result == Result::Ok && w.m.PartyOf(2) != 0);
        w.s[2] = World::Sess{ B, ce, 40, f.value.presenceSeq, 0 };
        CHECK(w.Intent(2).value.result == Result::Ok);
        const State b = w.m.GetState();
        auto rp = w.m.FinalizeTransferWithPresence(B, t, 5, fe, 40);
        CHECK(rp.value.result == kBindingMismatch && ValidReceipt(rp.value) && w.m.GetState() == b);
    }
}

// Release (R5.1 order): FR at now_f crossing the actor's expiry and the winner's expiry; clock consistency.
static void TestReleaseFr()
{
    for (int c = 0; c < 2; ++c) {
        World w;
        w.MakeParty({ 1, 2, 3 });
        const int64_t E = w.m.LeaseOf(2)->expiresDbMs;
        const State b = w.m.GetState();
        MutationAuth au = w.Au(2);
        w.clk.script = { E - 10, c == 0 ? E : E - 1 };
        auto r = w.m.ReleasePresenceAndLease(au, ReleaseMode::Offline);
        if (c == 0) {
            CHECK(r.value.result == kLeaseExpired && w.m.GetState() == b);
            w.clk.now = E + 50000;
            CHECK(w.m.ComputeOrigin(2, w.clk.now).origin == E);  // a later sweep uses the lease expiry
        } else {
            CHECK(r.value.result == Result::Ok);
            CHECK(w.m.LeaseOf(2)->partyEndDbMs == E - 1 && w.m.PresenceOf(2)->offlineSinceDbMs == E - 1);
            CHECK(w.m.LeaseOf(2)->expiresDbMs == 0);
        }
        CHECK(w.Inv());
    }
    // the actor's leader Leave also rolls back when FR crosses the expiry (no Leave, no election)
    {
        World w;
        w.MakeParty({ 1, 2, 3 });
        const int64_t E = w.m.LeaseOf(1)->expiresDbMs;
        const State b = w.m.GetState();
        MutationAuth au = w.Au(1);
        w.clk.script = { E - 10, E };
        CHECK(w.m.ReleasePresenceAndLease(au, ReleaseMode::Leave).value.result == kLeaseExpired && w.m.GetState() == b);
    }
    // winner expiry immediately before FR: restart; next attempt sees W ineligible -> pending
    for (int c = 0; c < 3; ++c) {
        World w;
        w.MakeParty({ 1, 2, 3 });
        CHECK(w.Release(3, ReleaseMode::Offline).value.result == Result::Ok);  // only 2 can win
        w.clk.now = 15000;
        w.Renew(1);  // 1 live until 45000; W = 2 expires at 31000
        const int64_t E = w.m.LeaseOf(2)->expiresDbMs;
        const PartyId p = w.m.PartyOf(1);
        MutationAuth au = w.Au(1);
        if (c == 0) {
            w.clk.script = { E - 10, E, E + 1, E + 2 };
            auto r = w.m.ReleasePresenceAndLease(au, ReleaseMode::Leave);  // R-39 Phase 0: only Leave elects
            CHECK(r.value.result == Result::Ok && w.m.LastAttempts() == 2 && w.m.PendingElection(p));
            CHECK(w.m.PartyOf(1) == 0 && w.m.LeaseOf(1)->partyEndDbMs == E + 2);
        } else if (c == 1) {
            w.clk.script = { E - 10, E - 1 };
            CHECK(w.m.ReleasePresenceAndLease(au, ReleaseMode::Leave).value.result == Result::Ok && w.m.Leader(p) == 2);
        } else {  // the winner's expiry crosses FR on every attempt -> Io after 3 attempts, nothing changed
            int64_t t = E - 100;
            w.m.SetPlanHookForTest([&](int) { w.m.MutableStateForTest().leases[2].expiresDbMs = t + 1; });
            w.clk.script = { t, t + 1, t, t + 1, t, t + 1 };
            const State b = w.m.GetState();
            auto r = w.m.ReleasePresenceAndLease(au, ReleaseMode::Leave);
            w.m.SetPlanHookForTest(nullptr);
            State x = w.m.GetState();
            x.leases[2] = b.leases.at(2);
            CHECK(r.status == Status::Io && w.m.LastAttempts() == 3 && x == b);
        }
    }
    // retry after an applied release -> LeaseExpired; after a takeover -> LeaseNotOwner
    {
        World w;
        w.MakeParty({ 1, 2 });
        MutationAuth au = w.Au(2);
        CHECK(w.m.ReleasePresenceAndLease(au, ReleaseMode::Leave).value.result == Result::Ok);
        CHECK(w.m.ReleasePresenceAndLease(au, ReleaseMode::Leave).value.result == kLeaseExpired);
        CHECK(w.m.AcquireLease(2, B) == EnvResult::Ok);
        CHECK(w.m.ReleasePresenceAndLease(au, ReleaseMode::Leave).value.result == kLeaseNotOwner);
    }
    // postcondition failure (I-PB broken, W1 cannot write the marker) -> Io, rollback
    {
        World w;
        w.MakeParty({ 1, 2 });
        w.m.MutableStateForTest().leases[2].partyEpoch = 999;
        const State b = w.m.GetState();
        CHECK(w.Release(2, ReleaseMode::Offline).status == Status::Io && w.m.GetState() == b);
    }
    // clock consistency: rule 1 and rule 3 give the same origin
    {
        World w;
        w.MakeParty({ 1, 2 });
        w.clk.script = { 4000, 4500 };
        CHECK(w.Release(2, ReleaseMode::Offline).value.result == Result::Ok);
        CHECK(w.m.PresenceOf(2)->offlineSinceDbMs == 4500 && w.m.LeaseOf(2)->partyEndDbMs == 4500);
        CHECK(w.Inv());
    }
}

// Transfer: hard deadline F at both clocks, applied replay, source kept, in-flight sweep, T1 renewing forever.
static void TestTransfer()
{
    for (int c = 0; c < 5; ++c) {
        World w;
        w.MakeParty({ 1, 2, 3 });
        uint64_t t = 0, ce = 0;
        CHECK(w.m.TransferIn(1, A, w.s[1].epoch, 60000, &t) == EnvResult::Ok);  // the leader transfers
        CHECK(w.m.ClaimTicket(t, 3, B, &ce) == EnvResult::Ok);
        const int64_t F = w.m.Ticket(t)->finalizeByDbMs;
        CHECK(F == w.clk.now + 30000);
        const TransferFence fe{ 1, B, ce };
        // claimant keeps its lease live well beyond F
        for (int64_t s = w.clk.now + 20000; s < F + 50000; s += 20000) {
            w.clk.now = s;
            CHECK(w.m.RenewLease(1, B, ce) == EnvResult::Ok);
        }
        const PartyId p = w.m.PartyOf(1);
        const State b = w.m.GetState();
        PaResult<PresenceReceipt> r;
        switch (c) {
        case 0: w.clk.script = { F - 1, F - 1 }; break;
        case 1: w.clk.script = { F - 1, F }; break;
        case 2: w.clk.script = { F, F }; break;
        case 3: w.clk.script = { F + 1, F + 1 }; break;
        default: w.clk.script = { F - 1, F - 1 }; break;
        }
        r = w.m.FinalizeTransferWithPresence(B, t, 3, fe, 70);
        CHECK(ValidReceipt(r.value));
        if (c == 0 || c == 4) {
            CHECK(r.value.result == Result::Ok && w.m.Leader(p) == 1 && w.m.Ticket(t)->state == TicketState::Finalized);
            CHECK(w.m.LeaseOf(1)->partyEpoch == ce);
        } else {
            CHECK(r.value.result == kTransferDeadline && w.m.GetState() == b);
        }
        if (c == 4) {  // applied replay at F, F+1 and far later: Ok replayed (exempt), no write
            for (int64_t at : { F, F + 1, F + 40000 }) {
                w.clk.script.clear();
                w.clk.now = at;
                const State b2 = w.m.GetState();
                auto rp = w.m.FinalizeTransferWithPresence(B, t, 3, fe, 70);
                CHECK(rp.value.result == Result::Ok && rp.value.replayed && !rp.value.graceExpiredLeave &&
                      rp.value.presenceSeq == r.value.presenceSeq && w.m.GetState() == b2);
            }
            CHECK(w.m.FinalizeTransferWithPresence(B, t, 3, fe, 71).value.result == Result::StaleSession);
        }
        CHECK(w.Inv());
    }
    // in flight: sweep skips; leader transfer causes no election; T1 renews forever -> in flight only until F
    World w;
    w.MakeParty({ 1, 2, 3 });
    uint64_t t = 0, ce = 0;
    CHECK(w.m.TransferIn(1, A, w.s[1].epoch, 60000, &t) == EnvResult::Ok);
    const PartyId p = w.m.PartyOf(1);
    const uint64_t g = w.m.Generation(p);
    CHECK(!w.m.Eligible(1, w.clk.now));
    auto sw = w.m.SweepExpiredBindings(A, 64);
    CHECK(sw.value.markedOffline == 0 && w.m.Leader(p) == 1 && w.m.Generation(p) == g);
    CHECK(w.m.ClaimTicket(t, 3, B, &ce) == EnvResult::Ok);
    const int64_t F = w.m.Ticket(t)->finalizeByDbMs;
    for (int64_t s = w.clk.now + 10000; s <= F + 10000; s += 10000) {
        w.clk.now = s;
        CHECK(w.m.RenewLease(1, B, ce) == EnvResult::Ok);
        w.Renew(2); w.Renew(3);
        if (s < F) {
            w.m.SweepExpiredBindings(A, 64);
            CHECK(w.m.PresenceOf(1)->state == PresenceState::Online);
        }
    }
    w.clk.now = F;
    w.m.SweepExpiredBindings(A, 64);
    CHECK(w.m.PresenceOf(1)->state == PresenceState::Offline && w.m.PresenceOf(1)->offlineSinceDbMs == F);
    CHECK(w.m.Leader(p) == 1 && w.m.Generation(p) == g);  // R-39 Phase 0: offline leader keeps leading
    CHECK(w.Inv());
}

// Grant / delivery.
static void TestGrantDelivery()
{
    World w;
    w.MakeParty({ 1, 2, 3 });
    CHECK(w.Login(4, B));
    auto g = w.m.AuthorizeGrant(S, 1, 2);
    CHECK(g.value.result == Result::Ok && ValidGrantDecision(g.value, 1, 2));
    CHECK(w.m.AuthorizeBoundDelivery(S, g.value.grant).value == Result::Ok);
    CHECK(w.m.AuthorizeGrant(A, 1, 2).value.result == kPeerUnauthorized);
    CHECK(w.m.AuthorizeGrant(PeerIdentity{ 9, 1 }, 1, 2).value.result == kPeerUnauthorized);
    CHECK(w.m.AuthorizeGrant(S, 1, 4).value.result == Result::RecipientNotMember);
    CHECK(w.m.AuthorizeGrant(S, 4, 1).value.result == Result::SenderNotMember);
    CHECK(w.m.AuthorizeGrant(S, 0, 1).value.result == Result::InvalidId);
    for (CharId x : { 1, 2, 4 }) for (CharId y : { 1, 2, 4 }) CHECK(ValidGrantDecision(w.m.AuthorizeGrant(S, x, y).value, x, y));
    // FC expiry crossing -> RecipientUnbound
    w.clk.now = 5000;
    w.Renew(1); w.Renew(3);
    g = w.m.AuthorizeGrant(S, 1, 2);
    const int64_t E = w.m.LeaseOf(2)->expiresDbMs;
    w.clk.script = { E - 1, E };
    CHECK(w.m.AuthorizeBoundDelivery(S, g.value.grant).value == kRecipientUnbound);
    w.clk.script = { E - 1, E };
    auto g2 = w.m.AuthorizeGrant(S, 1, 2);
    CHECK(g2.value.result == kRecipientUnbound && g2.value.grant == BoundGrant{});
    w.clk.script.clear();
    w.clk.now = 5000;
    // offline recipient / sender
    CHECK(w.Release(3, ReleaseMode::Offline).value.result == Result::Ok);
    CHECK(w.m.AuthorizeGrant(S, 1, 3).value.result == kRecipientUnbound);
    CHECK(w.m.AuthorizeGrant(S, 3, 1).value.result == kSenderUnbound);
    // generation change -> StaleGeneration; kick -> RecipientNotMember
    auto g3 = w.m.AuthorizeGrant(S, 1, 2);
    CHECK(g3.value.result == Result::Ok);
    CHECK(w.Kick(1, 3) == Result::Ok);
    CHECK(w.m.AuthorizeBoundDelivery(S, g3.value.grant).value == Result::StaleGeneration);
    auto g4 = w.m.AuthorizeGrant(S, 1, 2);
    CHECK(w.Kick(1, 2) == Result::Ok);
    CHECK(w.m.AuthorizeBoundDelivery(S, g4.value.grant).value == Result::RecipientNotMember);
    // reconnect (new presenceSeq) -> SessionMismatch
    World v;
    v.MakeParty({ 1, 2 });
    auto h = v.m.AuthorizeGrant(S, 1, 2);
    CHECK(v.m.FinalizeLoginPresence({ A, 2, v.s[2].epoch, v.s[2].sg + 1 }).value.result == Result::Ok);
    CHECK(v.m.AuthorizeBoundDelivery(S, h.value.grant).value == Result::SessionMismatch);
    // Social node equal to a presence node: that presence is not Allowed(Map)
    v.m.MutableStateForTest().presence[2].node = S.node;
    CHECK(v.m.AuthorizeGrant(S, 1, 2).value.result == kRecipientUnbound);
}

// Planner-set validation and bounded restart.
static void TestPlanRestart()
{
    World w;
    w.MakeParty({ 1, 2, 3 });
    CHECK(w.Login(4));
    CHECK(w.Invite(1, 4) == Result::Ok);
    const uint64_t iid = w.m.InviteFor(4)->inviteId;
    MutationAuth acc = w.Au(4);
    bool fired = false;
    w.m.SetPlanHookForTest([&](int a) {
        if (a == 0 && !fired) { fired = true; CHECK(w.m.Accept(acc, 0, iid).value.result == Result::Ok); }
    });
    auto r = w.Release(2, ReleaseMode::Offline);
    w.m.SetPlanHookForTest(nullptr);
    CHECK(r.value.result == Result::Ok && w.m.LastAttempts() == 2 && w.m.PartyOf(4) == w.m.PartyOf(1));
    // a hook that moves a member to an unlocked node on every attempt -> Io after 3 attempts
    uint64_t n = 100;
    w.m.SetPlanHookForTest([&](int) { w.m.MutableStateForTest().presence[3].node = ++n; });
    auto r2 = w.Release(4, ReleaseMode::Offline);
    w.m.SetPlanHookForTest(nullptr);
    CHECK(r2.status == Status::Io && w.m.LastAttempts() == 3 && w.m.PresenceOf(4)->state == PresenceState::Online);
}

// Receipt invariant: graceExpiredLeave is never historical; a replay after a lost reply carries it false.
static void TestReceiptInvariant()
{
    World w;
    w.MakeParty({ 1, 2 });
    CHECK(w.Release(2, ReleaseMode::Offline).value.result == Result::Ok);
    w.clk.now += 300000;
    uint64_t e = 0;
    CHECK(w.m.AcquireLease(2, A, &e) == EnvResult::Ok);
    auto f = w.m.FinalizeLoginPresence({ A, 2, e, 5 });
    CHECK(f.value.result == Result::Ok && f.value.graceExpiredLeave && !f.value.replayed);
    const State b = w.m.GetState();
    auto rp = w.m.FinalizeLoginPresence({ A, 2, e, 5 });  // the first reply was lost
    CHECK(rp.value.result == Result::Ok && rp.value.replayed && !rp.value.graceExpiredLeave &&
          rp.value.presenceSeq == f.value.presenceSeq && w.m.GetState() == b);
    auto bad = w.m.FinalizeLoginPresence({ A, 2, e + 5, 5 });
    CHECK(bad.value.result == kLeaseNotOwner && bad.value.presenceSeq == 0 && !bad.value.replayed && ValidReceipt(bad.value));
    // transfer finalize: in-flight presence on a non-source binding is refused canonically
    CHECK(ValidReceipt(w.m.FinalizeTransferWithPresence(A, 77, 1, TransferFence{ 2, A, e }, 5).value));
    CHECK(w.m.FinalizeTransferWithPresence(A, 77, 1, TransferFence{ 2, B, e }, 5).value.result == kPeerUnauthorized);
}

// Randomized invariant fuzz: >= 2000 ops over every operation and context writer.
static void TestFuzz()
{
    for (uint64_t seed : { 1ULL, 2ULL, 3ULL }) {
        World w;
        std::mt19937_64 rng(seed);
        const int N = 10;
        for (CharId c = 1; c <= N; ++c) w.m.AddCharacter(c);
        std::map<CharId, uint64_t> maxSeq;
        std::map<CharId, uint64_t> ticketOf;
        int violations = 0, ops = 0;
        auto peer = [&]() { return rng() % 2 ? A : B; };
        for (int i = 0; i < 2500; ++i, ++ops) {
            w.clk.now += int64_t(rng() % 4000);
            if (rng() % 200 == 0) w.clk.now += 300000;
            const CharId c = CharId(rng() % N + 1), t = CharId(rng() % N + 1);
            const State before = w.m.GetState();
            std::map<PartyId, uint64_t> gens;
            for (auto& kv : before.parties) gens[kv.first] = kv.second.party.generation;
            bool mustBeUnchanged = false;
            const int op = int(rng() % 18);
            w.ent.fallback = rng();
            if (rng() % 50 == 0) w.ent.q = { kMax, kMax, rng() };
            auto sess = w.s.count(c) ? w.s[c] : World::Sess{};
            auto au = [&]() {
                MutationAuth a = w.Au(c);
                if (rng() % 15 == 0) a.who.leaseEpoch += 1;
                return a;
            };
            auto mut = [&](const PaResult<Outcome>& r) {
                if (r.status == Status::Ok && !RecordableResult(r.value.result)) mustBeUnchanged = true;
                if (r.status == Status::Ok && r.value.replayed) mustBeUnchanged = true;
            };
            switch (op) {
            case 0: case 1: {  // login (acquire + finalize)
                const PeerIdentity m = peer();
                uint64_t e = 0;
                if (w.m.AcquireLease(c, m, &e) == EnvResult::Ok) {
                    const uint64_t sg = rng() % 3 == 0 ? sess.sg : ++w.sgc;
                    auto r = w.m.FinalizeLoginPresence({ m, c, e, sg });
                    if (!ValidReceipt(r.value)) ++violations;
                    if (r.status == Status::Ok && r.value.result == Result::Ok) w.s[c] = World::Sess{ m, e, sg, r.value.presenceSeq, 0 };
                }
                break;
            }
            case 2: if (w.s.count(c)) w.m.RenewLease(c, w.s[c].map, w.s[c].epoch); break;
            case 3: mut(w.m.Create(au(), w.G(c))); break;
            case 4: mut(w.m.Invite(au(), w.G(c), t)); break;
            case 5: {
                auto* v = w.m.InviteFor(c);
                mut(w.m.Accept(au(), w.G(c), v ? v->inviteId : 1));
                break;
            }
            case 6: { auto* v = w.m.InviteFor(c); mut(w.m.Decline(au(), w.G(c), v ? v->inviteId : 1)); break; }
            case 7: mut(w.m.Leave(au(), w.G(c))); break;
            case 8: mut(w.m.Kick(au(), w.G(c), t)); break;
            case 9: mut(w.m.Delegate(au(), w.G(c), t)); break;
            case 10: {
                auto r = w.m.ReleasePresenceAndLease(au(), rng() % 2 ? ReleaseMode::Leave : ReleaseMode::Offline);
                if (r.status == Status::Ok && r.value.result != Result::Ok) mustBeUnchanged = true;
                break;
            }
            case 11: {
                auto r = w.m.RecordLogoutIntent(au());
                if (r.status == Status::Ok && (r.value.result != Result::Ok || r.value.replayed)) mustBeUnchanged = true;
                break;
            }
            case 12: w.m.SweepExpiredBindings(peer(), uint32_t(rng() % 70)); break;
            case 13: {
                auto r = w.m.AuthorizeGrant(S, c, t);
                mustBeUnchanged = true;
                if (r.status == Status::Ok && !ValidGrantDecision(r.value, c, t)) ++violations;
                if (r.status == Status::Ok && r.value.result == Result::Ok &&
                    w.m.AuthorizeBoundDelivery(S, r.value.grant).value != Result::Ok)
                    ++violations;
                break;
            }
            case 14: if (w.s.count(c)) { uint64_t tk = 0; if (w.m.TransferIn(c, w.s[c].map, w.s[c].epoch, int64_t(rng() % 60000 + 1), &tk) == EnvResult::Ok) ticketOf[c] = tk; } break;
            case 15: if (ticketOf.count(c)) { uint64_t ce = 0; const PeerIdentity m = peer(); if (w.m.ClaimTicket(ticketOf[c], 9, m, &ce) == EnvResult::Ok && rng() % 4) {
                         const uint64_t sg = ++w.sgc;
                         auto r = w.m.FinalizeTransferWithPresence(m, ticketOf[c], 9, TransferFence{ c, m, ce }, sg);
                         if (!ValidReceipt(r.value)) ++violations;
                         if (r.value.result == Result::Ok) w.s[c] = World::Sess{ m, ce, sg, r.value.presenceSeq, 0 };
                     } } break;
            case 16: if (w.s.count(c)) w.m.ReleaseLease(c, w.s[c].map, w.s[c].epoch); break;
            default: if (rng() % 10 == 0) w.m.RevokeBoot(peer()); break;
            }
            std::string why;
            if (!w.m.CheckInvariants(&why)) { ++violations; std::printf("seed %llu op %d (%d): %s\n", (unsigned long long)seed, i, op, why.c_str()); }
            if (mustBeUnchanged && !(w.m.GetState() == before)) { ++violations; std::printf("seed %llu op %d (%d): refusal wrote\n", (unsigned long long)seed, i, op); }
            for (auto& kv : w.m.GetState().parties) {  // GEN-1: +0 or +1 per op
                auto g0 = gens.find(kv.first);
                if (g0 != gens.end() && kv.second.party.generation != g0->second && kv.second.party.generation != g0->second + 1) ++violations;
            }
            for (auto& kv : w.m.GetState().presence) {  // presenceSeq never decreases
                if (kv.second.presenceSeq < maxSeq[kv.first]) ++violations;
                maxSeq[kv.first] = kv.second.presenceSeq;
            }
        }
        CHECK(violations == 0 && ops >= 2000);
    }
}

// Fixture boundaries (fixture-boundary review, 2026-12-10): lease epoch MAX and checked deadline arithmetic.
static void SetEpoch(World& w, CharId c, uint64_t e)
{
    State& st = w.m.MutableStateForTest();
    st.leases.at(c).epoch = e;
    st.leases.at(c).partyEpoch = e;
    st.presence.at(c).leaseEpoch = e;
    w.s[c].epoch = e;
}

static void TestFixtureEpochBounds()
{
    constexpr uint64_t M = kMaxLeaseEpoch;
    {  // TransferIn at MAX: refused before any ticket or lease write (PgGameStore.cpp:512)
        World w;
        CHECK(w.Login(1));
        SetEpoch(w, 1, M);
        CHECK(w.m.CheckInvariants());
        const State b = w.m.GetState();
        uint64_t t = 0;
        CHECK(w.m.TransferIn(1, A, M, 60000, &t) == EnvResult::Overflow);
        CHECK(t == 0);
        CHECK(w.m.GetState() == b);
        CHECK(w.m.LeaseOf(1)->epoch == M);
    }
    {  // TransferIn at MAX-1: Ok, lands exactly on MAX; the claim of that ticket then refuses
        World w;
        CHECK(w.Login(1));
        SetEpoch(w, 1, M - 1);
        uint64_t t = 0, ce = 0;
        CHECK(w.m.TransferIn(1, A, M - 1, 60000, &t) == EnvResult::Ok);
        CHECK(t != 0 && w.m.LeaseOf(1)->epoch == M);
        CHECK(w.m.CheckInvariants());
        const State b = w.m.GetState();
        CHECK(w.m.ClaimTicket(t, 1, B, &ce) == EnvResult::Overflow);
        CHECK(ce == 0 && w.m.GetState() == b);
    }
    {  // TransferIn MAX-2 -> MAX-1, then Claim -> MAX Ok
        World w;
        CHECK(w.Login(1));
        SetEpoch(w, 1, M - 2);
        uint64_t t = 0, ce = 0;
        CHECK(w.m.TransferIn(1, A, M - 2, 60000, &t) == EnvResult::Ok);
        CHECK(w.m.ClaimTicket(t, 1, B, &ce) == EnvResult::Ok && ce == M);
        CHECK(w.m.CheckInvariants());
    }
    for (int k = 0; k < 2; ++k) {  // Takeover: MAX refused unchanged, MAX-1 -> MAX
        World w;
        CHECK(w.Login(1));
        SetEpoch(w, 1, k == 0 ? M : M - 1);
        w.clk.now += 100000;  // A's lease expired
        const State b = w.m.GetState();
        uint64_t e = 0;
        const EnvResult r = w.m.AcquireLease(1, B, &e);
        if (k == 0) {
            CHECK(r == EnvResult::Overflow);
            CHECK(e == 0 && w.m.GetState() == b);
        } else {
            CHECK(r == EnvResult::Ok && e == M);
        }
    }
    {  // CheckInvariants: lease epoch must be in [1, MAX]
        World w;
        CHECK(w.Login(1));
        SetEpoch(w, 1, M);
        CHECK(w.m.CheckInvariants());
        SetEpoch(w, 1, M + 1);
        CHECK(!w.m.CheckInvariants());
        w.m.MutableStateForTest().leases.at(1).epoch = 0;
        CHECK(!w.m.CheckInvariants());
    }
}

static void TestFixtureDeadlineOverflow()
{
    constexpr int64_t I = std::numeric_limits<int64_t>::max();
    {  // Acquire: ttl INT64_MAX at now 1000 -> Overflow, nothing written
        ModelConfig c;
        c.leaseTtlMs = I;
        World w(c);
        w.m.AddCharacter(1);
        const State b = w.m.GetState();
        uint64_t e = 0;
        CHECK(w.m.AcquireLease(1, A, &e) == EnvResult::Overflow);
        CHECK(e == 0 && w.m.GetState() == b && w.m.LeaseOf(1) == nullptr);
    }
    {  // Acquire near max: I-1000 lands exactly on INT64_MAX, I-999 overflows
        ModelConfig c;
        c.leaseTtlMs = I - 1000;
        World w(c);
        w.m.AddCharacter(1);
        CHECK(w.m.AcquireLease(1, A) == EnvResult::Ok && w.m.LeaseOf(1)->expiresDbMs == I);
        w.clk.now = 1001;  // Renew/Keep now overflows; state unchanged
        const State b = w.m.GetState();
        CHECK(w.m.RenewLease(1, A, 1) == EnvResult::Overflow);
        CHECK(w.m.AcquireLease(1, A) == EnvResult::Overflow);
        CHECK(w.m.GetState() == b);
        w.clk.now = 1000;
        CHECK(w.m.RenewLease(1, A, 1) == EnvResult::Ok);
    }
    {  // Claim lease deadline: ttl I-2000; claim at 2000 Ok, at 2001 Overflow
        for (int k = 0; k < 2; ++k) {
            ModelConfig c;
            c.leaseTtlMs = I - 2000;
            World w(c);
            w.m.AddCharacter(1);
            uint64_t e = 0, t = 0, ce = 0;
            CHECK(w.m.AcquireLease(1, A, &e) == EnvResult::Ok);
            CHECK(w.m.TransferIn(1, A, e, 60000, &t) == EnvResult::Ok);
            w.clk.now = k == 0 ? 2000 : 2001;
            const State b = w.m.GetState();
            const EnvResult r = w.m.ClaimTicket(t, 1, B, &ce);
            if (k == 0) CHECK(r == EnvResult::Ok && w.m.LeaseOf(1)->expiresDbMs == I);
            else CHECK(r == EnvResult::Overflow && ce == 0 && w.m.GetState() == b);
        }
    }
    {  // TransferIn ticket deadline and Claim finalize window near INT64_MAX (lease ttl 1)
        ModelConfig c;
        c.leaseTtlMs = 1;
        World w(c);
        w.m.AddCharacter(1);
        w.clk.now = I - 100;
        uint64_t e = 0, t = 0, ce = 0;
        CHECK(w.m.AcquireLease(1, A, &e) == EnvResult::Ok);
        const State b = w.m.GetState();
        CHECK(w.m.TransferIn(1, A, e, 101, &t) == EnvResult::Overflow);
        CHECK(t == 0 && w.m.GetState() == b);
        CHECK(w.m.TransferIn(1, A, e, 100, &t) == EnvResult::Ok && w.m.Ticket(t)->expiresDbMs == I);
        const State b2 = w.m.GetState();
        CHECK(w.m.ClaimTicket(t, 1, B, &ce) == EnvResult::Overflow);  // now + 30000 finalize window overflows
        CHECK(ce == 0 && w.m.GetState() == b2);
        CHECK(w.m.CheckInvariants());
    }
}

// ---- R-39 Phase 0 leader-grace policy (model only; the DAL side is party_authority_v15_leader_grace_cases.h).
// Returns the number of failed expectations so the same body can be run against the mutants.
static int LeaderGraceModel(LeaderGraceMutant mu)
{
    int bad = 0;
    auto E = [&](bool ok) { if (!ok) ++bad; };
    ModelConfig cfg;
    cfg.mutantForTest = mu;
    auto inv = [&](World& w) { std::string why; E(w.m.CheckInvariants(&why)); };
    auto keep = [&](World& w, int64_t ms, std::vector<CharId> k) {
        while (ms > 0) { const int64_t st = ms > 10000 ? 10000 : ms; w.clk.now += st; ms -= st; for (CharId c : k) w.m.RenewLease(c, w.s[c].map, w.s[c].epoch); }
    };
    {   // offline leader keeps leadership; invites stay; reconnect within grace changes nothing
        World w(cfg);
        w.MakeParty({ 1, 2, 3 });
        E(w.Login(4) && w.Invite(1, 4) == Result::Ok);
        const uint64_t g = w.G(1);
        auto r = w.Release(1, ReleaseMode::Offline);
        E(r.status == Status::Ok && r.value.result == Result::Ok);
        E(w.m.Leader(w.m.PartyOf(2)) == 1 && !w.m.PendingElection(w.m.PartyOf(2)) && w.G(2) == g && w.m.InviteFor(4));
        inv(w);
        w.clk.now += kDefaultGraceMs - 1;
        E(w.Login(1) && !w.last.graceExpiredLeave && w.m.Leader(w.m.PartyOf(1)) == 1 && w.G(1) == g);
        inv(w);
    }
    {   // dead binding + sweep, and reconnect unbinding: no election
        World w(cfg);
        w.MakeParty({ 1, 2 });
        keep(w, 60000, { 2 });
        auto rep = w.m.SweepExpiredBindings(A, 64);
        E(rep.value.markedOffline == 1 && w.m.Leader(w.m.PartyOf(2)) == 1);
        E(w.Login(1, B) && w.m.Leader(w.m.PartyOf(2)) == 1);
        inv(w);
    }
    {   // expiry: online member first
        World w(cfg);
        w.MakeParty({ 1, 2, 3 });
        w.Release(2, ReleaseMode::Offline);
        w.Release(1, ReleaseMode::Offline);
        keep(w, kDefaultGraceMs, { 3 });
        auto rep = w.m.SweepExpiredBindings(A, 64);
        E(rep.value.left == 2 && w.m.Leader(w.m.PartyOf(3)) == 3 && !w.m.PendingElection(w.m.PartyOf(3)));
        inv(w);
    }
    {   // expiry: nobody online -> earliest joined ([4,3,1,2] after two delegations -> 1)
        World w(cfg);
        w.MakeParty({ 1, 2, 3, 4 });
        E(w.Delegate(1, 3) == Result::Ok && w.Delegate(3, 4) == Result::Ok);
        w.Release(4, ReleaseMode::Offline);
        w.clk.now += 1000;
        for (CharId c : { 3, 1, 2 }) w.Release(c, ReleaseMode::Offline);
        w.clk.now += kDefaultGraceMs - 1000;
        auto rep = w.m.SweepExpiredBindings(A, 64);
        E(rep.value.left == 1 && w.m.Leader(w.m.PartyOf(1)) == 1 && !w.m.PendingElection(w.m.PartyOf(1)));
        inv(w);
        w.clk.now += 1000;
        rep = w.m.SweepExpiredBindings(A, 64);  // everybody else expires: leader 1 (lowest id) finds no heir within
        E(rep.value.left == 1 && rep.value.tombstoned >= 2 && w.m.GetState().parties.empty());  // grace -> disband
        inv(w);
    }
    {   // Codex counterexample (2026-12-28): an expired-but-unswept older member is never the heir
        World w(cfg);
        w.MakeParty({ 1, 2, 3 });
        w.Release(2, ReleaseMode::Offline);
        w.clk.now += 1000;
        w.Release(1, ReleaseMode::Offline);
        w.clk.now += 1000;
        w.Release(3, ReleaseMode::Offline);
        const PartyId pid = w.m.PartyOf(1);
        w.clk.now = w.m.PresenceOf(1)->offlineSinceDbMs + kDefaultGraceMs;
        E(w.Login(1) && w.last.graceExpiredLeave && w.m.Leader(pid) == 3);
        inv(w);
    }
    {   // the same through Sweep (limit 1), and all-expired -> disband
        World w(cfg);
        w.MakeParty({ 1, 2, 3 });
        w.Release(2, ReleaseMode::Offline);
        w.clk.now += 1000;
        w.Release(1, ReleaseMode::Offline);
        w.clk.now += 1000;
        w.Release(3, ReleaseMode::Offline);
        const PartyId pid = w.m.PartyOf(1);
        w.clk.now = w.m.PresenceOf(1)->offlineSinceDbMs + kDefaultGraceMs;
        auto rep = w.m.SweepExpiredBindings(A, 1);
        E(rep.value.left == 1 && w.m.Leader(pid) == 3);
        inv(w);
        World x(cfg);
        x.MakeParty({ 1, 2, 3 });
        x.Release(2, ReleaseMode::Offline);
        x.Release(3, ReleaseMode::Offline);
        x.clk.now += 1000;
        x.Release(1, ReleaseMode::Offline);
        x.clk.now = x.m.PresenceOf(1)->offlineSinceDbMs + kDefaultGraceMs;
        rep = x.m.SweepExpiredBindings(A, 1);
        E(rep.value.left == 1 && x.m.GetState().parties.empty());
        inv(x);
    }
    // rc5blockers issue 2 (Codex counterexample 2026-12-29): stored-Online 2 whose lease expired at X2 (crash, never
    // swept) has grace X2 + grace; 1 and 3 go Offline later; at 1's deadline the heir is 3, never the expired 2.
    // variant 0 reconnect-triggered, 1 sweep-triggered (limit 1), 2 control (2 kept renewing: still in grace -> 2).
    for (int variant = 0; variant < 3; ++variant) {
        World w(cfg);
        w.MakeParty({ 1, 2, 3 });
        const PartyId pid = w.m.PartyOf(1);
        const bool control = variant == 2;
        keep(w, 40000, control ? std::vector<CharId>{ 1, 2, 3 } : std::vector<CharId>{ 1, 3 });
        w.Release(1, ReleaseMode::Offline);
        keep(w, 10000, control ? std::vector<CharId>{ 2, 3 } : std::vector<CharId>{ 3 });
        w.Release(3, ReleaseMode::Offline);
        const int64_t d1 = w.m.PresenceOf(1)->offlineSinceDbMs + kDefaultGraceMs;
        const int64_t d3 = w.m.PresenceOf(3)->offlineSinceDbMs + kDefaultGraceMs;
        const int64_t d2 = w.m.GetState().leases.at(2).expiresDbMs + kDefaultGraceMs;
        E(w.m.PresenceOf(2)->state == PresenceState::Online);
        E(control ? d2 > d1 : (d2 < d1 && d1 < d3));
        w.clk.now = d1;
        if (variant == 1) E(w.m.SweepExpiredBindings(A, 1).value.left == 1);
        else E(w.Login(1) && w.last.graceExpiredLeave);
        E(w.m.PartyOf(1) == 0 && !w.m.PendingElection(pid) && w.m.Leader(pid) == (control ? CharId(2) : CharId(3)));
        inv(w);
    }
    {   // explicit leave keeps the old pending rule
        World w(cfg);
        w.MakeParty({ 1, 2 });
        w.Release(2, ReleaseMode::Offline);
        E(w.Leave(1) == Result::Ok && w.m.PendingElection(w.m.PartyOf(2)));
        inv(w);
    }
    // seeded random walk with the leader oracle + invariants after every step
    for (uint64_t seed : { 21ull, 22ull, 23ull }) {
        World w(cfg);
        std::mt19937_64 r(seed);
        auto pick = [&](int n) { return int(r() % uint64_t(n)); };
        for (int i = 0; i < 3000 && bad == 0; ++i) {
            const int j = pick(6);
            w.clk.now += j == 0 ? 280000 + pick(40000) : (j == 1 ? 25000 + pick(20000) : pick(8000));
            const CharId c = 1 + pick(6), t = 1 + pick(6);
            const State before = w.m.GetState();
            bool graceOnly = false;
            CharId delegator = 0;
            switch (pick(12)) {
            case 0: case 1: graceOnly = true; w.Login(c, pick(2) ? A : B); break;
            case 2: case 3: if (w.s.count(c)) w.m.RenewLease(c, w.s[c].map, w.s[c].epoch); break;
            case 4: if (w.s.count(c)) w.Create(c); break;
            case 5: if (w.s.count(c)) w.Invite(c, t); break;
            case 6: if (w.s.count(c)) w.Accept(c); break;
            case 7: if (w.s.count(c)) { if (pick(4) == 0) w.Leave(c); else if (w.Delegate(c, t) == Result::Ok) delegator = c; } break;
            case 8: case 9: if (w.s.count(c)) w.Release(c, pick(6) == 0 ? ReleaseMode::Leave : ReleaseMode::Offline); break;
            case 10: graceOnly = true; w.m.SweepExpiredBindings(A, 64); break;
            case 11: if (w.s.count(c) && pick(3) == 0) w.Intent(c); break;
            }
            inv(w);
            const State& after = w.m.GetState();
            for (auto& kv : before.parties) {
                if (kv.second.pendingElection) continue;
                const CharId L = kv.second.party.members.front().id;
                auto ai = after.parties.find(kv.first);
                if (ai == after.parties.end()) continue;
                auto mo = after.memberOf.find(L);
                if (mo != after.memberOf.end() && mo->second == kv.first && delegator != L)
                    E(ai->second.party.members.front().id == L && !ai->second.pendingElection);
                if (graceOnly) E(!ai->second.pendingElection);
            }
        }
    }
    return bad;
}

static void TestLeaderGracePolicy()
{
    CHECK(LeaderGraceModel(LeaderGraceMutant::None) == 0);
    const int m1 = LeaderGraceModel(LeaderGraceMutant::HandoffOnOffline);
    const int m2 = LeaderGraceModel(LeaderGraceMutant::NoExpiryHandoff);
    const int m3 = LeaderGraceModel(LeaderGraceMutant::ILeadRequiresOnline);
    const int m4 = LeaderGraceModel(LeaderGraceMutant::NoGraceFilterAtExpiry);
    const int m5 = LeaderGraceModel(LeaderGraceMutant::StaleOnlineNoOrigin);
    std::printf("leader-grace mutants (failed expectations, must be > 0): handoff-on-offline %d, no-expiry-handoff %d, "
                "ilead-online %d, no-grace-filter %d, stale-online-no-origin %d\n", m1, m2, m3, m4, m5);
    CHECK(m5 > 0);
    CHECK(m4 > 0);
    CHECK(m1 > 0);
    CHECK(m2 > 0);
    CHECK(m3 > 0);
}

int main()
{
    TestBasics();
    TestDifferentialCore();
    TestCheckOrder();
    TestDedupeAndRetention();
    TestIdentityIndependence();
    TestGraceBoundaries();
    TestDelayedSweepG1();
    TestSweepThenFinalizeEquivalence();
    TestMsg085();
    TestDurableMarker();
    TestElection();
    TestPendingAndElectOnReturn();
    TestMigration();
    TestC02();
    TestDelegateTarget();
    TestGeneration();
    TestLogout();
    TestReleaseFr();
    TestTransfer();
    TestGrantDelivery();
    TestPlanRestart();
    TestReceiptInvariant();
    TestFuzz();
    TestFixtureEpochBounds();
    TestFixtureDeadlineOverflow();
    TestLeaderGracePolicy();
    std::printf("party_authority_v15_model_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
