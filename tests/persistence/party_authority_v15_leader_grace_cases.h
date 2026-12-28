// R-39 Phase 0 leader-grace policy (2026-12-28), shared by the SQLite runner (party_authority_v15_store_tests) and
// the PostgreSQL runner (pg_party_authority_v15_block.h). Every step runs on the reference model AND the DAL (Pair:
// same clock, same entropy, result + complete stored state compared after every op) and checks the model invariants.
//
// Policy under test (PartyAuthorityV15Model.h, "R-39 Phase 0 leader policy"):
//   * going offline (Release Offline, Reconnect ending the old binding, Sweep marking a dead binding offline) keeps
//     membership AND leadership for graceMs (default 300000);
//   * a reconnect within grace changes nothing (same leader, same generation, invites kept);
//   * the leader's grace expiry (Sweep / Reconnect "grace-expiry leave") hands off: eligible member by election,
//     else the earliest-joined remaining member (smallest membership epoch), else the party is deleted;
//   * explicit Leave / Delegate keep the old §9.5 rules (pending_election when nobody is eligible);
//   * I-LEAD: a non-pending leader is a member whose presence is not a tombstone.
// Mutants (LeaderGraceMutant, model side only; the DAL stays correct): each must make this suite fail.
#pragma once
#include "party_authority_v15_cases.h"

namespace pa15 {

struct LgRun {
    bool quiet = false;  // mutant runs: count failures locally, print nothing per check
    int fails = 0;
};

// One scenario world. `C(...)` records a policy expectation; differential/state checks of Pair count too.
struct LgWorld {
    Pair p;
    LgRun& run;
    LgWorld(const Hooks& h, uint64_t seed, LgRun& r, LeaderGraceMutant mu, int64_t grace = kDefaultGraceMs)
        : p(h, seed, grace, mu), run(r) {}
    void C(bool ok, const char* what, int line)
    {
        if (ok) { ++g_pass; return; }
        ++run.fails;
        if (!run.quiet) { ++g_fail; std::printf("FAIL leader-grace:%d: %s\n", line, what); }
    }
    PartyId P(CharId c) const { return p.m.PartyOf(c); }
    CharId Leader(CharId c) const { return p.m.Leader(P(c)); }
    bool Pending(CharId c) const { return p.m.PendingElection(P(c)); }
    void Inv(int line)
    {
        std::string why;
        const bool ok = p.m.CheckInvariants(&why);
        if (!ok && !run.quiet) std::printf("  invariant: %s\n", why.c_str());
        C(ok, "model invariants", line);
    }
    // advances the clock by `ms` in <= 10 s steps, renewing the leases of `keep` (both sides) on every step
    void Advance(int64_t ms, const std::vector<CharId>& keep)
    {
        while (ms > 0) {
            const int64_t st = ms > 10000 ? 10000 : ms;
            p.mc.now += st;
            ms -= st;
            for (CharId c : keep) p.m.RenewLease(c, p.s[c].map, p.s[c].epoch);
            if (!keep.empty()) p.Env();
        }
    }
    mmo::core::partyauth::v15::PaResult<Outcome> Release(CharId c, ReleaseMode md)
    {
        auto au = p.Au(c);
        mmo::core::partyauth::v15::PaResult<Outcome> a;
        p.Mut("LG Release", [&] { a = p.m.ReleasePresenceAndLease(au, md); return a; },
              [&] { return p.d->ReleasePresenceAndLease(au, md); });
        return a;
    }
    SweepReport SweepN(uint32_t limit)
    {
        mmo::core::partyauth::v15::PaResult<SweepReport> a;
        p.Mut("LG SweepN", [&] { a = p.m.SweepExpiredBindings(A, limit); return a; },
              [&] { return p.d->SweepExpiredBindings(A, limit); });
        return a.value;
    }
    SweepReport Sweep()
    {
        mmo::core::partyauth::v15::PaResult<SweepReport> a;
        p.Mut("LG Sweep", [&] { a = p.m.SweepExpiredBindings(A, 64); return a; },
              [&] { return p.d->SweepExpiredBindings(A, 64); });
        return a.value;
    }
    Result Op(const char* what, const std::function<mmo::core::partyauth::v15::PaResult<Outcome>(const MutationAuth&)>& fm,
              const std::function<mmo::store::PaResult<Outcome>(const MutationAuth&)>& fd, CharId c)
    {
        auto au = p.Au(c);
        mmo::core::partyauth::v15::PaResult<Outcome> a;
        p.Mut(what, [&] { a = fm(au); return a; }, [&] { return fd(au); });
        return a.value.result;
    }
    Result Invite(CharId a, CharId t)
    {
        const uint64_t g = p.G(a);
        return Op("LG Invite", [&](const MutationAuth& x) { return p.m.Invite(x, g, t); },
                  [&](const MutationAuth& x) { return p.d->Invite(x, g, t); }, a);
    }
    Result Accept(CharId c)
    {
        const auto* v = p.m.InviteFor(c);
        const uint64_t id = v ? v->inviteId : 1;
        return Op("LG Accept", [&](const MutationAuth& x) { return p.m.Accept(x, 0, id); },
                  [&](const MutationAuth& x) { return p.d->Accept(x, 0, id); }, c);
    }
    Result Delegate(CharId a, CharId t)
    {
        const uint64_t g = p.G(a);
        return Op("LG Delegate", [&](const MutationAuth& x) { return p.m.Delegate(x, g, t); },
                  [&](const MutationAuth& x) { return p.d->Delegate(x, g, t); }, a);
    }
    Result Leave(CharId c)
    {
        const uint64_t g = p.G(c);
        return Op("LG Leave", [&](const MutationAuth& x) { return p.m.Leave(x, g); },
                  [&](const MutationAuth& x) { return p.d->Leave(x, g); }, c);
    }
    uint64_t EpochOf(CharId c) const
    {
        const PartyRow* r = p.m.FindParty(P(c));
        if (!r) return 0;
        for (const Member& m : r->party.members) if (m.id == c) return m.epoch;
        return 0;
    }
};
#define LG_C(w, cond) (w).C((cond), #cond, __LINE__)

// LG-01..LG-11; returns the number of failed checks (policy + differential + invariants).
inline int LeaderGraceScenarios(const Hooks& h, LeaderGraceMutant mu, bool quiet)
{
    LgRun run;
    run.quiet = quiet;
    const int f0 = g_fail, p0 = g_pass;
    auto diffFails = [&] { return g_fail - f0; };
    (void)p0;
    // Pair's own CHECKs (result/state mismatch) increment g_fail; in quiet mode they are moved into run.fails below.

    // LG-01: leader Release Offline keeps leadership; generation unchanged; the leader's invite stays valid and can be
    // accepted while the leader is offline; reconnect within grace (origin + grace - 1) changes nothing.
    {
        LgWorld w(h, 101, run, mu);
        LG_C(w, w.p.Login(1, A) && w.p.Login(2, A) && w.p.Login(3, A) && w.p.Login(4, A));
        w.p.MakeParty({ 1, 2, 3 });
        LG_C(w, w.Invite(1, 4) == Result::Ok);
        const uint64_t g0 = w.p.G(1);
        auto r = w.Release(1, ReleaseMode::Offline);
        LG_C(w, r.status == Status::Ok && r.value.result == Result::Ok);
        LG_C(w, w.Leader(2) == 1 && !w.Pending(2));
        LG_C(w, w.P(1) != 0 && w.p.m.PresenceOf(1)->state == PresenceState::Offline);
        LG_C(w, w.p.G(2) == g0);  // nothing structural changed
        LG_C(w, w.p.m.InviteFor(4) != nullptr);
        w.Inv(__LINE__);
        LG_C(w, w.Accept(4) == Result::Ok);  // invite of the offline leader accepted: leader still 1
        LG_C(w, w.P(4) == w.P(1) && w.Leader(4) == 1);
        const int64_t origin = w.p.m.PresenceOf(1)->offlineSinceDbMs;
        w.p.mc.now = origin + kDefaultGraceMs - 1;
        w.Sweep();  // not due yet
        LG_C(w, w.Leader(2) == 1);
        const uint64_t g1 = w.p.G(2);
        LG_C(w, w.p.Login(1, A));
        LG_C(w, !w.p.m.GetState().presence.at(1).logoutIntent && w.P(1) != 0 && w.Leader(1) == 1 && w.p.G(1) == g1);
        w.Inv(__LINE__);
    }
    // LG-02: dead binding of the leader (lease expired) + Sweep marks it offline: leadership kept.
    {
        LgWorld w(h, 102, run, mu);
        LG_C(w, w.p.Login(1, A) && w.p.Login(2, A));
        w.p.MakeParty({ 1, 2 });
        w.Advance(60000, { 2 });  // 1's 30 s lease expires, 2 stays live
        const auto rep = w.Sweep();
        LG_C(w, rep.markedOffline == 1);
        LG_C(w, w.p.m.PresenceOf(1)->state == PresenceState::Offline && w.Leader(2) == 1 && !w.Pending(2));
        w.Inv(__LINE__);
    }
    // LG-03: Reconnect on another map after the old binding died: leader kept through the unbinding, no election,
    // invites kept (the old code elected 2 and dropped the invite).
    {
        LgWorld w(h, 103, run, mu);
        LG_C(w, w.p.Login(1, A) && w.p.Login(2, A) && w.p.Login(3, A));
        w.p.MakeParty({ 1, 2 });
        LG_C(w, w.Invite(1, 3) == Result::Ok);
        const uint64_t g0 = w.p.G(1);
        w.Advance(60000, { 2, 3 });
        LG_C(w, w.p.Login(1, B));
        LG_C(w, w.Leader(2) == 1 && !w.Pending(2) && w.p.G(2) == g0 && w.p.m.InviteFor(3) != nullptr);
        LG_C(w, !w.p.m.GetState().presence.empty() && w.p.m.PresenceOf(1)->node == B.node);
        w.Inv(__LINE__);
    }
    // LG-04: all members offline (nobody eligible) within grace: party kept, leader kept, no pending election.
    {
        LgWorld w(h, 104, run, mu);
        LG_C(w, w.p.Login(1, A) && w.p.Login(2, A) && w.p.Login(3, A));
        w.p.MakeParty({ 1, 2, 3 });
        w.Release(2, ReleaseMode::Offline);
        w.Release(3, ReleaseMode::Offline);
        w.Release(1, ReleaseMode::Offline);
        LG_C(w, w.Leader(1) == 1 && !w.Pending(1) && w.p.m.FindParty(w.P(1))->party.members.size() == 3);
        w.Advance(kDefaultGraceMs - 1000, {});
        w.Sweep();
        LG_C(w, w.Leader(1) == 1 && !w.Pending(1));
        LG_C(w, w.p.Login(3, A));  // a member returns within grace: no election (leader 1 still in grace)
        LG_C(w, w.Leader(3) == 1 && !w.Pending(3));
        w.Inv(__LINE__);
    }
    // LG-05: leader grace expires while another member is online: the online member leads (election); invites of
    // the party dropped; the offline earlier-joined member does NOT win.
    {
        LgWorld w(h, 105, run, mu);
        LG_C(w, w.p.Login(1, A) && w.p.Login(2, A) && w.p.Login(3, A) && w.p.Login(4, A));
        w.p.MakeParty({ 1, 2, 3 });
        LG_C(w, w.Invite(1, 4) == Result::Ok);
        w.Release(2, ReleaseMode::Offline);  // 2 joined before 3 but is offline
        w.Release(1, ReleaseMode::Offline);
        w.Advance(kDefaultGraceMs - 10000, { 3, 4 });
        const uint64_t gB = w.p.G(3);
        w.Advance(10000, { 3, 4 });  // exactly origin(1) + grace (2's grace too, a bit earlier: both released)
        const auto rep = w.Sweep();
        LG_C(w, rep.left == 2);
        LG_C(w, w.P(1) == 0 && w.P(2) == 0 && w.Leader(3) == 3 && !w.Pending(3));
        LG_C(w, w.p.m.InviteFor(4) == nullptr);
        LG_C(w, w.p.G(3) > gB);
        w.Inv(__LINE__);
    }
    // LG-06: leader grace expires with nobody online: the earliest-joined remaining member leads (smallest
    // membership epoch), not the next structural slot. Order after two delegations: [4, 3, 1, 2]; epochs 1<2<3<4.
    {
        LgWorld w(h, 106, run, mu);
        LG_C(w, w.p.Login(1, A) && w.p.Login(2, A) && w.p.Login(3, A) && w.p.Login(4, A));
        w.p.MakeParty({ 1, 2, 3, 4 });
        LG_C(w, w.Delegate(1, 3) == Result::Ok);
        LG_C(w, w.Delegate(3, 4) == Result::Ok);
        LG_C(w, w.Leader(1) == 4 && w.p.m.FindParty(w.P(1))->party.members[1].id == 3);
        LG_C(w, w.EpochOf(1) < w.EpochOf(2) && w.EpochOf(2) < w.EpochOf(3) && w.EpochOf(3) < w.EpochOf(4));
        w.Release(4, ReleaseMode::Offline);
        w.p.mc.now += 1000;
        w.Release(3, ReleaseMode::Offline);
        w.Release(1, ReleaseMode::Offline);
        w.Release(2, ReleaseMode::Offline);
        w.p.mc.now += kDefaultGraceMs - 1000;  // 4 due, the others 1 ms short... (released 1000 ms later)
        const auto rep = w.Sweep();
        LG_C(w, rep.left == 1 && w.P(4) == 0);
        LG_C(w, w.Leader(1) == 1 && !w.Pending(1));
        LG_C(w, w.p.m.FindParty(w.P(1))->party.members.size() == 3);
        w.Inv(__LINE__);
        // the new (offline) leader returns within its grace: still leader, nothing changes
        const uint64_t g = w.p.G(1);
        LG_C(w, w.p.Login(1, A));
        LG_C(w, w.Leader(1) == 1 && w.p.G(1) == g);
        w.Inv(__LINE__);
    }
    // LG-07: every member's grace expires: at the leader's expiry no remaining member is within its own grace, so
    // the party is deleted at once (disband); the other expired members are then tombstoned (Codex review
    // 2026-12-28: an expired member is never elected).
    {
        LgWorld w(h, 107, run, mu);
        LG_C(w, w.p.Login(1, A) && w.p.Login(2, A) && w.p.Login(3, A));
        w.p.MakeParty({ 1, 2, 3 });
        const PartyId pid = w.P(1);
        w.Release(1, ReleaseMode::Offline);
        w.Release(2, ReleaseMode::Offline);
        w.Release(3, ReleaseMode::Offline);
        w.p.mc.now += kDefaultGraceMs;
        const auto rep = w.Sweep();
        LG_C(w, rep.left == 1 && rep.tombstoned >= 2);
        LG_C(w, w.p.m.FindParty(pid) == nullptr && w.P(1) == 0 && w.P(2) == 0 && w.P(3) == 0);
        LG_C(w, w.p.m.PresenceOf(2)->state == PresenceState::Tombstone);
        w.Inv(__LINE__);
    }
    // LG-08: explicit Leave of the leader with nobody else eligible keeps the old rule: pending_election; the first
    // returning member is elected on finalize. Delegate to an offline member is refused (TargetUnbound).
    {
        LgWorld w(h, 108, run, mu);
        LG_C(w, w.p.Login(1, A) && w.p.Login(2, A) && w.p.Login(3, A));
        w.p.MakeParty({ 1, 2, 3 });
        w.Release(2, ReleaseMode::Offline);
        LG_C(w, w.Delegate(1, 2) == kTargetUnbound && w.Leader(1) == 1);
        w.Release(3, ReleaseMode::Offline);
        LG_C(w, w.Leave(1) == Result::Ok);
        LG_C(w, w.P(1) == 0 && w.Pending(2));
        LG_C(w, w.p.Login(3, A));
        LG_C(w, w.Leader(2) == 3 && !w.Pending(2));
        w.Inv(__LINE__);
    }
    // LG-09: the leader reconnects AFTER its grace: grace-expiry leave in the finalize (gel = true); the online
    // member leads; the returning character is solo.
    {
        LgWorld w(h, 109, run, mu);
        LG_C(w, w.p.Login(1, A) && w.p.Login(2, A));
        w.p.MakeParty({ 1, 2 });
        const PartyId pid = w.P(1);
        w.Release(1, ReleaseMode::Offline);
        w.Advance(kDefaultGraceMs, { 2 });
        const uint64_t sg = ++w.p.sgc;
        uint64_t e = 0;
        LG_C(w, w.p.m.AcquireLease(1, A, &e) == EnvResult::Ok);
        w.p.Env();
        const PresenceClaim pc{ A, 1, e, sg };
        auto a = w.p.m.FinalizeLoginPresence(pc);
        auto b = w.p.d->FinalizeLoginPresence(pc);
        w.p.Eq("LG-09 finalize", a, b);
        w.p.Same("LG-09 finalize");
        LG_C(w, a.status == Status::Ok && a.value.result == Result::Ok && a.value.graceExpiredLeave);
        LG_C(w, w.P(1) == 0 && w.p.m.Leader(pid) == 2 && !w.p.m.PendingElection(pid));
        w.Inv(__LINE__);
    }
    // LG-10: configurable grace (60000): offline leader still leads at origin + 59999, handed off at origin + 60000.
    {
        LgWorld w(h, 110, run, mu, 60000);
        LG_C(w, w.p.Login(1, A) && w.p.Login(2, A));
        w.p.MakeParty({ 1, 2 });
        w.Release(1, ReleaseMode::Offline);
        const int64_t origin = w.p.m.PresenceOf(1)->offlineSinceDbMs;
        w.Advance(59999 - (w.p.mc.now - origin), { 2 });
        w.Sweep();
        LG_C(w, w.Leader(2) == 1);
        w.Advance(1, { 2 });
        w.Sweep();
        LG_C(w, w.P(1) == 0 && w.Leader(2) == 2);
        w.Inv(__LINE__);
    }
    // LG-11: a non-leader member going offline and expiring never touches the leader or the invites.
    {
        LgWorld w(h, 111, run, mu);
        LG_C(w, w.p.Login(1, A) && w.p.Login(2, A) && w.p.Login(3, A));
        w.p.MakeParty({ 1, 2 });
        LG_C(w, w.Invite(1, 3) == Result::Ok);
        w.Release(2, ReleaseMode::Offline);
        w.Advance(kDefaultGraceMs, { 1, 3 });
        w.Sweep();
        LG_C(w, w.P(2) == 0 && w.Leader(1) == 1 && w.p.m.InviteFor(3) != nullptr);
        w.Inv(__LINE__);
    }
    // LG-12 (Codex counterexample, reconnect-triggered): [1,2,3]; Release Offline 2 at t, leader 1 at t+1000, 3 at
    // t+2000; leader 1 reconnects at origin(1)+grace: 2 (deadline t+grace, already expired, not swept) must NOT be
    // chosen; 3 (still within grace) leads.
    {
        LgWorld w(h, 112, run, mu);
        LG_C(w, w.p.Login(1, A) && w.p.Login(2, A) && w.p.Login(3, A));
        w.p.MakeParty({ 1, 2, 3 });
        LG_C(w, w.EpochOf(2) < w.EpochOf(3));
        const PartyId pid = w.P(1);
        w.Release(2, ReleaseMode::Offline);
        w.p.mc.now += 1000;
        w.Release(1, ReleaseMode::Offline);
        w.p.mc.now += 1000;
        w.Release(3, ReleaseMode::Offline);
        w.p.mc.now = w.p.m.PresenceOf(1)->offlineSinceDbMs + kDefaultGraceMs;
        LG_C(w, w.p.Login(1, A));
        LG_C(w, w.P(1) == 0 && w.p.m.Leader(pid) == 3 && !w.p.m.PendingElection(pid));
        w.Inv(__LINE__);
        w.Sweep();  // 2 is swept out afterwards; 3 keeps leading
        LG_C(w, w.P(2) == 0 && w.p.m.Leader(pid) == 3);
        w.Inv(__LINE__);
    }
    // LG-13: same, sweep-triggered with sweep limit 1 (the leader, lowest id, is the only row processed).
    {
        LgWorld w(h, 113, run, mu);
        LG_C(w, w.p.Login(1, A) && w.p.Login(2, A) && w.p.Login(3, A));
        w.p.MakeParty({ 1, 2, 3 });
        const PartyId pid = w.P(1);
        w.Release(2, ReleaseMode::Offline);
        w.p.mc.now += 1000;
        w.Release(1, ReleaseMode::Offline);
        w.p.mc.now += 1000;
        w.Release(3, ReleaseMode::Offline);
        w.p.mc.now = w.p.m.PresenceOf(1)->offlineSinceDbMs + kDefaultGraceMs;
        const auto rep = w.SweepN(1);
        LG_C(w, rep.left == 1 && w.P(1) == 0);
        LG_C(w, w.P(2) == pid && w.p.m.Leader(pid) == 3 && !w.p.m.PendingElection(pid));
        w.Inv(__LINE__);
    }
    // LG-14: reconnect-triggered, every remaining member expired -> disband (no expired heir, no pending).
    {
        LgWorld w(h, 114, run, mu);
        LG_C(w, w.p.Login(1, A) && w.p.Login(2, A) && w.p.Login(3, A));
        w.p.MakeParty({ 1, 2, 3 });
        const PartyId pid = w.P(1);
        w.Release(2, ReleaseMode::Offline);
        w.Release(3, ReleaseMode::Offline);
        w.p.mc.now += 1000;
        w.Release(1, ReleaseMode::Offline);
        w.p.mc.now = w.p.m.PresenceOf(1)->offlineSinceDbMs + kDefaultGraceMs;
        LG_C(w, w.p.Login(1, A));
        LG_C(w, w.p.m.FindParty(pid) == nullptr && w.P(1) == 0 && w.P(2) == 0 && w.P(3) == 0);
        w.Inv(__LINE__);
        w.Sweep();
        LG_C(w, w.p.m.PresenceOf(2)->state == PresenceState::Tombstone && w.p.m.PresenceOf(3)->state == PresenceState::Tombstone);
        w.Inv(__LINE__);
    }
    // LG-15: sweep-triggered (limit 1), every remaining member expired -> disband.
    {
        LgWorld w(h, 115, run, mu);
        LG_C(w, w.p.Login(1, A) && w.p.Login(2, A) && w.p.Login(3, A));
        w.p.MakeParty({ 1, 2, 3 });
        const PartyId pid = w.P(1);
        w.Release(2, ReleaseMode::Offline);
        w.Release(3, ReleaseMode::Offline);
        w.p.mc.now += 1000;
        w.Release(1, ReleaseMode::Offline);
        w.p.mc.now = w.p.m.PresenceOf(1)->offlineSinceDbMs + kDefaultGraceMs;
        const auto rep = w.SweepN(1);
        LG_C(w, rep.examined == 1);
        LG_C(w, w.p.m.FindParty(pid) == nullptr && w.P(2) == 0 && w.P(3) == 0);
        w.Inv(__LINE__);
    }
    // LG-16 / LG-17 (Codex boundary): the offline fallback heir is in grace at the decision clock but expired at the
    // final-check clock. Its deadline is an FC grace predicate: the DAL transaction restarts and re-decides at the
    // later clock (never commits an expired leader). DAL run with the pre-final-check hook moving the clock D-1 -> D;
    // the model runs the same op at D; results and complete states must match. LG-16: re-decision picks the next
    // member still in grace (4); GEN bumped, the old leader's invite dropped. LG-17: nobody left in grace -> disband.
    for (int variant = 0; variant < 2; ++variant) {
        LgWorld w(h, 116 + variant, run, mu);
        const bool four = variant == 0;
        LG_C(w, w.p.Login(1, A) && w.p.Login(2, A) && w.p.Login(3, A) && w.p.Login(4, A) && w.p.Login(5, A));
        if (four) w.p.MakeParty({ 1, 2, 3, 4 }); else w.p.MakeParty({ 1, 2, 3 });
        const PartyId pid = w.P(1);
        LG_C(w, w.Invite(1, 5) == Result::Ok);
        w.Release(2, ReleaseMode::Offline);
        w.p.mc.now += 1000;
        w.Release(1, ReleaseMode::Offline);
        w.p.mc.now += 1000;
        w.Release(3, ReleaseMode::Offline);
        w.p.mc.now += 1000;
        if (four) w.Release(4, ReleaseMode::Offline);
        const uint64_t g0 = w.p.G(1);
        const int64_t d3 = w.p.m.PresenceOf(3)->offlineSinceDbMs + kDefaultGraceMs;
        w.p.mc.now = d3 - 1;  // decision: 1 and 2 expired, 3 still in grace -> fallback heir 3
        int64_t* clk = &w.p.mc.now;
        w.p.d->SetPreFinalCheckHookForTests([clk, d3] { *clk = d3; });
        auto b = w.p.d->SweepExpiredBindings(A, 1);  // leader 1 (lowest due id) only
        w.p.d->SetPreFinalCheckHookForTests({});
        LG_C(w, w.p.mc.now == d3);
        auto a = w.p.m.SweepExpiredBindings(A, 1);  // the model decides at d3 directly
        w.p.Eq("LG-16/17 sweep", a, b);
        w.p.Same("LG-16/17 sweep");
        LG_C(w, a.value.left == 1 && w.P(1) == 0);
        if (four) {
            LG_C(w, w.p.m.Leader(pid) == 4 && !w.p.m.PendingElection(pid));  // never the expired 3
            LG_C(w, w.p.G(4) > g0 && w.p.m.InviteFor(5) == nullptr);
        } else {
            LG_C(w, w.p.m.FindParty(pid) == nullptr && w.P(2) == 0 && w.P(3) == 0 && w.p.m.InviteFor(5) == nullptr);
        }
        w.Inv(__LINE__);
    }
    // LG-18..LG-20 (rc5blockers issue 2, Codex counterexample 2026-12-29): a member still stored Online whose binding
    // lease expired (crash: no logout, never swept) has the s9.3 derived origin = its lease expiry; its grace runs
    // from there. [1,2,3]: 2 stops renewing right after login (lease expiry X2), 1 releases Offline at ~40 s, 3 at
    // ~50 s; at origin(1) + grace the leader's grace expires: 2 (X2 + grace already past) must NOT be the heir, 3
    // leads. variant 0: reconnect-triggered; 1: sweep-triggered (limit 1, only the leader row); 2: control - 2 kept
    // renewing so X2 + grace > now: the stale-Online 2 is still within grace and (earliest joined) leads.
    for (int variant = 0; variant < 3; ++variant) {
        LgWorld w(h, 118 + variant, run, mu);
        LG_C(w, w.p.Login(1, A) && w.p.Login(2, A) && w.p.Login(3, A));
        w.p.MakeParty({ 1, 2, 3 });
        LG_C(w, w.EpochOf(2) < w.EpochOf(3));
        const PartyId pid = w.P(1);
        const bool control = variant == 2;
        w.Advance(40000, control ? std::vector<CharId>{ 1, 2, 3 } : std::vector<CharId>{ 1, 3 });
        w.Release(1, ReleaseMode::Offline);
        w.Advance(10000, control ? std::vector<CharId>{ 2, 3 } : std::vector<CharId>{ 3 });
        w.Release(3, ReleaseMode::Offline);
        const int64_t d1 = w.p.m.PresenceOf(1)->offlineSinceDbMs + kDefaultGraceMs;
        const int64_t d3 = w.p.m.PresenceOf(3)->offlineSinceDbMs + kDefaultGraceMs;
        const auto& L2 = w.p.m.GetState().leases.at(2);
        const int64_t d2 = L2.expiresDbMs + kDefaultGraceMs;
        LG_C(w, w.p.m.PresenceOf(2)->state == PresenceState::Online);
        w.p.mc.now = d1;
        LG_C(w, control ? d2 > d1 : (d2 < d1 && d1 < d3));
        if (variant == 1) {
            const auto rep = w.SweepN(1);
            LG_C(w, rep.left == 1);
        } else {
            LG_C(w, w.p.Login(1, A));
        }
        LG_C(w, w.P(1) == 0 && !w.p.m.PendingElection(pid));
        LG_C(w, w.p.m.Leader(pid) == (control ? CharId(2) : CharId(3)));
        w.Inv(__LINE__);
    }
    const int pairFails = diffFails();
    if (quiet) g_fail = f0;  // differential mismatches under a mutant are the expected detection, not suite failures
    return run.fails + pairFails;
}

// Seeded random sequences biased to the grace paths; after EVERY step: differential (result + full state, by Pair),
// model invariants, and the leader-policy oracle:
//   (a) a non-pending party whose leader L is still a member after the step still has leader L and is not pending,
//       unless the step was L's successful Delegate;
//   (b) a step that can only release by grace expiry (Sweep, Login) never makes a non-pending party pending.
inline int LeaderGraceRandom(const Hooks& h, uint64_t seed, int ops, LeaderGraceMutant mu, bool quiet)
{
    LgRun run;
    run.quiet = quiet;
    const int f0 = g_fail;
    LgWorld w(h, seed, run, mu);
    Pair& p = w.p;
    std::mt19937_64 r(seed * 104729 + 3);
    auto pick = [&](int n) { return int(r() % uint64_t(n)); };
    const CharId kChars = 6;
    const PeerIdentity maps[2] = { A, B };
    for (int i = 0; i < ops && p.mismatches == 0 && run.fails == 0; ++i) {
        const int jump = pick(6);
        p.mc.now += jump == 0 ? 280000 + pick(40000) : (jump == 1 ? 25000 + pick(20000) : pick(8000));
        const CharId c = 1 + pick(int(kChars)), t = 1 + pick(int(kChars));
        const State before = p.m.GetState();
        bool graceOnly = false;
        CharId delegator = 0;
        switch (pick(14)) {
        case 0: case 1: case 2: graceOnly = true; p.Login(c, maps[pick(2)]); break;
        case 3: case 4: { auto& x = p.s[c]; p.m.RenewLease(c, x.map, x.epoch); p.Env(); break; }
        case 5: { auto au = p.Au(c); const uint64_t g = p.G(c);
                  p.Mut("Create", [&] { return p.m.Create(au, g); }, [&] { return p.d->Create(au, g); }); break; }
        case 6: { auto au = p.Au(c); const uint64_t g = p.G(c);
                  p.Mut("Invite", [&] { return p.m.Invite(au, g, t); }, [&] { return p.d->Invite(au, g, t); }); break; }
        case 7: { auto* inv = p.m.InviteFor(c); const uint64_t id = inv ? inv->inviteId : 1; auto au = p.Au(c);
                  const uint64_t g = p.G(c);
                  p.Mut("Accept", [&] { return p.m.Accept(au, g, id); }, [&] { return p.d->Accept(au, g, id); }); break; }
        case 8: { auto au = p.Au(c); const uint64_t g = p.G(c);
                  if (pick(4) == 0) p.Mut("Leave", [&] { return p.m.Leave(au, g); }, [&] { return p.d->Leave(au, g); });
                  else {
                      mmo::core::partyauth::v15::PaResult<Outcome> a;
                      p.Mut("Delegate", [&] { a = p.m.Delegate(au, g, t); return a; }, [&] { return p.d->Delegate(au, g, t); });
                      if (a.status == Status::Ok && a.value.result == Result::Ok) delegator = c;
                  }
                  break; }
        case 9: case 10: { auto au = p.Au(c); const ReleaseMode md = pick(6) == 0 ? ReleaseMode::Leave : ReleaseMode::Offline;
                  p.Mut("Release", [&] { return p.m.ReleasePresenceAndLease(au, md); },
                        [&] { return p.d->ReleasePresenceAndLease(au, md); }); break; }
        case 11: case 12: graceOnly = true;
                  p.Mut("Sweep", [&] { return p.m.SweepExpiredBindings(A, 64); }, [&] { return p.d->SweepExpiredBindings(A, 64); });
                  break;
        case 13: if (pick(3) == 0) { auto au = p.Au(c);
                  p.Mut("Intent", [&] { return p.m.RecordLogoutIntent(au); }, [&] { return p.d->RecordLogoutIntent(au); }); }
                  break;
        }
        w.Inv(__LINE__);
        const State& after = p.m.GetState();
        for (auto& kv : before.parties) {
            if (kv.second.pendingElection) continue;
            const CharId L = kv.second.party.members.front().id;
            auto ai = after.parties.find(kv.first);
            if (ai == after.parties.end()) continue;
            auto mo = after.memberOf.find(L);
            const bool stillMember = mo != after.memberOf.end() && mo->second == kv.first;
            if (stillMember && delegator != L)
                w.C(ai->second.party.members.front().id == L && !ai->second.pendingElection, "oracle (a): leader kept", __LINE__);
            if (graceOnly) w.C(!ai->second.pendingElection, "oracle (b): grace expiry never pends", __LINE__);
        }
    }
    const int pairFails = g_fail - f0;
    if (quiet) g_fail = f0;
    if (!quiet) std::printf("  leader-grace random seed %llu: %d ops, %d mismatches\n", (unsigned long long)seed, ops, p.mismatches);
    return run.fails + pairFails;
}

inline void RunLeaderGrace(const Hooks& h, int randomOps)
{
    std::printf("  leader-grace (R-39 Phase 0) scenarios\n");
    const int f = LeaderGraceScenarios(h, LeaderGraceMutant::None, false);
    CHECK(f == 0);
    if (f == 0) std::printf("  PASS LG-01..LG-20: offline leader keeps leadership; expiry handoff online > earliest > disband\n");
    for (uint64_t seed : { 11ull, 12ull, 13ull, 14ull }) CHECK(LeaderGraceRandom(h, seed, randomOps, LeaderGraceMutant::None, false) == 0);
    // negative controls: every mutant must be detected (scenarios or random)
    const struct { LeaderGraceMutant m; const char* name; } mutants[] = {
        { LeaderGraceMutant::HandoffOnOffline, "handoff-on-offline (old behaviour)" },
        { LeaderGraceMutant::NoExpiryHandoff, "no-handoff-at-grace-expiry" },
        { LeaderGraceMutant::ILeadRequiresOnline, "I-LEAD-requires-Online" },
        { LeaderGraceMutant::NoGraceFilterAtExpiry, "no-grace-filter-at-expiry (f62d2c3 bug)" },
        { LeaderGraceMutant::StaleOnlineNoOrigin, "stale-online-no-origin (9b54bce bug)" },
    };
    std::printf("  --- mutant runs: any 'FAIL'/'mismatch' lines until '--- mutants done' are the expected detections ---\n");
    for (auto& mu : mutants) {
        const int sf = LeaderGraceScenarios(h, mu.m, true);
        int rf = 0;
        for (uint64_t seed : { 11ull, 12ull }) rf += LeaderGraceRandom(h, seed, randomOps, mu.m, true);
        std::printf("  mutant %-36s scenario failures %d, random failures %d -> %s\n", mu.name, sf, rf,
                    sf > 0 ? "KILLED" : "SURVIVED");
        CHECK(sf > 0);  // the deterministic scenarios alone must kill every mutant
    }
    std::printf("  --- mutants done ---\n");
}

}  // namespace pa15
