// v15 PartyAuthority acceptance cases for the reviewer matrices of 2026-12-10 (build-reports/
// v15-dal-20261210-pg-acceptance-matrix.json and v15-dal-20261210-migration-preflight.json), shared by the SQLite
// runner (party_authority_v15_store_tests) and the PostgreSQL runner (pg_party_authority_v15_block.h). Every case
// prints one explicit "PASS <id>: ..." line only if none of its checks failed.
//
// Real writers: these cases drive the REAL GameStore (Acquire / Release / IssueTransferTicket / ClaimTransferTicket)
// and the REAL Registry (SetPolicy, IssueAdmission + Register) on the same database as the party store. Those
// writers use the real DB clock; the party store uses its fixture clock (SetClockForTestsV15), which the cases align
// with the DB clock (RW::clk starts at DbNow()) and then move to exact boundaries such as origin + 299999. Raw SQL is
// used only for context seeding (registry rows of raw-seeded nodes, epoch boundary setup), never as the operation
// under test.
#pragma once
#include "party_authority_v15_cases.h"
#include "CharacterLeaseRules.h"

#include <chrono>
#include <thread>
#include <tuple>

namespace pa15 {
using mmo::persist::CharacterFence;
using mmo::persist::IGameStore;
using mmo::services::ControlRole;
using mmo::store::WErr;

template <class F>
bool Case(const char* id, const std::string& name, F&& f)
{
    const int f0 = g_fail, p0 = g_pass;
    f();
    const bool ok = g_fail == f0;
    if (ok) std::printf("  PASS %s: %s (%d checks)\n", id, name.c_str(), g_pass - p0);
    else std::printf("  FAIL %s: %s (%d failed checks)\n", id, name.c_str(), g_fail - f0);
    return ok;
}
inline void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
inline mmo::store::NodeIdentity Nid(PeerIdentity p) { return mmo::store::NodeIdentity{ p.node, p.boot }; }
inline CharacterFence Fence(CharId c, PeerIdentity o, uint64_t e)
{
    CharacterFence f;
    f.characterId = c;
    f.owner = Nid(o);
    f.epoch = e;
    return f;
}
inline mmo::services::RegisterNode Registration()
{
    mmo::services::RegisterNode r;
    r.role = ControlRole::Map;
    r.endpoint.family = 4;
    r.endpoint.port = 9001;
    r.endpoint.address[0] = 127;
    r.endpoint.address[3] = 1;
    r.capacity = 100;
    return r;
}

// One world with the real writers: party store + GameStore + Registry on one database.
struct RW {
    const Hooks& h;
    IPartyAuthorityV15* d = nullptr;
    IGameStore* g = nullptr;
    int64_t clk = 0;
    Ent ent;  // empty queue, no rng: every draw is 0 (deterministic)
    struct Bind { PeerIdentity map; uint64_t epoch = 0, sg = 0, seq = 0, req = 0; };
    std::map<CharId, Bind> b;
    uint64_t sgc = 0;
    explicit RW(const Hooks& hk) : h(hk)
    {
        d = h.fresh();
        g = h.game();
        d->SetClockForTestsV15([this] { return clk; });
        d->SetElectionEntropy(&ent);
        clk = DbNow();
    }
    int64_t DbNow() { return h.scalar(h.nowSql); }
    int64_t Q(const std::string& sql) { return h.scalar(sql); }
    int64_t LeaseCol(CharId c, const char* col) { return Q(std::string("SELECT ") + col + " FROM character_leases WHERE character_id = " + N(c)); }
    void Node(uint64_t node, uint64_t boot, uint8_t role = kRoleMap)
    {
        CHECK(h.exec("INSERT INTO registry_nodes(node_id, active_boot, registration_epoch, role) VALUES(" + N(node) + ", " + N(boot) +
                     ", 1, " + N(int64_t(role)) + ")") &&
              h.exec("INSERT INTO registry_node_policy(node_id, authorized_role, enabled) VALUES(" + N(node) + ", " +
                     N(int64_t(role)) + ", " + h.boolTrue + ")"));
    }
    CharId Char(const std::string& name)
    {
        auto r = g->CreateCharacter(1, name, 0);
        CHECK(r.ok());
        return r.ok() ? r.value() : 0;
    }
    bool Acquire(CharId c, PeerIdentity m, uint32_t ttl, uint64_t& e)
    {
        auto r = g->AcquireCharacterLease(c, Nid(m), ttl);
        if (!r.ok()) { std::printf("  real Acquire(%lld) error %d\n", (long long)c, int(r.error())); return false; }
        e = r.value().epoch;
        return true;
    }
    PresenceReceipt Finalize(CharId c, PeerIdentity m, uint64_t e)
    {
        const uint64_t sg = ++sgc;
        auto r = d->FinalizeLoginPresence({ m, c, e, sg });
        CHECK(r.ok());
        if (r.ok() && r.value.result == Result::Ok) b[c] = Bind{ m, e, sg, r.value.presenceSeq, 0 };
        return r.value;
    }
    bool Login(CharId c, PeerIdentity m, uint32_t ttl = 600000)
    {
        uint64_t e = 0;
        return Acquire(c, m, ttl, e) && Finalize(c, m, e).result == Result::Ok;
    }
    MutationAuth Au(CharId c, bool same = false)
    {
        Bind& x = b[c];
        return MutationAuth{ x.map, { c, x.epoch, x.sg, x.seq }, same ? x.req : ++x.req };
    }
    void Party(const std::vector<CharId>& v)
    {
        auto cr = d->Create(Au(v[0]), 0);
        CHECK(cr.ok() && cr.value.result == Result::Ok);
        uint64_t g0 = cr.value.generation;
        for (std::size_t i = 1; i < v.size(); ++i) {
            auto iv = d->Invite(Au(v[0]), g0, v[i]);
            CHECK(iv.ok() && iv.value.result == Result::Ok);
            auto ac = d->Accept(Au(v[i]), 0, iv.value.inviteId);
            CHECK(ac.ok() && ac.value.result == Result::Ok);
            g0 = ac.value.generation;
        }
    }
    // Ends whatever lease the character holds (real Release while it is live) and acquires it for `m`.
    uint64_t Replace(CharId c, PeerIdentity m)
    {
        const int64_t exp = LeaseCol(c, "expires_db_ms"), node = LeaseCol(c, "owner_node"), boot = LeaseCol(c, "owner_boot");
        const uint64_t ep = uint64_t(LeaseCol(c, "epoch"));
        if (exp > DbNow() && node != 0)
            CHECK(g->ReleaseCharacterLease(Fence(c, PeerIdentity{ uint64_t(node), uint64_t(boot) }, ep)).ok());
        uint64_t e = 0;
        CHECK(Acquire(c, m, 600000, e));
        return e;
    }
    State Snap()
    {
        State s;
        CHECK(d->SnapshotV15ForTest(s));
        return s;
    }
};

// Real transfer tickets with fixture ids (SnapshotV15ForTest decodes them).
struct Tk {
    mmo::persist::TransferId id{};
    mmo::persist::TransferHash hash{};
    mmo::persist::TransferDestination dest;
    mmo::persist::TransferAttempt attempt{};
};
inline mmo::persist::Error Issue(RW& r, CharId c, PeerIdentity src, uint64_t epoch, uint32_t ttl, uint8_t k, Tk& out)
{
    auto rec = r.g->LoadCharacter(c);
    if (!rec.ok()) return rec.error();
    out.id = mmo::store::detail::FixtureId(0x7000 + k);
    out.hash.fill(k);
    out.hash[0] = 0xEE;
    out.attempt = mmo::store::detail::FixtureId(0x7100 + k);
    out.dest = { 7, rec.value().mapId == 2 ? 3u : 2u, 70 };
    mmo::persist::CharacterOp op;
    op.opId = 0x15000 + k;
    op.fingerprint = 0x9000 + k;
    r.g->ArmNextOp(op);
    mmo::persist::TransferTicketIssue t;
    t.transferId = out.id;
    t.ticketHash = out.hash;
    t.destination = out.dest;
    t.x = 1;
    t.y = 1;
    t.ttlMs = ttl;
    auto res = r.g->IssueTransferTicket(rec.value(), Fence(c, src, epoch), t);
    return res.ok() ? mmo::persist::Error::Ok : res.error();
}
inline bool Claim(RW& r, const Tk& t, PeerIdentity who, uint32_t leaseTtl, uint64_t& epoch)
{
    mmo::persist::TransferClaim cl;
    cl.ticketHash = t.hash;
    cl.clientAttempt = t.attempt;
    cl.destination = t.dest;
    auto res = r.g->ClaimTransferTicket(cl, Nid(who), leaseTtl);
    if (!res.ok()) { std::printf("  real Claim error %d\n", int(res.error())); return false; }
    epoch = res.value().lease.epoch;
    return true;
}
inline int64_t TicketCol(RW& r, uint8_t k, const char* col)
{
    return r.Q(std::string("SELECT ") + col + " FROM transfer_tickets WHERE transfer_id = " + Hex16(r.h, 0x7000 + k));
}

// ================================================================== G1-01: every real W1 writer
// Subject c1 (member) has a finalized binding E (marker party_epoch = E, end 0) on map A; leader c2 stays online on
// B. The writer ends E; the first-end marker W1 must then survive two lease replacements without a finalize and the
// final Acquire. Evaluation: FinalizeLogin on B with the party clock at origin + delta: delta 299999 keeps the
// membership (grace flag false), delta 300000 leaves (grace flag true). The finalize (W2) resets the marker to the
// new epoch atomically with the new presence. Ticket writers: the origin is the ticket boundary min(H, ended).
inline void G1Writer(const Hooks& h, int w, int64_t delta)
{
    RW r(h);
    const PeerIdentity A{ 1, 11 }, B{ 2, 21 };
    auto* reg = h.registry();
    CHECK(reg != nullptr);
    if (!reg) return;
    if (w == 2) {  // A registered through the real registry (admission + Register), so a later Register retires boot 11
        CHECK(reg->SetPolicy(1, ControlRole::Map, true) == WErr::Ok);
        CHECK(reg->IssueAdmission(1, 11, 1, ControlRole::Map, 0, 60000) == WErr::Ok);
        auto rr = reg->Register({ 1, 11, ControlRole::Map }, { 500, 1 }, Registration());
        CHECK(rr.status == mmo::services::WireStatus::Ok && rr.registrationEpoch == 1);
    } else {
        r.Node(1, 11);
    }
    r.Node(2, 21);
    const CharId c1 = r.Char("gsub"), c2 = r.Char("glead");
    CHECK(r.Login(c2, B));
    uint64_t e = 0;
    CHECK(r.Acquire(c1, A, w == 4 ? 50 : 600000, e));  // 50 ms: the writers' own final clock checks still pass
    if (w == 4) r.clk = r.LeaseCol(c1, "expires_db_ms") - 1;  // inside the short lease for the party clock
    CHECK(r.Finalize(c1, A, e).result == Result::Ok);
    r.Party({ c2, c1 });
    CHECK(r.LeaseCol(c1, "party_epoch") == int64_t(e) && r.LeaseCol(c1, "party_end_db_ms") == 0);
    const int64_t exp0 = r.LeaseCol(c1, "expires_db_ms"), t0 = r.DbNow();
    Tk tk;
    uint64_t ce = 0;
    switch (w) {
    case 0: CHECK(r.g->ReleaseCharacterLease(Fence(c1, A, e)).ok()); break;
    case 1:
        CHECK(reg->SetPolicy(1, ControlRole::Map, false) == WErr::Ok);
        CHECK(reg->SetPolicy(1, ControlRole::Map, true) == WErr::Ok);  // re-enable: no second revoke, marker kept
        break;
    case 2: {
        CHECK(reg->IssueAdmission(1, 12, 2, ControlRole::Map, 1, 60000) == WErr::Ok);
        auto rr = reg->Register({ 1, 12, ControlRole::Map }, { 500, 2 }, Registration());
        CHECK(rr.status == mmo::services::WireStatus::Ok && rr.registrationEpoch == 2);
        break;
    }
    case 3: CHECK(Issue(r, c1, A, e, 1, 1, tk) == mmo::persist::Error::Ok); SleepMs(5); break;  // H = issue + 1
    case 4: { SleepMs(60); uint64_t e2 = 0; CHECK(r.Acquire(c1, B, 600000, e2) && e2 == e + 1); break; }
    case 5:
        CHECK(Issue(r, c1, A, e, 600000, 1, tk) == mmo::persist::Error::Ok);
        CHECK(Claim(r, tk, B, 50, ce));  // 50 ms claim lease: a later Acquire takes it over and invalidates the ticket
        SleepMs(60);
        break;
    case 6: {
        r.clk = std::max(r.clk, r.DbNow());
        auto o = r.d->ReleasePresenceAndLease(r.Au(c1), ReleaseMode::Offline);
        CHECK(o.ok() && o.value.result == Result::Ok);
        break;
    }
    }
    const int64_t t1 = r.DbNow(), w1 = r.LeaseCol(c1, "party_end_db_ms");
    CHECK(w1 > 0 && r.LeaseCol(c1, "party_epoch") == int64_t(e));
    if (w == 4) CHECK(w1 == exp0);                        // takeover of an expired lease: W1 = old expiry
    else if (w == 6) CHECK(w1 == r.clk && r.Q("SELECT offline_since_db_ms FROM party_auth_presence WHERE character_id = " + N(c1)) == r.clk);
    else CHECK(w1 >= t0 && w1 <= t1);                     // live lease ended now: W1 = DB now (< old expiry)
    // two replacements without a finalize, then the final acquire on B: the first-end marker never moves
    const PeerIdentity R1{ 3, 31 }, R2{ 4, 41 };
    r.Replace(c1, R1);
    CHECK(r.LeaseCol(c1, "party_end_db_ms") == w1);
    r.Replace(c1, R2);
    CHECK(r.LeaseCol(c1, "party_end_db_ms") == w1);
    const uint64_t ef = r.Replace(c1, B);
    CHECK(r.LeaseCol(c1, "party_end_db_ms") == w1 && r.LeaseCol(c1, "party_epoch") == int64_t(e));
    int64_t origin = w1;
    if (w == 3 || w == 5) {
        const int64_t fin = TicketCol(r, 1, "finalize_by_db_ms"), exp = TicketCol(r, 1, "expires_db_ms"),
                      ended = TicketCol(r, 1, "ended_db_ms");
        CHECK(TicketCol(r, 1, "state") == 3 && ended > 0);  // invalidated by the first replacement (normal login)
        const int64_t H = fin != 0 ? fin : exp;
        origin = std::min(H, ended);
        if (w == 3) CHECK(origin == exp && exp < ended);    // expired issued ticket: H, never the later login time
        else CHECK(origin == ended && ended < fin);         // claimed, cancelled before F: the invalidation time
    }
    r.clk = origin + delta;
    const bool leave = delta >= kDefaultGraceMs;
    const PresenceReceipt fr = r.Finalize(c1, B, ef);
    if (fr.result != Result::Ok || fr.graceExpiredLeave != leave)
        std::printf("  G1-01 writer %d delta %lld: result %d grace %d\n", w, (long long)delta, int(fr.result), int(fr.graceExpiredLeave));
    CHECK(fr.result == Result::Ok && fr.graceExpiredLeave == leave);
    State st = r.Snap();
    CHECK((st.memberOf.count(c1) != 0) == !leave && st.memberOf.count(c2) == 1);
    CHECK(st.presence[c1].state == PresenceState::Online && st.presence[c1].node == B.node && st.presence[c1].leaseEpoch == ef);
    CHECK(st.leases[c1].partyEpoch == ef && st.leases[c1].partyEndDbMs == 0);  // W2 with the new presence
}
inline void G1Writers(const Hooks& h)
{
    const char* names[7] = { "GameStore ReleaseCharacterLease", "Registry SetPolicy(disable) -> RevokeBoot",
                             "Registry Register(new boot) -> RevokeBoot", "GameStore IssueTransferTicket (TransferIn)",
                             "GameStore AcquireCharacterLease takeover", "GameStore ClaimTransferTicket",
                             "composite ReleasePresenceAndLease(Offline)" };
    for (int w = 0; w < 7; ++w)
        Case("G1-01", std::string(names[w]) + ": W1 kept over 2 replacements; keep at origin+299999, leave at origin+300000",
             [&] { for (int64_t delta : { int64_t(299999), int64_t(300000) }) G1Writer(h, w, delta); });
}

// ================================================================== G1-02: late invalidation vs sweep order
// History A sweeps (map A) before the real Acquire invalidates the ticket; history B invalidates first, then sweeps.
// Origin = min(H, ended) (never the later login time). Compared: membership, presence rows, leader / pending at the
// evaluation (generation excluded: the histories commit different transaction counts).
struct G1Dec {
    std::map<CharId, PartyId> memberOf;
    std::map<CharId, PresenceRow> presence;
    std::vector<std::pair<CharId, bool>> lead;
    bool operator==(const G1Dec& o) const { return memberOf == o.memberOf && presence == o.presence && lead == o.lead; }
};
inline void G1Late(const Hooks& h)
{
    struct V { const char* what; uint32_t ttl; bool claim; };
    const V vs[3] = { { "issued ticket, cancelled long after H", 1, false },
                      { "issued ticket, cancelled before H", 600000, false },
                      { "claimed ticket, cancelled before F", 600000, true } };
    for (const V& v : vs) {
        Case("G1-02", std::string(v.what) + ": sweep-before == invalidate-before; origin min(H, ended)", [&] {
            for (int64_t delta : { int64_t(299999), int64_t(300000) }) {
                G1Dec dec[2];
                for (int hist = 0; hist < 2; ++hist) {
                    RW r(h);
                    const PeerIdentity A{ 1, 11 }, B{ 2, 21 };
                    r.Node(1, 11);
                    r.Node(2, 21);
                    const CharId c1 = r.Char("lsub"), c2 = r.Char("llead");
                    CHECK(r.Login(c2, B) && r.Login(c1, A));
                    r.Party({ c2, c1 });
                    Tk tk;
                    uint64_t ce = 0;
                    CHECK(Issue(r, c1, A, r.b[c1].epoch, v.ttl, 2, tk) == mmo::persist::Error::Ok);
                    if (v.claim) CHECK(Claim(r, tk, B, 50, ce));
                    SleepMs(60);
                    const int64_t fin = TicketCol(r, 2, "finalize_by_db_ms"), H = fin != 0 ? fin : TicketCol(r, 2, "expires_db_ms");
                    auto sweep = [&] {
                        r.clk = std::max(r.clk, r.DbNow());
                        auto s = r.d->SweepExpiredBindings(A, 64);
                        CHECK(s.ok() && s.value.result == Result::Ok);
                        return s.value;
                    };
                    uint64_t ef = 0;
                    if (hist == 0) {
                        const SweepReport s = sweep();
                        if (v.ttl == 1) CHECK(s.markedOffline == 1 && r.Q("SELECT offline_since_db_ms FROM party_auth_presence WHERE character_id = " + N(c1)) == H);
                        else CHECK(s.examined == 0);  // in flight (now < H): excluded
                        ef = r.Replace(c1, B);
                    } else {
                        ef = r.Replace(c1, B);
                        const SweepReport s = sweep();
                        CHECK(s.markedOffline == 1);
                    }
                    const int64_t ended = TicketCol(r, 2, "ended_db_ms");
                    CHECK(TicketCol(r, 2, "state") == 3 && ended > 0);
                    const int64_t origin = std::min(H, ended);
                    CHECK(v.ttl == 1 ? origin == H : origin == ended);
                    if (hist == 1 || v.ttl == 1)
                        CHECK(r.Q("SELECT offline_since_db_ms FROM party_auth_presence WHERE character_id = " + N(c1)) == origin);
                    r.clk = origin + delta;
                    const bool leave = delta >= kDefaultGraceMs;
                    const PresenceReceipt fr = r.Finalize(c1, B, ef);
                    CHECK(fr.result == Result::Ok && fr.graceExpiredLeave == leave);
                    State st = r.Snap();
                    dec[hist].memberOf = st.memberOf;
                    dec[hist].presence = st.presence;
                    for (auto& kv : st.parties) dec[hist].lead.emplace_back(kv.second.party.members.front().id, kv.second.pendingElection);
                    CHECK((st.memberOf.count(c1) != 0) == !leave);
                }
                CHECK(dec[0] == dec[1]);
            }
        });
    }
}

// ================================================================== FC-03: transfer deadline crossing and replay
inline void Fc03(const Hooks& h)
{
    Case("FC-03", "now_d=F-1 / now_f=F -> TransferDeadline, full rollback; applied replay at F and F+1 deadline-exempt; logout-intent replay -> BindingMismatch", [&] {
        Pair p(h, 51);
        CHECK(p.Login(1, A) && p.Login(2, A));
        p.MakeParty({ 1, 2 });
        uint64_t tk = 0, ce = 0;
        CHECK(p.m.TransferIn(2, A, p.s[2].epoch, 60000, &tk) == EnvResult::Ok);
        CHECK(p.m.ClaimTicket(tk, 5, B, &ce) == EnvResult::Ok);
        p.Env();
        const int64_t F = p.m.Ticket(tk)->finalizeByDbMs;
        p.mc.now = F - 5000;
        p.Renew(1);
        CHECK(p.m.RenewLease(2, B, ce) == EnvResult::Ok);  // the claimed lease stays live past F + 1
        p.Env();
        const TransferFence f{ 2, B, ce };
        const auto id = mmo::store::detail::FixtureId(tk), at = mmo::store::detail::FixtureId(5);
        // crossing: decision clock F-1, final clock F
        p.mc.now = F - 1;
        State before;
        CHECK(p.d->SnapshotV15ForTest(before));
        int64_t* clk = &p.mc.now;
        p.d->SetPreFinalCheckHookForTests([clk, F] { *clk = F; });
        auto x = p.d->FinalizeTransferWithPresence(B, id, at, f, 77);
        p.d->SetPreFinalCheckHookForTests({});
        CHECK(x.ok() && x.value.result == kTransferDeadline && x.value.presenceSeq == 0);
        State after;
        CHECK(p.d->SnapshotV15ForTest(after) && StateDiff(before, after) == nullptr);
        CHECK(after.tickets[tk].state == TicketState::Claimed);
        // control F-1 / F-1: Ok (model and DAL)
        p.mc.now = F - 1;
        auto a = p.m.FinalizeTransferWithPresence(B, tk, 5, f, 77);
        auto b = p.d->FinalizeTransferWithPresence(B, id, at, f, 77);
        p.Eq("FC-03 control", a, b);
        p.Same("FC-03 control");
        CHECK(b.value.result == Result::Ok && !b.value.replayed);
        const uint64_t seq = b.value.presenceSeq;
        p.s[2] = Pair::Sess{ B, ce, 77, seq, 0 };
        // applied exact replay at F and F + 1: deadline-exempt, same seq, replayed, no grace flag
        for (int64_t t : { F, F + 1 }) {
            p.mc.now = t;
            auto ra = p.m.FinalizeTransferWithPresence(B, tk, 5, f, 77);
            auto rb = p.d->FinalizeTransferWithPresence(B, id, at, f, 77);
            p.Eq("FC-03 replay", ra, rb);
            p.Same("FC-03 replay");
            CHECK(rb.value.result == Result::Ok && rb.value.replayed && rb.value.presenceSeq == seq && !rb.value.graceExpiredLeave);
        }
        // committed logout intent, then the replay again: BindingMismatch, the intent stays set
        auto au = p.Au(2);
        p.Mut("FC-03 intent", [&] { return p.m.RecordLogoutIntent(au); }, [&] { return p.d->RecordLogoutIntent(au); });
        auto ra = p.m.FinalizeTransferWithPresence(B, tk, 5, f, 77);
        auto rb = p.d->FinalizeTransferWithPresence(B, id, at, f, 77);
        p.Eq("FC-03 intent replay", ra, rb);
        p.Same("FC-03 intent replay");
        CHECK(rb.value.result == kBindingMismatch);
        State st;
        CHECK(p.d->SnapshotV15ForTest(st) && st.presence[2].logoutIntent && st.presence[2].presenceSeq == seq);
    });
}

// ================================================================== FC-04: Delegate target vs actor precedence
inline int64_t Receipts(const Hooks& h) { return h.scalar("SELECT COUNT(*) FROM party_auth_requests") * 1000 + h.scalar("SELECT COUNT(*) FROM party_auth_sessions"); }
inline void Fc04(const Hooks& h)
{
    Case("FC-04", "Delegate: target expiring only at FC -> TargetUnbound, no receipt; unbound at decision -> recordable; actor+target expiring at FC -> LeaseExpired wins, no receipt", [&] {
        {
            Pair p(h, 52);
            CHECK(p.Login(2, B));
            p.mc.now += 10000;
            CHECK(p.Login(1, A));  // distinct leases: the target (2) expires 10 s before the actor
            p.MakeParty({ 1, 2 });
            const int64_t X = p.m.LeaseOf(2)->expiresDbMs;
            CHECK(p.m.LeaseOf(1)->expiresDbMs > X);
            p.mc.now = X - 1;
            p.Use();
            State before;
            CHECK(p.d->SnapshotV15ForTest(before));
            const int64_t r0 = Receipts(h);
            int64_t* clk = &p.mc.now;
            p.d->SetPreFinalCheckHookForTests([clk, X] { *clk = X; });
            auto au = p.Au(1);
            auto r = p.d->Delegate(au, p.G(1), 2);
            p.d->SetPreFinalCheckHookForTests({});
            CHECK(r.ok() && r.value.result == kTargetUnbound);
            State after;
            CHECK(p.d->SnapshotV15ForTest(after) && StateDiff(before, after) == nullptr && Receipts(h) == r0);
            // already unbound at the decision clock: recordable business refusal (receipt + high-water written)
            p.mc.now = X;
            au = p.Au(1);
            p.Mut("FC-04 decision-time", [&] { return p.m.Delegate(au, p.G(1), 2); }, [&] { return p.d->Delegate(au, p.G(1), 2); });
            State s2;
            CHECK(p.d->SnapshotV15ForTest(s2));
            CHECK(Receipts(h) > r0 && s2.dedupe[1][p.s[1].seq].entries.count(au.requestId) == 1);
            CHECK(s2.dedupe[1][p.s[1].seq].entries[au.requestId].outcome.result == kTargetUnbound);
        }
        {
            Pair p(h, 53);
            CHECK(p.Login(1, A) && p.Login(2, B));  // same clock: both leases expire at X
            p.MakeParty({ 1, 2 });
            const int64_t X = p.m.LeaseOf(2)->expiresDbMs;
            CHECK(p.m.LeaseOf(1)->expiresDbMs == X);
            p.mc.now = X - 1;
            p.Use();
            State before;
            CHECK(p.d->SnapshotV15ForTest(before));
            const int64_t r0 = Receipts(h);
            int64_t* clk = &p.mc.now;
            p.d->SetPreFinalCheckHookForTests([clk, X] { *clk = X; });
            auto r = p.d->Delegate(p.Au(1), p.G(1), 2);
            p.d->SetPreFinalCheckHookForTests({});
            CHECK(r.ok() && r.value.result == kLeaseExpired);
            State after;
            CHECK(p.d->SnapshotV15ForTest(after) && StateDiff(before, after) == nullptr && Receipts(h) == r0);
        }
    });
}

// ================================================================== NUM-01: real writers at the epoch boundaries
inline std::string LeaseTicketDump(const Hooks& h)
{
    return h.dump("character_leases") + "#" + h.dump("transfer_tickets") + "#" + h.dump("character_applied_ops") + "#" +
           h.dump("characters");
}
inline void Num01(const Hooks& h)
{
    const uint64_t MAX = mmo::persist::lease::kMaxEpoch;
    Case("NUM-01", "real IssueTransferTicket / ClaimTransferTicket at live epoch MAX, MAX-1, MAX-2", [&] {
        for (uint64_t X : { MAX, MAX - 1, MAX - 2 }) {
            RW r(h);
            const PeerIdentity A{ 1, 11 }, B{ 2, 21 };
            const CharId c = r.Char("nboundc");
            uint64_t e = 0;
            CHECK(r.Acquire(c, A, 600000, e));
            CHECK(h.exec("UPDATE character_leases SET epoch = " + N(X) + " WHERE character_id = " + N(c)));  // context
            const std::string s0 = LeaseTicketDump(h);
            Tk tk;
            const mmo::persist::Error ie = Issue(r, c, A, X, 600000, 3, tk);
            if (X == MAX) {
                CHECK(ie != mmo::persist::Error::Ok);
                CHECK(LeaseTicketDump(h) == s0);  // refused before any write
                continue;
            }
            CHECK(ie == mmo::persist::Error::Ok);
            CHECK(r.LeaseCol(c, "epoch") == int64_t(X + 1) && r.LeaseCol(c, "owner_node") == 0 && r.LeaseCol(c, "expires_db_ms") == 0);
            const std::string s1 = LeaseTicketDump(h);
            uint64_t ce = 0;
            const bool claimed = Claim(r, tk, B, 30000, ce);
            if (X == MAX - 1) {
                CHECK(!claimed);
                CHECK(LeaseTicketDump(h) == s1);  // epoch MAX unowned: the claim needs MAX + 1, nothing written
            } else {
                CHECK(claimed && ce == MAX && r.LeaseCol(c, "epoch") == int64_t(MAX) && r.LeaseCol(c, "owner_node") == int64_t(B.node));
                CHECK(TicketCol(r, 3, "state") == 1);
            }
        }
    });
}

// ================================================================== NUM-02: signed deadline arithmetic (helper level)
inline void Num02Helper()
{
    Case("NUM-02 (helper/source level only)", "persist::lease::AddMs exact fit / +1 / sign bounds", [&] {
        int64_t out = -7;
        CHECK(mmo::persist::lease::AddMs(1000, INT64_MAX - 1000, out) && out == INT64_MAX);
        out = -7;
        CHECK(!mmo::persist::lease::AddMs(1000, INT64_MAX, out) && out == -7);  // unchanged on rejection
        CHECK(!mmo::persist::lease::AddMs(1000, INT64_MAX - 999, out) && out == -7);
        CHECK(mmo::persist::lease::AddMs(0, INT64_MAX, out) && out == INT64_MAX);
        CHECK(!mmo::persist::lease::AddMs(-1, 0, out) && !mmo::persist::lease::AddMs(5, -1, out));
        CHECK(mmo::persist::lease::AddMs(INT64_MAX, 0, out) && out == INT64_MAX);
        CHECK(!mmo::persist::lease::AddMs(INT64_MAX, 1, out));
    });
}

// ================================================================== NUM-03: presence_seq UINT64_MAX on the composites
inline void SetSeq(Pair& p, CharId c, uint64_t seq)
{
    p.m.MutableStateForTest().presence[c].presenceSeq = seq;
    p.Use();
    CHECK(p.h.exec("UPDATE party_auth_presence SET presence_seq = " + N(seq) + " WHERE character_id = " + N(c)));
    p.s[c].seq = seq;
    p.Same("SetSeq");
}
inline void Num03(const Hooks& h)
{
    const uint64_t MAX = UINT64_MAX, HI = (uint64_t(1) << 63) + 5;
    Case("NUM-03", "presence_seq 2^63+5 / UINT64_MAX across finalize, transfer finalize, release, intent, mutation, sweep (model differential)", [&] {
        {   // FinalizeLogin: MAX refuses (IdsExhausted, row kept); 2^63+5 increments unsigned
            Pair p(h, 61);
            CHECK(p.Login(1, A) && p.Login(2, A));
            SetSeq(p, 1, MAX);
            SetSeq(p, 2, HI);
            const uint64_t sgc = p.sgc;
            CHECK(!p.Login(1, A));  // Keep claim with a new SG
            CHECK(p.h.scalar("SELECT presence_seq FROM party_auth_presence WHERE character_id = 1") == -1);
            CHECK(p.h.scalar("SELECT session_gen FROM party_auth_presence WHERE character_id = 1") == int64_t(p.s[1].sg));
            CHECK(p.Login(2, A) && p.s[2].seq == HI + 1 && p.sgc == sgc + 2);
            CHECK(p.mismatches == 0);
        }
        {   // FinalizeTransfer at MAX: IdsExhausted, ticket / lease / presence untouched
            Pair p(h, 62);
            CHECK(p.Login(1, A) && p.Login(2, A));
            p.MakeParty({ 1, 2 });
            SetSeq(p, 2, MAX);
            uint64_t tk = 0, ce = 0;
            CHECK(p.m.TransferIn(2, A, p.s[2].epoch, 60000, &tk) == EnvResult::Ok);
            CHECK(p.m.ClaimTicket(tk, 5, B, &ce) == EnvResult::Ok);
            p.Env();
            State before;
            CHECK(p.d->SnapshotV15ForTest(before));
            const TransferFence f{ 2, B, ce };
            auto a = p.m.FinalizeTransferWithPresence(B, tk, 5, f, 88);
            auto b = p.d->FinalizeTransferWithPresence(B, mmo::store::detail::FixtureId(tk), mmo::store::detail::FixtureId(5), f, 88);
            p.Eq("NUM-03 transfer", a, b);
            CHECK(b.value.result == Result::IdsExhausted);
            State after;
            CHECK(p.d->SnapshotV15ForTest(after) && StateDiff(before, after) == nullptr);
        }
        {   // mutation receipts keyed by MAX, intent, releases, election, sweep, last-member leave: no wrap, bits kept
            Pair p(h, 63);
            CHECK(p.Login(1, A) && p.Login(2, A) && p.Login(3, B) && p.Login(4, B));
            SetSeq(p, 1, MAX);
            SetSeq(p, 2, HI);
            SetSeq(p, 3, MAX - 1);
            SetSeq(p, 4, MAX);
            p.MakeParty({ 1, 2, 3 });
            auto au = p.Au(1, true);  // exact replay of the leader's last receipt (keyed by presence_seq MAX)
            p.Mut("NUM-03 replay", [&] { return p.m.Invite(au, p.G(1) - 1, 3); }, [&] { return p.d->Invite(au, p.G(1) - 1, 3); });
            au = p.Au(3);
            p.Mut("NUM-03 intent", [&] { return p.m.RecordLogoutIntent(au); }, [&] { return p.d->RecordLogoutIntent(au); });
            au = p.Au(1);
            p.Mut("NUM-03 leader offline", [&] { return p.m.ReleasePresenceAndLease(au, ReleaseMode::Offline); },
                  [&] { return p.d->ReleasePresenceAndLease(au, ReleaseMode::Offline); });
            CHECK(p.h.scalar("SELECT presence_seq FROM party_auth_presence WHERE character_id = 1") == -1);
            au = p.Au(2);
            p.Mut("NUM-03 leave", [&] { return p.m.ReleasePresenceAndLease(au, ReleaseMode::Leave); },
                  [&] { return p.d->ReleasePresenceAndLease(au, ReleaseMode::Leave); });
            au = p.Au(4);
            p.Mut("NUM-03 create", [&] { return p.m.Create(au, 0); }, [&] { return p.d->Create(au, 0); });
            p.mc.now += 400000;
            p.Mut("NUM-03 sweep A", [&] { return p.m.SweepExpiredBindings(A, 64); }, [&] { return p.d->SweepExpiredBindings(A, 64); });
            p.Mut("NUM-03 sweep B", [&] { return p.m.SweepExpiredBindings(B, 64); }, [&] { return p.d->SweepExpiredBindings(B, 64); });
            State st;
            CHECK(p.d->SnapshotV15ForTest(st));
            CHECK(st.presence[1].presenceSeq == MAX && st.presence[2].presenceSeq == HI && st.presence[4].presenceSeq == MAX);
            CHECK(st.dedupe.count(1) && st.dedupe[1].count(MAX) && st.dedupe[4].count(MAX));
            CHECK(p.mismatches == 0);
        }
        {   // generation MAX-1 -> MAX once; at MAX the composite release refuses and leaves lease/presence untouched
            for (uint64_t g : { MAX - 1, MAX }) {
                Pair p(h, 64);
                CHECK(p.Login(1, A) && p.Login(2, A));
                p.MakeParty({ 1, 2 });
                const PartyId pid = p.m.PartyOf(1);
                p.m.SetGenerationForTest(pid, g);
                p.Use();
                CHECK(h.exec("UPDATE party_auth_parties SET generation = " + N(g) + " WHERE party_id = " + N(int64_t(pid))));
                State before;
                CHECK(p.d->SnapshotV15ForTest(before));
                auto au = p.Au(1);
                // R-39 Phase 0: a leader Offline release is presence-only; the leader's Leave changes the party
                auto a = p.m.ReleasePresenceAndLease(au, ReleaseMode::Leave);
                auto b = p.d->ReleasePresenceAndLease(au, ReleaseMode::Leave);
                p.Eq("NUM-03 gen", a, b);
                p.Same("NUM-03 gen");
                if (g == MAX) {
                    CHECK(b.value.result == Result::IdsExhausted);
                    State after;
                    CHECK(p.d->SnapshotV15ForTest(after));
                    CHECK(after.leases == before.leases && after.presence == before.presence && after.parties == before.parties);
                } else {
                    CHECK(b.value.result == Result::Ok && b.value.generation == MAX);
                }
            }
        }
    });
}

// ================================================================== SQL / DDL (M14 completion)
inline void DdlMore(const Hooks& h)
{
    Case("M14", "post-migration DDL: dedupe keys / zero ids / recordable results / PK / FK probes", [&] {
        h.fresh();
        int probes = 0, wrong = 0;
        auto probe = [&](bool accept, const std::string& sql) {
            ++probes;
            const bool ok = h.exec(sql);
            if (ok != accept) { ++wrong; std::printf("  DDL probe expected %s: %s\n", accept ? "accept" : "reject", sql.c_str()); }
        };
        const std::string ses = "INSERT INTO party_auth_sessions(actor_id, presence_seq, high_water) VALUES(";
        probe(true, ses + "5, 1, 1)");
        probe(true, ses + "5, " + N(UINT64_MAX) + ", " + N(UINT64_MAX) + ")");  // u64 bits (<> 0, not >= 0)
        probe(false, ses + "5, 0, 1)");
        probe(false, ses + "5, 2, 0)");
        probe(false, ses + "0, 3, 1)");
        probe(false, ses + "5, 1, 9)");  // duplicate primary key
        const std::string rq = "INSERT INTO party_auth_requests(actor_id, presence_seq, request_id, op, target, invite_id,"
                               " expected_gen, result, party_id, generation, out_invite_id, epoch, dropped) VALUES(5, 1, ";
        int64_t rid = 1;
        for (int res = 0; res <= 37; ++res) {
            const bool ok = res <= 26 || res == 34 || res == 35;
            probe(ok, rq + N(rid++) + ", 0, 0, 0, 0, " + std::to_string(res) + ", 0, 0, 0, 0, '')");
        }
        probe(false, rq + "0, 0, 0, 0, 0, 0, 0, 0, 0, 0, '')");     // request id 0
        probe(false, rq + "1, 0, 0, 0, 0, 0, 0, 0, 0, 0, '')");     // duplicate key (request 1 recorded above)
        probe(false, rq + "500, 7, 0, 0, 0, 0, 0, 0, 0, 0, '')");   // op outside 0..6
        probe(false, "INSERT INTO party_auth_requests(actor_id, presence_seq, request_id, op, target, invite_id, expected_gen,"
                     " result, party_id, generation, out_invite_id, epoch, dropped) VALUES(6, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, '')");  // orphan
        probe(true, "INSERT INTO party_auth_presence(character_id, state, node, boot, lease_epoch, session_gen, presence_seq,"
                    " offline_since_db_ms, logout_intent) VALUES(901, 0, 0, 0, 0, 1, 1, 0, 0)");
        probe(false, "INSERT INTO party_auth_presence(character_id, state, node, boot, lease_epoch, session_gen, presence_seq,"
                     " offline_since_db_ms, logout_intent) VALUES(901, 0, 0, 0, 0, 1, 1, 0, 0)");  // duplicate
        probe(false, "INSERT INTO party_auth_presence(character_id, state, node, boot, lease_epoch, session_gen, presence_seq,"
                     " offline_since_db_ms, logout_intent) VALUES(0, 0, 0, 0, 0, 1, 1, 0, 0)");    // id 0
        // atomic rejection: a failing multi-row insert leaves nothing
        const int64_t n0 = h.scalar("SELECT COUNT(*) FROM party_auth_sessions");
        probe(false, ses + "7, 1, 1), (7, 0, 1)");
        CHECK(h.scalar("SELECT COUNT(*) FROM party_auth_sessions") == n0);
        CHECK(wrong == 0 && probes == 6 + 38 + 4 + 3 + 1);
        std::printf("  M14 DDL probes: %d, wrong %d\n", probes, wrong);
    });
}

// ================================================================== migration (both backends)
// The rich v14 fixture: V14PopulatedSql + V14ClaimedTicketsSql + leases at epoch 1 / MAX-1 / MAX (M07) + tickets in
// every state with claimed 0 and positive (M08). Characters 1..5 and account 1 are created here.
inline std::string V14RichSql(const Hooks& h)
{
    const uint64_t MAX = mmo::persist::lease::kMaxEpoch;
    std::string s = "INSERT INTO accounts(id, username, password_hash) VALUES(1, 'm', 'x');"
                    "INSERT INTO characters(id, account_id, name, class_id) VALUES(1, 1, 'a', 0), (2, 1, 'b', 0), (3, 1, 'c', 0),"
                    " (4, 1, 'd', 0), (5, 1, 'e', 0);" +
                    V14PopulatedSql() + V14ClaimedTicketsSql(h) +
                    "INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) VALUES(1, 1, 11, 1, 5000),"
                    " (2, 2, 21, " + N(MAX - 1) + ", 6000), (3, 3, 31, " + N(MAX) + ", 7000);";
    const int st[6] = { 0, 1, 2, 2, 3, 3 };
    const int64_t claimed[6] = { 0, 7000, 0, 8000, 0, 9000 };
    for (int i = 0; i < 6; ++i)
        s += "INSERT INTO transfer_tickets(transfer_id, character_id, account_id, op_id, fingerprint, source_node, source_boot,"
             " source_epoch, dest_world, dest_map, dest_region, result_data_version, ticket_hash, issued_db_ms, expires_db_ms,"
             " state, claim_attempt, claim_node, claim_boot, claim_epoch, claimed_db_ms, ended_db_ms) VALUES(" + Hex16(h, 910 + i) +
             ", 2, 1, " + std::to_string(20 + i) + ", 3, 2, 21, 4, 7, 2, 70, 5, " + Hex32(h, 910 + i) + ", 100, 200, " +
             std::to_string(st[i]) + ", " + (claimed[i] ? Hex16(h, 60 + i) : std::string("NULL")) + ", " + (claimed[i] ? "2, 21, 5, " : "0, 0, 0, ") +
             std::to_string(claimed[i]) + ", " + (st[i] >= 2 ? "300" : "0") + ");";
    return s;
}
inline std::string Row(const Hooks& h, const std::string& sql_cols, const std::string& table, const std::string& where)
{
    std::string out;
    std::string cols = sql_cols;
    std::size_t at = 0;
    while (at <= cols.size()) {
        std::size_t c = cols.find(',', at);
        if (c == std::string::npos) c = cols.size();
        std::string col = cols.substr(at, c - at);
        while (!col.empty() && col[0] == ' ') col.erase(0, 1);
        out += std::to_string(h.scalar("SELECT " + col + " FROM " + table + " WHERE " + where)) + ",";
        at = c + 1;
    }
    return out;
}
// M02 / M03 / M07 / M08 oracle on the migrated rich fixture (M from CheckMigratedPopulated).
inline void CheckMigratedRich(const Hooks& h, int64_t M)
{
    const uint64_t MAX = mmo::persist::lease::kMaxEpoch;
    const std::string m = std::to_string(M), hi = std::to_string(INT64_MIN), hi5 = std::to_string(INT64_MIN + 5);
    const std::string pc = "state, node, boot, lease_epoch, session_gen, presence_seq, offline_since_db_ms, logout_intent";
    // M03: every presence field
    CHECK(Row(h, pc, "party_auth_presence", "character_id = 1") == "3,0,0,0,-1,-1," + m + ",0,");
    CHECK(Row(h, pc, "party_auth_presence", "character_id = 2") == "3,0,0,0,1,1," + m + ",0,");
    CHECK(Row(h, pc, "party_auth_presence", "character_id = 3") == "0,0,0,0,7,7,0,0,");
    CHECK(Row(h, pc, "party_auth_presence", "character_id = 4") == "3,0,0,0,1,1," + m + ",0,");
    CHECK(Row(h, pc, "party_auth_presence", "character_id = 5") == "3,0,0,0," + hi5 + "," + hi5 + "," + m + ",0,");
    CHECK(h.scalar("SELECT COUNT(*) FROM party_auth_presence") == 5);
    // M02: member order, epochs, generations, invites, counters; pending on every party; structural leader first
    const std::string mc = "party_id, epoch, pos";
    CHECK(Row(h, mc, "party_auth_members", "character_id = 1") == "5," + hi + ",0,");
    CHECK(Row(h, mc, "party_auth_members", "character_id = 2") == "5,-1,1,");
    CHECK(Row(h, mc, "party_auth_members", "character_id = 5") == "6,9,0,");
    CHECK(Row(h, mc, "party_auth_members", "character_id = 4") == "6,10,1,");
    CHECK(h.scalar("SELECT COUNT(*) FROM party_auth_members") == 4);
    CHECK(Row(h, "invite_id, inviter_id, party_id, expires_ms", "party_auth_invites", "target_id = 3") == "-2,1,5,123456,");
    CHECK(h.scalar("SELECT COUNT(*) FROM party_auth_invites") == 1);
    CHECK(Row(h, "generation, pending_election", "party_auth_parties", "party_id = 5") == "-1,1,");
    CHECK(Row(h, "generation, pending_election", "party_auth_parties", "party_id = 6") == hi5 + ",1,");
    // M07: lease fields preserved, marker 0
    const std::string lc = "owner_node, owner_boot, epoch, expires_db_ms, party_epoch, party_end_db_ms";
    CHECK(Row(h, lc, "character_leases", "character_id = 1") == "1,11,1,5000,0,0,");
    CHECK(Row(h, lc, "character_leases", "character_id = 2") == "2,21," + N(MAX - 1) + ",6000,0,0,");
    CHECK(Row(h, lc, "character_leases", "character_id = 3") == "3,31," + N(MAX) + ",7000,0,0,");
    CHECK(h.scalar("SELECT COUNT(*) FROM character_leases") == 3);
    // M08: every ticket field kept, finalize_by = claimed + 30000 for claimed or nonzero claimed, 0 otherwise
    const std::string tc = "character_id, account_id, op_id, fingerprint, source_node, source_boot, source_epoch, dest_world,"
                           " dest_map, dest_region, result_data_version, issued_db_ms, expires_db_ms, state, claim_node,"
                           " claim_boot, claim_epoch, claimed_db_ms, ended_db_ms, finalize_by_db_ms";
    const int st[6] = { 0, 1, 2, 2, 3, 3 };
    const int64_t claimed[6] = { 0, 7000, 0, 8000, 0, 9000 }, fin[6] = { 0, 37000, 0, 38000, 0, 39000 };
    for (int i = 0; i < 6; ++i) {
        const std::string exp = "2,1," + std::to_string(20 + i) + ",3,2,21,4,7,2,70,5,100,200," + std::to_string(st[i]) + "," +
                                (claimed[i] ? "2,21,5," : "0,0,0,") + std::to_string(claimed[i]) + "," + (st[i] >= 2 ? "300" : "0") +
                                "," + std::to_string(fin[i]) + ",";
        const std::string got = Row(h, tc, "transfer_tickets", "transfer_id = " + Hex16(h, 910 + i));
        if (got != exp) std::printf("  M08 ticket %d: %s (expected %s)\n", i, got.c_str(), exp.c_str());
        CHECK(got == exp);
        CHECK(h.scalar("SELECT COUNT(*) FROM transfer_tickets WHERE transfer_id = " + Hex16(h, 910 + i) + " AND ticket_hash = " +
                       Hex32(h, 910 + i) + " AND " + (claimed[i] ? "claim_attempt = " + Hex16(h, 60 + i) : std::string("claim_attempt IS NULL"))) == 1);
    }
    CHECK(h.scalar("SELECT COUNT(*) FROM transfer_tickets") == 10);
}

// A migrated rich world + the model started from the same logical pre-state. The model's pre-state is the DAL's
// post-state with every migration-touched field reverted to its v14 value (presence: tombstone-shaped rows of the v14
// presences, members without v14 presence absent; pending_election 0; finalize_by 0; lease markers 0), then
// PartyAuthorityV15Model::MigrateFromV14ForTest at clock M. M19: the two complete states must be identical.
struct Mig {
    std::unique_ptr<Pair> p;
    int64_t M = 0;
    bool ok = false;
};
inline Mig Migrated(const Hooks& h, uint64_t seed = 77)
{
    Mig g;
    if (!h.freshAt(14)) { CHECK(!"freshAt 14"); return g; }
    CHECK(h.exec(V14RichSql(h)));
    IPartyAuthorityV15* d = h.openV15();
    CHECK(d != nullptr && h.schemaVersion() == 15);
    if (!d) return g;
    g.M = CheckMigratedPopulated(h.scalar);
    State ds;
    CHECK(d->SnapshotV15ForTest(ds));
    State pre = ds;
    for (CharId c : { CharId(2), CharId(4) }) pre.presence.erase(c);
    for (auto& kv : pre.presence) { kv.second.state = PresenceState::Tombstone; kv.second.offlineSinceDbMs = 0; }
    for (auto& kv : pre.parties) kv.second.pendingElection = false;
    for (auto& kv : pre.tickets) kv.second.finalizeByDbMs = 0;
    g.p = std::make_unique<Pair>(h, d, pre, g.M, seed);
    g.p->m.MigrateFromV14ForTest();
    g.p->mc.now = g.M;
    g.ok = g.p->Same("M19 migrated state vs model MigrateFromV14ForTest");
    return g;
}
// FNV-1a over the normalized state (M -> 0): identical digests on both backends = the same logical migration.
inline uint64_t Digest(const State& s0, int64_t M)
{
    State s = s0;
    for (auto& kv : s.presence) if (kv.second.offlineSinceDbMs == M) kv.second.offlineSinceDbMs = 0;
    uint64_t x = 1469598103934665603ull;
    auto mix = [&](uint64_t v) { for (int i = 0; i < 8; ++i) { x ^= (v >> (8 * i)) & 0xff; x *= 1099511628211ull; } };
    for (auto& kv : s.presence) { mix(uint64_t(kv.first)); mix(uint64_t(kv.second.state)); mix(kv.second.node); mix(kv.second.boot);
                                  mix(kv.second.leaseEpoch); mix(kv.second.sessionGen); mix(kv.second.presenceSeq);
                                  mix(uint64_t(kv.second.offlineSinceDbMs)); mix(kv.second.logoutIntent); }
    for (auto& kv : s.parties) { mix(uint64_t(kv.first)); mix(kv.second.party.generation); mix(kv.second.pendingElection);
                                 for (auto& mm : kv.second.party.members) { mix(uint64_t(mm.id)); mix(mm.epoch); } }
    for (auto& kv : s.leases) { mix(uint64_t(kv.first)); mix(kv.second.ownerNode); mix(kv.second.ownerBoot); mix(kv.second.epoch);
                                mix(uint64_t(kv.second.expiresDbMs)); mix(kv.second.partyEpoch); mix(uint64_t(kv.second.partyEndDbMs)); }
    for (auto& kv : s.tickets) { mix(kv.first); mix(uint64_t(kv.second.state)); mix(uint64_t(kv.second.claimedDbMs));
                                 mix(uint64_t(kv.second.finalizeByDbMs)); mix(uint64_t(kv.second.endedDbMs)); mix(kv.second.claimEpoch); }
    for (auto& kv : s.invites) { mix(uint64_t(kv.first)); mix(kv.second.inviteId); }
    mix(uint64_t(s.nextPartyId)); mix(s.nextInviteId); mix(s.nextEpoch); mix(s.dedupe.size());
    return x;
}
constexpr uint64_t kMigrationDigest = 0x99318a9b33430f37ull;  // observed identically on SQLite and PG (first run of both)

inline void MigrationCases(const Hooks& h)
{
    // M02 / M03 / M07 / M08 field oracle + M19 model / cross-backend digest
    Case("M02/M03/M07/M08", "rich v14 fixture: members, pending, every presence field, leases 1/MAX-1/MAX, tickets in every state", [&] {
        Mig g = Migrated(h);
        CHECK(g.ok);
        if (g.p) CheckMigratedRich(h, g.M);
    });
    Case("M19", "migrated state == model MigrateFromV14ForTest (complete state); normalized digest equal across backends", [&] {
        Mig g = Migrated(h);
        CHECK(g.ok);
        if (!g.p) return;
        State ds;
        CHECK(g.p->d->SnapshotV15ForTest(ds));
        const uint64_t dg = Digest(ds, g.M);
        std::printf("  M19 normalized migration digest %016llx\n", (unsigned long long)dg);
        if (kMigrationDigest != 0) CHECK(dg == kMigrationDigest);
        // approved post-migration calls on both sides (registration, logins: high-bit seq, MAX seq, exhausted gen)
        Pair& p = *g.p;
        p.m.RegisterNode(A.node, A.boot, kRoleMap);
        p.m.RegisterNode(S.node, S.boot, kRoleSocial);
        p.Env();
        p.mc.now = g.M + 1000;
        CHECK(p.Login(4, A));
        p.Login(5, A);
        p.Login(1, A);
        p.Login(2, A);
        CHECK(p.mismatches == 0);
    });
    // M05: u64 sequence bits; incrementable high-bit seq; UINT64_MAX exhausted
    Case("M05", "u64 presence_seq bits survive; 2^63+5 increments unsigned on finalize; UINT64_MAX finalize -> IdsExhausted, row kept", [&] {
        Mig g = Migrated(h);
        if (!g.p) { CHECK(!"migrated"); return; }
        Pair& p = *g.p;
        p.m.RegisterNode(A.node, A.boot, kRoleMap);
        p.Env();
        p.mc.now = g.M + 1000;
        CHECK(p.Login(5, A) && p.s[5].seq == (uint64_t(1) << 63) + 6);
        CHECK(h.scalar("SELECT presence_seq FROM party_auth_presence WHERE character_id = 5") == INT64_MIN + 6);
        const std::string before = h.dump("party_auth_presence");
        CHECK(!p.Login(1, A));
        CHECK(h.scalar("SELECT presence_seq FROM party_auth_presence WHERE character_id = 1") == -1);
        CHECK(h.scalar("SELECT state FROM party_auth_presence WHERE character_id = 1") == 3);
        CHECK(h.dump("party_auth_presence") == before);
        CHECK(p.mismatches == 0);
    });
    // M06 + TRACE-01: nodes > 2^32 and high-bit u64 ids; lock order with normalized u64 node keys; ticket order
    Case("M06+TRACE-01", "node 2^32+7 / 2^63+3 bits through finalize, grant, mutation; L1 keys ascending as u64; L4 by (character, transfer_id)", [&] {
        Mig g = Migrated(h);
        if (!g.p) { CHECK(!"migrated"); return; }
        Pair& p = *g.p;
        const uint64_t N1 = (uint64_t(1) << 32) + 7, N2 = (uint64_t(1) << 63) + 3;
        const PeerIdentity P1{ N1, (uint64_t(1) << 40) + 3 }, P2{ N2, 5 };
        p.m.RegisterNode(N1, P1.boot, kRoleMap);
        p.m.RegisterNode(N2, P2.boot, kRoleMap);
        p.m.RegisterNode(S.node, S.boot, kRoleSocial);
        // two unrelated finalized tickets of 4 and one of 5 (context): several rows per ticket lock
        for (int i = 0; i < 3; ++i) {
            TicketRow t;
            t.character = i < 2 ? 4 : 5;
            t.state = TicketState::Finalized;
            t.sourceNode = 77; t.sourceBoot = 77; t.sourceEpoch = 77;
            t.issuedDbMs = 1; t.expiresDbMs = 2; t.endedDbMs = 3;
            p.m.MutableStateForTest().tickets[950 - uint64_t(i)] = t;
        }
        p.Env();
        p.mc.now = g.M + 1000;
        CHECK(p.Login(4, P1) && p.Login(5, P2));
        CHECK(h.scalar("SELECT node FROM party_auth_presence WHERE character_id = 4") == int64_t(N1));
        CHECK(h.scalar("SELECT node FROM party_auth_presence WHERE character_id = 5") == int64_t(N2));
        CHECK(h.scalar("SELECT boot FROM party_auth_presence WHERE character_id = 4") == int64_t(P1.boot));
        std::vector<std::tuple<int, int64_t, std::string>> tr;
        p.d->SetLockTraceForTests([&](int lv, int64_t k, const std::string& sql) { tr.emplace_back(lv, k, sql); });
        auto ga = p.m.AuthorizeGrant(S, 4, 5);
        auto gb = p.d->AuthorizeGrant(S, 4, 5);
        p.Eq("M06 grant", ga, gb);
        CHECK(gb.value.result == Result::Ok && gb.value.grant.sender.node == N1 && gb.value.grant.recipient.node == N2 &&
              gb.value.grant.sender.boot == P1.boot);
        auto l1Ok = [&](const char* what) {
            std::vector<uint64_t> keys;
            for (auto& t : tr) if (std::get<0>(t) == 1) keys.push_back(uint64_t(std::get<1>(t)));
            bool asc = keys.size() >= 2, signedAsc = true;
            for (std::size_t i = 1; i < keys.size(); ++i) {
                if (keys[i] < keys[i - 1]) asc = false;
                if (int64_t(keys[i]) < int64_t(keys[i - 1])) signedAsc = false;
            }
            if (!asc) std::printf("  TRACE-01 %s: L1 keys not ascending as u64\n", what);
            CHECK(asc && !signedAsc);  // the high-bit key is last as u64, first as signed: normalized order proven
        };
        l1Ok("grant");
        tr.clear();
        auto au = p.Au(5);
        p.Mut("M06 release", [&] { return p.m.ReleasePresenceAndLease(au, ReleaseMode::Offline); },
              [&] { return p.d->ReleasePresenceAndLease(au, ReleaseMode::Offline); });
        l1Ok("release");
        std::vector<int64_t> l4;
        bool ordered = true;
        for (auto& t : tr)
            if (std::get<0>(t) == 4) {
                l4.push_back(std::get<1>(t));
                const std::string& q = std::get<2>(t);
                if (q.find("ORDER BY transfer_id") == std::string::npos && q.find("transfer_tickets (S") == std::string::npos) ordered = false;
            }
        CHECK(l4 == std::vector<int64_t>({ 4, 5 }) && ordered);
        p.d->SetLockTraceForTests(nullptr);
        // identity mismatch: the u32-truncated node is refused, nothing changes
        MutationAuth bad = p.Au(4);
        bad.map.node = uint32_t(N1);
        p.Mut("M06 truncated node", [&] { return p.m.Leave(bad, p.G(4)); }, [&] { return p.d->Leave(bad, p.G(4)); });
        // stale old binding after a re-acquire: refused without changes
        const uint64_t oldEpoch = p.s[4].epoch;
        p.mc.now += 40000;
        uint64_t e2 = 0;
        CHECK(p.m.AcquireLease(4, P2, &e2) == EnvResult::Ok && e2 == oldEpoch + 1);
        p.Env();
        auto sa = p.m.FinalizeLoginPresence({ P1, 4, oldEpoch, 990 });
        auto sb = p.d->FinalizeLoginPresence({ P1, 4, oldEpoch, 990 });
        p.Eq("M06 stale", sa, sb);
        p.Same("M06 stale");
        CHECK(sb.value.result != Result::Ok);
        CHECK(p.mismatches == 0);
    });
    // M10: dedupe retired / re-keyed; the first new-bound request; an old historical receipt authorizes nothing
    Case("M10", "old dedupe empty; first new-bound receipt keyed by the new presence_seq; old (sg -1, request 5) receipt cannot replay", [&] {
        Mig g = Migrated(h);
        if (!g.p) { CHECK(!"migrated"); return; }
        Pair& p = *g.p;
        CHECK(h.scalar("SELECT COUNT(*) FROM party_auth_requests") == 0 && h.scalar("SELECT COUNT(*) FROM party_auth_sessions") == 0);
        p.m.RegisterNode(A.node, A.boot, kRoleMap);
        p.Env();
        p.mc.now = g.M + 1000;
        const MutationAuth old{ A, { 1, 1, uint64_t(-1), uint64_t(-1) }, 5 };
        p.Mut("M10 old receipt", [&] { return p.m.Create(old, 0); }, [&] { return p.d->Create(old, 0); });
        CHECK(h.scalar("SELECT COUNT(*) FROM party_auth_requests") == 0);
        CHECK(p.Login(4, A));
        auto au = p.Au(4);
        p.Mut("M10 first bound", [&] { return p.m.Create(au, 0); }, [&] { return p.d->Create(au, 0); });
        CHECK(h.scalar("SELECT COUNT(*) FROM party_auth_requests WHERE actor_id = 4 AND presence_seq = " + N(p.s[4].seq) +
                       " AND request_id = " + N(au.requestId)) == 1);
        CHECK(h.scalar("SELECT high_water FROM party_auth_sessions WHERE actor_id = 4 AND presence_seq = " + N(p.s[4].seq)) == int64_t(au.requestId));
        CHECK(p.mismatches == 0);
    });
    // M11: pending election before grace: pre-bind refusals write nothing; the returning member is elected
    Case("M11", "pre-bind mutation / grant refused without writes; finalize before M+grace clears pending and elects the returning member", [&] {
        Mig g = Migrated(h);
        if (!g.p) { CHECK(!"migrated"); return; }
        Pair& p = *g.p;
        p.m.RegisterNode(A.node, A.boot, kRoleMap);
        p.m.RegisterNode(S.node, S.boot, kRoleSocial);
        p.Env();
        p.mc.now = g.M + 1000;
        State s0;
        CHECK(p.d->SnapshotV15ForTest(s0));
        const MutationAuth fake{ A, { 5, 1, 1, uint64_t(INT64_MIN + 5) }, 1 };  // the structural leader, never bound
        p.Mut("M11 pre-bind mutation", [&] { return p.m.Kick(fake, uint64_t(INT64_MIN + 5), 4); },
              [&] { return p.d->Kick(fake, uint64_t(INT64_MIN + 5), 4); });
        auto ga = p.m.AuthorizeGrant(S, 5, 4);
        auto gb = p.d->AuthorizeGrant(S, 5, 4);
        p.Eq("M11 pre-bind grant", ga, gb);
        CHECK(gb.value.result != Result::Ok);
        State s1;
        CHECK(p.d->SnapshotV15ForTest(s1) && StateDiff(s0, s1) == nullptr);
        CHECK(p.Login(4, A));
        State s2;
        CHECK(p.d->SnapshotV15ForTest(s2));
        CHECK(!s2.parties[6].pendingElection && s2.parties[6].party.members.front().id == 4 && s2.memberOf[5] == 6);
        CHECK(s2.parties[6].party.generation == uint64_t(INT64_MIN + 5) + 1);
        CHECK(p.mismatches == 0);
    });
    // M18 (behavioral part, both backends): ticket hash uniqueness and the requests -> sessions FK after migration
    Case("M18 (behavioral)", "migrated: duplicate ticket_hash rejected; request without session rejected; with session accepted", [&] {
        Mig g = Migrated(h);
        if (!g.p) { CHECK(!"migrated"); return; }
        CHECK(!h.exec("INSERT INTO transfer_tickets(transfer_id, character_id, account_id, op_id, fingerprint, source_node, source_boot,"
                      " source_epoch, dest_world, dest_map, dest_region, result_data_version, ticket_hash, issued_db_ms, expires_db_ms,"
                      " state) VALUES(" + Hex16(h, 990) + ", 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, " + Hex32(h, 910) + ", 1, 2, 0)"));
        const std::string rq = "INSERT INTO party_auth_requests(actor_id, presence_seq, request_id, op, target, invite_id,"
                               " expected_gen, result, party_id, generation, out_invite_id, epoch, dropped) VALUES(4, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, '')";
        CHECK(!h.exec(rq));
        CHECK(h.exec("INSERT INTO party_auth_sessions(actor_id, presence_seq, high_water) VALUES(4, 1, 1)") && h.exec(rq));
        CHECK(h.scalar("SELECT COUNT(*) FROM transfer_tickets") == 10);
    });
    // M12: grace equality and exhaustion, finalize-alone vs sweep-then-finalize
    Case("M12", "clock M+grace-1 / M+grace / M+grace+1: finalize alone vs sweep then finalize; party 5 at generation MAX exhausts", [&] {
        for (int64_t dt : { int64_t(-1), int64_t(0), int64_t(1) }) {
            G1Dec dec[2];
            for (int sched = 0; sched < 2; ++sched) {
                Mig g = Migrated(h);
                if (!g.p) { CHECK(!"migrated"); return; }
                Pair& p = *g.p;
                p.m.RegisterNode(A.node, A.boot, kRoleMap);
                p.Env();
                p.mc.now = g.M + kDefaultGraceMs + dt;
                if (sched == 1) {
                    auto a = p.m.SweepExpiredBindings(A, 64);
                    auto b = p.d->SweepExpiredBindings(A, 64);
                    p.Eq("M12 sweep", a, b);
                    p.Same("M12 sweep");
                    if (dt >= 0) CHECK(b.value.left == 2 && b.value.exhausted == 2 && h.scalar("SELECT COUNT(*) FROM party_auth_members WHERE party_id = 5") == 2);
                    else CHECK(b.value.left == 0 && b.value.exhausted == 0);
                }
                uint64_t e = 0;
                CHECK(p.m.AcquireLease(4, A, &e) == EnvResult::Ok);
                p.Env();
                const PresenceClaim pc{ A, 4, e, 31 };
                auto a = p.m.FinalizeLoginPresence(pc);
                auto b = p.d->FinalizeLoginPresence(pc);
                p.Eq("M12 finalize", a, b);
                p.Same("M12 finalize");
                CHECK(b.value.result == Result::Ok);
                CHECK(b.value.graceExpiredLeave == (dt >= 0 && sched == 0));  // the flag describes this transaction only
                State st;
                CHECK(p.d->SnapshotV15ForTest(st));
                CHECK((st.memberOf.count(4) != 0) == (dt < 0));
                dec[sched].memberOf = st.memberOf;
                dec[sched].presence = { { 4, st.presence[4] } };
                dec[sched].presence[4].presenceSeq = 0;
                CHECK(p.mismatches == 0);
            }
            // membership of the returning member and its presence state agree (party 6 / 5 rows differ by history)
            CHECK(dec[0].memberOf.count(4) == dec[1].memberOf.count(4) && dec[0].presence[4].state == dec[1].presence[4].state);
        }
    });
}

inline void RunAcceptance(const Hooks& h)
{
    G1Writers(h);
    G1Late(h);
    Fc03(h);
    Fc04(h);
    Num01(h);
    Num02Helper();
    // NUM-02 coverage, three levels: (a) here: the lease::AddMs helper bounds (Num02Helper) and the source audit that
    // every lease/ticket expiry site calls lease::AddMs (RunAddMsSourceAudit); (b) the backend expiry controls driven
    // through the injected DB clock seam (persist::expiry::ScopedTestDbClock, synthetic near-INT64_MAX clock):
    // expiry_overflow_tests (SQLite) and pg_expiry_overflow_tests (PostgreSQL); (c) a real wall-clock near-INT64_MAX
    // end-to-end run: not tested.
    std::printf("  NUM-02 coverage: (a) lease::AddMs helper + source audit tested here (Num02Helper, RunAddMsSourceAudit);"
                " (b) backend expiry controls via the injected DB clock seam (ScopedTestDbClock, synthetic near-INT64_MAX):"
                " see expiry_overflow_tests / pg_expiry_overflow_tests\n");
    std::printf("  NOT TESTED NUM-02 (c) end-to-end with a real wall-clock DbNow near INT64_MAX (synthetic clock only, see (b))\n");
    Num03(h);
    DdlMore(h);
    MigrationCases(h);
}
}  // namespace pa15
