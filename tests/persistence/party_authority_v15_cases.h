// v15 PartyAuthority DAL contract cases (R5.1), shared by the SQLite runner (party_authority_v15_store_tests) and the
// PostgreSQL runner (pg_world_store_tests). The include site defines CHECK, g_pass/g_fail, and includes the store.
//
// Differential: the pure reference model PartyAuthorityV15Model and the DAL run the same random operation stream
// with the same DB clock value and identical scripted entropy. After every model fixture env write (lease acquire /
// renew / release, RevokeBoot, TransferIn, Claim, node registration), the env tables (registry, policy, characters,
// leases, tickets) are copied from the model into the DB with raw SQL, so both sides start each authority op from
// the same rows. After every authority op the returned result AND the complete stored state are compared.
#pragma once
#include "PartyAuthorityV15Model.h"
#include "IPartyAuthorityStore.h"
#include "PartyAuthorityStoreCommon.h"

#include <cinttypes>
#include <deque>
#include <functional>
#include <map>
#include <random>
#include <string>
#include <vector>

namespace pa15 {
using namespace mmo::core::partyauth;
using namespace mmo::core::partyauth::v15;
using mmo::store::IPartyAuthorityV15;
using mmo::store::TransferId16;

struct Hooks {
    std::function<IPartyAuthorityV15*()> fresh;       // empty PA + env tables, returns the store (schema 15)
    std::function<bool(const std::string&)> exec;      // raw SQL on a separate fixture connection
    std::function<int64_t(const std::string&)> scalar;
    std::string blobPrefix, blobSuffix;                // 16-byte literal: SQLite X'..'  PG '\x..'::bytea
    std::string boolTrue = "1", boolFalse = "0";       // registry_node_policy.enabled literal
    std::function<bool(const std::string& table, bool on)> failWrite;  // fault injection (statement error)
};

struct Clock : IDbClock {
    int64_t now = 1000;
    int64_t Now() override { return now; }
};
struct Ent : IElectionEntropy {
    std::deque<uint64_t> q;
    std::mt19937_64* rng = nullptr;
    bool fail = false;
    bool Next64(uint64_t& o) override
    {
        if (fail) return false;
        if (!q.empty()) { o = q.front(); q.pop_front(); return true; }
        o = rng ? (*rng)() : 0;
        return true;
    }
};

inline std::string HexRaw(uint64_t key)
{
    const TransferId16 v = mmo::store::detail::FixtureId(key);
    static const char* d = "0123456789abcdef";
    std::string s;
    for (uint8_t b : v) { s += d[b >> 4]; s += d[b & 15]; }
    return s;
}
inline std::string Hex16(const Hooks& h, uint64_t key) { return h.blobPrefix + HexRaw(key) + h.blobSuffix; }
inline std::string Hex32(const Hooks& h, uint64_t key) { return h.blobPrefix + HexRaw(key) + HexRaw(key) + h.blobSuffix; }
inline bool operator==(const BoundGrantDecision& a, const BoundGrantDecision& b) { return a.result == b.result && a.grant == b.grant; }
inline std::string N(uint64_t v) { return std::to_string(int64_t(v)); }  // bit-preserving
inline std::string N(int64_t v) { return std::to_string(v); }

// Copies the model's env tables into the DB.
inline bool SyncEnv(const Hooks& h, const State& s)
{
    bool ok = h.exec("DELETE FROM registry_node_policy") && h.exec("DELETE FROM registry_nodes") &&
              h.exec("DELETE FROM character_leases") && h.exec("DELETE FROM transfer_tickets");
    for (auto& kv : s.registry)
        ok = ok && h.exec("INSERT INTO registry_nodes(node_id, active_boot, registration_epoch, role) VALUES(" + N(kv.first) + "," +
                          N(kv.second.activeBoot) + "," + N(kv.second.registrationEpoch) + "," + N(int64_t(kv.second.role)) + ")");
    for (auto& kv : s.policy)
        ok = ok && h.exec("INSERT INTO registry_node_policy(node_id, authorized_role, enabled) VALUES(" + N(kv.first) + "," +
                          N(int64_t(kv.second.role)) + "," + (kv.second.enabled ? h.boolTrue : h.boolFalse) + ")");
    for (CharId c : s.characters)
        if (h.scalar("SELECT COUNT(*) FROM characters WHERE id = " + N(c)) == 0)
            ok = ok && h.exec("INSERT INTO characters(id, account_id, name, class_id) VALUES(" + N(c) + ", 1, 'v15c" + N(c) + "', 0)");
    for (auto& kv : s.leases) {
        const LeaseRow& l = kv.second;
        ok = ok && h.exec("INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms, party_epoch,"
                          " party_end_db_ms) VALUES(" + N(kv.first) + "," + N(l.ownerNode) + "," + N(l.ownerBoot) + "," +
                          N(l.epoch) + "," + N(l.expiresDbMs) + "," + N(l.partyEpoch) + "," + N(l.partyEndDbMs) + ")");
    }
    for (auto& kv : s.tickets) {
        const TicketRow& t = kv.second;
        ok = ok && h.exec("INSERT INTO transfer_tickets(transfer_id, character_id, account_id, op_id, fingerprint, source_node,"
                          " source_boot, source_epoch, dest_world, dest_map, dest_region, result_data_version, ticket_hash,"
                          " issued_db_ms, expires_db_ms, state, claim_attempt, claim_node, claim_boot, claim_epoch,"
                          " claimed_db_ms, ended_db_ms, finalize_by_db_ms) VALUES(" + Hex16(h, kv.first) + "," + N(t.character) +
                          ", 1, 0, 0, " + N(t.sourceNode) + "," + N(t.sourceBoot) + "," + N(t.sourceEpoch) + ", 0, 0, 0, 0, " +
                          Hex32(h, kv.first) + "," + N(t.issuedDbMs) + "," + N(t.expiresDbMs) + "," +
                          N(int64_t(t.state)) + "," + (t.claimAttempt ? Hex16(h, t.claimAttempt) : std::string("NULL")) + "," +
                          N(t.claimNode) + "," + N(t.claimBoot) + "," + N(t.claimEpoch) + "," + N(t.claimedDbMs) + "," +
                          N(t.endedDbMs) + "," + N(t.finalizeByDbMs) + ")");
    }
    return ok;
}

inline const char* StateDiff(const State& a, const State& b)
{
    if (a.registry != b.registry) return "registry";
    if (a.policy != b.policy) return "policy";
    if (a.characters != b.characters) return "characters";
    if (a.leases != b.leases) return "leases";
    if (a.presence != b.presence) return "presence";
    if (a.tickets != b.tickets) return "tickets";
    if (a.parties != b.parties) return "parties";
    if (a.memberOf != b.memberOf) return "memberOf";
    if (a.invites != b.invites) return "invites";
    if (a.dedupe != b.dedupe) return "dedupe";
    if (a.nextPartyId != b.nextPartyId || a.nextInviteId != b.nextInviteId || a.nextEpoch != b.nextEpoch) return "counters";
    return nullptr;
}

static const PeerIdentity A{ 1, 11 }, B{ 2, 21 }, S{ 9, 91 };

// One differential world: model + DAL on the same clock value and identical entropy streams.
struct Pair {
    const Hooks& h;
    Clock mc;
    Ent me, de;
    std::mt19937_64 mrng, drng;
    PartyAuthorityV15Model m;
    IPartyAuthorityV15* d = nullptr;
    struct Sess { PeerIdentity map; uint64_t epoch = 0, sg = 0, seq = 0, req = 0; };
    std::map<CharId, Sess> s;
    uint64_t sgc = 0;
    int mismatches = 0;
    std::string lastOp;
    Pair(const Hooks& hk, uint64_t seed, int64_t graceMs = kDefaultGraceMs)
        : h(hk), mrng(seed), drng(seed), m(mc, me, ModelConfig{ Config{}, graceMs, kDefaultLeaseTtlMs })
    {
        me.rng = &mrng;
        de.rng = &drng;
        d = h.fresh();
        d->SetElectionEntropy(&de);
        d->SetGraceMs(graceMs);
        d->SetClockForTestsV15([this] { return mc.now; });
        m.RegisterNode(A.node, A.boot, kRoleMap);
        m.RegisterNode(B.node, B.boot, kRoleMap);
        m.RegisterNode(S.node, S.boot, kRoleSocial);
        Env();
    }
    void Env() { CHECK(SyncEnv(h, m.GetState())); }
    bool Same(const char* what)
    {
        State ds;
        if (!d->SnapshotV15ForTest(ds)) { CHECK(!"snapshot"); return false; }
        State ms = m.GetState();
        ds.nextTicketId = ms.nextTicketId;
        const char* diff = StateDiff(ms, ds);
        if (diff) {
            if (++mismatches <= 5) std::printf("  state mismatch after %s: %s\n", what, diff);
            CHECK(diff == nullptr);
            return false;
        }
        return true;
    }
    template <class X, class Y> bool Eq(const char* what, const X& a, const Y& b)
    {
        const bool okA = a.status == Status::Ok, okB = b.status == mmo::store::StoreStatus::Ok;
        const bool ok = okA == okB && (!okA || a.value == b.value);
        if (!ok && ++mismatches <= 5) std::printf("  result mismatch in %s (status %d/%d)\n", what, int(a.status), int(b.status));
        CHECK(ok);
        return ok;
    }
    MutationAuth Au(CharId c, bool same = false)
    {
        Sess& x = s[c];
        return MutationAuth{ x.map, { c, x.epoch, x.sg, x.seq }, same ? x.req : ++x.req };
    }
    // login on `map` (env acquire + finalize on both sides)
    bool Login(CharId c, PeerIdentity map)
    {
        m.AddCharacter(c);
        uint64_t e = 0;
        if (m.AcquireLease(c, map, &e) != EnvResult::Ok) { Env(); return false; }
        Env();
        const uint64_t sg = ++sgc;
        const PresenceClaim pc{ map, c, e, sg };
        auto a = m.FinalizeLoginPresence(pc);
        auto b = d->FinalizeLoginPresence(pc);
        Eq("FinalizeLoginPresence", a, b);
        Same("FinalizeLoginPresence");
        if (a.status == Status::Ok && a.value.result == Result::Ok) { s[c] = Sess{ map, e, sg, a.value.presenceSeq, 0 }; return true; }
        return false;
    }
    uint64_t G(CharId c) const { return m.Generation(m.PartyOf(c)); }
    template <class F, class G2> void Mut(const char* what, F&& fm, G2&& fd)
    {
        auto a = fm();
        auto b = fd();
        Eq(what, a, b);
        Same(what);
    }
};

// ---- the randomized differential (>= 3000 ops)
inline void Differential(const Hooks& h, uint64_t seed, int ops)
{
    Pair p(h, seed);
    std::mt19937_64 r(seed * 7919 + 1);
    auto pick = [&](int n) { return int(r() % uint64_t(n)); };
    const CharId kChars = 7;
    const PeerIdentity maps[2] = { A, B };
    std::map<CharId, uint64_t> tickets;  // last ticket per character
    for (int i = 0; i < ops && p.mismatches == 0; ++i) {
        p.mc.now += int64_t(pick(4) == 0 ? 40000 + pick(300000) : pick(15000));
        const CharId c = 1 + pick(int(kChars)), t = 1 + pick(int(kChars));
        auto& x = p.s[c];
        const bool stale = pick(10) == 0;  // sometimes a stale / replayed auth
        switch (pick(20)) {
        case 0: case 1: p.Login(c, maps[pick(2)]); break;
        case 2: p.m.RenewLease(c, x.map, x.epoch); p.Env(); break;
        case 3: p.m.ReleaseLease(c, x.map, x.epoch); p.Env(); break;
        case 4: if (pick(6) == 0) { p.m.RevokeBoot(maps[pick(2)]); p.Env(); } break;
        case 5: {
            uint64_t tk = 0;
            if (p.m.TransferIn(c, x.map, x.epoch, 20000 + pick(60000), &tk) == EnvResult::Ok) tickets[c] = tk;
            p.Env();
            break;
        }
        case 6: {
            if (!tickets.count(c)) break;
            const PeerIdentity dst = maps[pick(2)];
            uint64_t ce = 0;
            const uint64_t att = 100 + uint64_t(c);
            if (p.m.ClaimTicket(tickets[c], att, dst, &ce) == EnvResult::Ok) {
                p.Env();
                const uint64_t sg = ++p.sgc;
                const TransferFence f{ c, dst, ce };
                auto a = p.m.FinalizeTransferWithPresence(dst, tickets[c], att, f, sg);
                auto b = p.d->FinalizeTransferWithPresence(dst, mmo::store::detail::FixtureId(tickets[c]),
                                                          mmo::store::detail::FixtureId(att), f, sg);
                p.Eq("FinalizeTransfer", a, b);
                p.Same("FinalizeTransfer");
                if (a.status == Status::Ok && a.value.result == Result::Ok) p.s[c] = Pair::Sess{ dst, ce, sg, a.value.presenceSeq, 0 };
            } else {
                p.Env();
            }
            break;
        }
        case 7: { auto au = p.Au(c, stale); const uint64_t g = p.G(c);
                  p.Mut("Create", [&] { return p.m.Create(au, g); }, [&] { return p.d->Create(au, g); }); break; }
        case 8: case 9: { auto au = p.Au(c, stale); const uint64_t g = p.G(c);
                  p.Mut("Invite", [&] { return p.m.Invite(au, g, t); }, [&] { return p.d->Invite(au, g, t); }); break; }
        case 10: case 11: { auto* inv = p.m.InviteFor(c); const uint64_t id = inv ? inv->inviteId : 1 + pick(5);
                  auto au = p.Au(c, stale); const uint64_t g = p.G(c);
                  if (pick(5) == 0) p.Mut("Decline", [&] { return p.m.Decline(au, g, id); }, [&] { return p.d->Decline(au, g, id); });
                  else p.Mut("Accept", [&] { return p.m.Accept(au, g, id); }, [&] { return p.d->Accept(au, g, id); });
                  break; }
        case 12: { auto au = p.Au(c, stale); const uint64_t g = p.G(c) + (pick(8) == 0);
                  p.Mut("Leave", [&] { return p.m.Leave(au, g); }, [&] { return p.d->Leave(au, g); }); break; }
        case 13: { auto au = p.Au(c, stale); const uint64_t g = p.G(c);
                  if (pick(2)) p.Mut("Kick", [&] { return p.m.Kick(au, g, t); }, [&] { return p.d->Kick(au, g, t); });
                  else p.Mut("Delegate", [&] { return p.m.Delegate(au, g, t); }, [&] { return p.d->Delegate(au, g, t); });
                  break; }
        case 14: { auto au = p.Au(c, stale);
                  p.Mut("Intent", [&] { return p.m.RecordLogoutIntent(au); }, [&] { return p.d->RecordLogoutIntent(au); }); break; }
        case 15: case 16: { auto au = p.Au(c, stale); const ReleaseMode md = pick(2) ? ReleaseMode::Offline : ReleaseMode::Leave;
                  p.Mut("Release", [&] { return p.m.ReleasePresenceAndLease(au, md); },
                        [&] { return p.d->ReleasePresenceAndLease(au, md); }); break; }
        case 17: { const PeerIdentity mp = pick(8) == 0 ? PeerIdentity{ 5, 55 } : maps[pick(2)];
                  p.Mut("Sweep", [&] { return p.m.SweepExpiredBindings(mp, 64); },
                        [&] { return p.d->SweepExpiredBindings(mp, 64); }); break; }
        case 18: { auto a = p.m.AuthorizeGrant(S, c, t);
                  auto b = p.d->AuthorizeGrant(S, c, t);
                  p.Eq("Grant", a, b);
                  if (a.status == Status::Ok && a.value.result == Result::Ok) {
                      p.mc.now += pick(3000);
                      p.Mut("Delivery", [&] { return p.m.AuthorizeBoundDelivery(S, a.value.grant); },
                            [&] { return p.d->AuthorizeBoundDelivery(S, a.value.grant); });
                  }
                  break; }
        case 19: if (pick(10) == 0) { p.m.RegisterNode(maps[pick(2)].node, 11 + uint64_t(pick(3)) * 10, kRoleMap); p.Env(); } break;
        }
        std::string why;
        CHECK(p.m.CheckInvariants(&why));
    }
    std::printf("  differential seed %" PRIu64 ": %d ops, %d mismatches\n", seed, ops, p.mismatches);
}

// ---- targeted scenarios on the DAL alone (each checked against the model too)

// G1 sweep-before vs sweep-after and the msg-104 generation semantics.
inline void GenerationAndInvites(const Hooks& h)
{
    // (a) dead-binding leader reconnecting with nobody else eligible: net 0 generation in one tx; sweep then
    // finalize: +2. G1-E equality covers membership/presence/authority, NOT generation.
    for (int path = 0; path < 2; ++path) {
        Pair p(h, 42);
        CHECK(p.Login(1, A) && p.Login(2, A));
        auto au = p.Au(1);
        CHECK(p.d->Create(au, 0).value.result == Result::Ok); p.m.Create(au, 0);
        au = p.Au(1);
        auto inv = p.m.Invite(au, 1, 2); CHECK(p.d->Invite(au, 1, 2).value == inv.value);
        au = p.Au(2);
        auto acc = p.m.Accept(au, 0, inv.value.inviteId); CHECK(p.d->Accept(au, 0, inv.value.inviteId).value == acc.value);
        // 2 releases (offline): leader 1 stays; 1's binding dies (no renew)
        au = p.Au(2);
        p.Mut("Release2", [&] { return p.m.ReleasePresenceAndLease(au, ReleaseMode::Offline); },
              [&] { return p.d->ReleasePresenceAndLease(au, ReleaseMode::Offline); });
        const uint64_t g0 = p.m.Generation(p.m.PartyOf(1));
        p.mc.now += 60000;  // 1's lease (30 s) expired
        if (path == 1) p.Mut("Sweep", [&] { return p.m.SweepExpiredBindings(A, 64); }, [&] { return p.d->SweepExpiredBindings(A, 64); });
        CHECK(p.Login(1, A));
        const uint64_t g1 = p.m.Generation(p.m.PartyOf(1));
        CHECK(p.m.Leader(p.m.PartyOf(1)) == 1 && !p.m.PendingElection(p.m.PartyOf(1)));
        if (path == 0) CHECK(g1 == g0);      // net 0: Offline->pending->re-elect in one transaction
        else CHECK(g1 == g0 + 2);            // sweep (+1 pending) then finalize (+1 elected)
        p.Same("G1");
    }
    // (b) invites are invalidated on every observed leader loss, also on re-election of the same id.
    {
        Pair p(h, 43);
        CHECK(p.Login(1, A) && p.Login(2, A) && p.Login(3, A));
        auto au = p.Au(1);
        p.m.Create(au, 0); p.d->Create(au, 0);
        au = p.Au(1);
        auto inv = p.m.Invite(au, 1, 3); p.d->Invite(au, 1, 3);
        CHECK(inv.value.result == Result::Ok && p.m.InviteFor(3));
        p.mc.now += 60000;  // everybody's lease expired; 1 re-logs in -> it is the only eligible: re-elected
        CHECK(p.Login(1, A));
        CHECK(p.m.InviteFor(3) == nullptr);  // dropped although the leader id is the same
        p.Same("invite-invalidation");
    }
}

// F-1 / F boundary of finalize_by and the gen max / max-1 (GEN-2).
inline void Boundaries(const Hooks& h)
{
    for (int64_t delta : { -1, 0 }) {
        Pair p(h, 7);
        CHECK(p.Login(1, A));
        uint64_t tk = 0, ce = 0;
        CHECK(p.m.TransferIn(1, A, p.s[1].epoch, 60000, &tk) == EnvResult::Ok);
        CHECK(p.m.ClaimTicket(tk, 5, B, &ce) == EnvResult::Ok);
        p.Env();
        const int64_t F = p.m.Ticket(tk)->finalizeByDbMs;
        p.mc.now = F - 5000;  // keep the claimed lease live past F, so finalize_by alone decides
        CHECK(p.m.RenewLease(1, B, ce) == EnvResult::Ok);
        p.Env();
        p.mc.now = F + delta;
        const TransferFence f{ 1, B, ce };
        auto a = p.m.FinalizeTransferWithPresence(B, tk, 5, f, 99);
        auto b = p.d->FinalizeTransferWithPresence(B, mmo::store::detail::FixtureId(tk), mmo::store::detail::FixtureId(5), f, 99);
        p.Eq("F boundary", a, b);
        if (b.value.result != (delta < 0 ? Result::Ok : kTransferDeadline)) std::printf("  F%+d: result %d\n", int(delta), int(b.value.result));
        CHECK(b.value.result == (delta < 0 ? Result::Ok : kTransferDeadline));
        p.Same("F boundary");
    }
    for (uint64_t g : { UINT64_MAX - 1, UINT64_MAX }) {
        Pair p(h, 8);
        CHECK(p.Login(1, A) && p.Login(2, A));
        auto au = p.Au(1);
        p.m.Create(au, 0); p.d->Create(au, 0);
        const PartyId pid = p.m.PartyOf(1);
        p.m.SetGenerationForTest(pid, g);
        CHECK(h.exec("UPDATE party_auth_parties SET generation = " + N(g) + " WHERE party_id = " + N(int64_t(pid))));
        au = p.Au(1);
        p.Mut("Invite@gen", [&] { return p.m.Invite(au, g, 2); }, [&] { return p.d->Invite(au, g, 2); });
        au = p.Au(1);
        auto lv = p.d->Leave(au, g);
        auto lm = p.m.Leave(au, g);
        p.Eq("Leave@gen", lm, lv);
        CHECK(lv.value.result == (g == UINT64_MAX ? Result::IdsExhausted : Result::Ok));
        p.Same("gen bound");
    }
}

// FR with an actor/winner that expires between now_d and now_f (pre-commit hook moves the clock).
inline void FinalCheckExpiry(const Hooks& h)
{
    Pair p(h, 9);
    CHECK(p.Login(1, A));
    const int64_t X = p.m.LeaseOf(1)->expiresDbMs;
    p.mc.now = X - 1;
    int64_t* clk = &p.mc.now;
    p.d->SetPreFinalCheckHookForTests([clk, X] { *clk = X; });
    auto au = p.Au(1);
    auto r = p.d->Create(au, 0);
    CHECK(r.status == mmo::store::StoreStatus::Ok && r.value.result == kLeaseExpired);
    p.d->SetPreFinalCheckHookForTests({});
    State ds;
    CHECK(p.d->SnapshotV15ForTest(ds) && ds.parties.empty());
}

// C02 (choice: an Offline release with a committed logout intent is a Leave), msg 085 origin.
inline void C02AndMsg085(const Hooks& h)
{
    {
        Pair p(h, 10);
        CHECK(p.Login(1, A) && p.Login(2, A));
        auto au = p.Au(1);
        p.m.Create(au, 0); p.d->Create(au, 0);
        au = p.Au(1);
        auto iv = p.m.Invite(au, 1, 2); p.d->Invite(au, 1, 2);
        au = p.Au(2);
        p.m.Accept(au, 0, iv.value.inviteId); p.d->Accept(au, 0, iv.value.inviteId);
        au = p.Au(2);
        p.Mut("Intent", [&] { return p.m.RecordLogoutIntent(au); }, [&] { return p.d->RecordLogoutIntent(au); });
        au = p.Au(2);
        p.Mut("Release(intent)", [&] { return p.m.ReleasePresenceAndLease(au, ReleaseMode::Offline); },
              [&] { return p.d->ReleasePresenceAndLease(au, ReleaseMode::Offline); });
        State ds;
        CHECK(p.d->SnapshotV15ForTest(ds) && !ds.memberOf.count(2) && ds.presence[2].state == PresenceState::Tombstone);
    }
    for (int variant = 0; variant < 3; ++variant) {
        Pair p(h, 11);
        p.mc.now = 0;
        CHECK(p.Login(1, A) && p.Login(2, A));
        auto au = p.Au(1);
        p.m.Create(au, 0); p.d->Create(au, 0);
        au = p.Au(1);
        auto iv = p.m.Invite(au, 1, 2); p.d->Invite(au, 1, 2);
        au = p.Au(2);
        p.m.Accept(au, 0, iv.value.inviteId); p.d->Accept(au, 0, iv.value.inviteId);
        uint64_t tk = 0;
        CHECK(p.m.TransferIn(2, A, p.s[2].epoch, 60000, &tk) == EnvResult::Ok);
        p.Env();
        if (variant == 1) {
            p.mc.now = 200000;
            p.Mut("Sweep085", [&] { return p.m.SweepExpiredBindings(A, 64); }, [&] { return p.d->SweepExpiredBindings(A, 64); });
        }
        p.mc.now = 600000;
        uint64_t e = 0;
        CHECK(p.m.AcquireLease(2, B, &e) == EnvResult::Ok);
        p.Env();
        if (variant == 2)
            p.Mut("Sweep085b", [&] { return p.m.SweepExpiredBindings(A, 64); }, [&] { return p.d->SweepExpiredBindings(A, 64); });
        const PresenceClaim pc{ B, 2, e, 9 };
        auto a = p.m.FinalizeLoginPresence(pc);
        auto b = p.d->FinalizeLoginPresence(pc);
        p.Eq("085", a, b);
        CHECK(b.value.result == Result::Ok && b.value.graceExpiredLeave == (variant != 2));
        p.Same("085");
    }
}

// Fault injection: a statement error on each v15 write gives Io and nothing changes.
inline void Faults(const Hooks& h)
{
    if (!h.failWrite) return;
    const char* tables[] = { "party_auth_presence", "character_leases", "party_auth_parties", "party_auth_members",
                             "party_auth_requests", "party_auth_invites", "transfer_tickets" };
    for (const char* tb : tables) {
        for (int op = 0; op < 3; ++op) {
            Pair p(h, 12);
            CHECK(p.Login(1, A) && p.Login(2, A));
            auto au = p.Au(1);
            p.m.Create(au, 0); p.d->Create(au, 0);
            au = p.Au(1);
            auto iv = p.m.Invite(au, 1, 2); p.d->Invite(au, 1, 2);
            State before;
            CHECK(p.d->SnapshotV15ForTest(before));
            uint64_t e = 0;
            if (op == 2) {  // env acquire first (a takeover of 2's lease by A after expiry), then snapshot
                p.mc.now += 60000;
                CHECK(p.m.AcquireLease(2, A, &e) == EnvResult::Ok);
                p.Env();
                CHECK(p.d->SnapshotV15ForTest(before));
            }
            CHECK(h.failWrite(tb, true));
            mmo::store::StoreStatus st = mmo::store::StoreStatus::Ok;
            if (op == 0) { au = p.Au(2); st = p.d->Accept(au, 0, iv.value.inviteId).status; }
            else if (op == 1) { au = p.Au(1); st = p.d->ReleasePresenceAndLease(au, ReleaseMode::Offline).status; }
            else st = p.d->FinalizeLoginPresence({ A, 2, e, 777 }).status;
            CHECK(h.failWrite(tb, false));
            State after;
            CHECK(p.d->SnapshotV15ForTest(after));
            if (st == mmo::store::StoreStatus::Ok) {
                // this op does not write that table: the trigger never fired, nothing to assert
                continue;
            }
            CHECK(StateDiff(before, after) == nullptr);
        }
    }
}

// Static lock order: every composite's lock trace is non-decreasing in (level, key) and never touches L1-L4 after L6.
inline void LockOrder(const Hooks& h)
{
    Pair p(h, 13);
    std::vector<std::pair<int, int64_t>> tr;
    p.d->SetLockTraceForTests([&](int lv, int64_t k, const std::string&) { tr.emplace_back(lv, k); });
    auto ordered = [&](const char* what) {
        bool ok = true;
        for (std::size_t i = 1; i < tr.size(); ++i) {
            if (tr[i].first == 0) { continue; }
            // a new attempt restarts at L1 / L2 after a rollback (planner restart): split there
            if (tr[i].first < tr[i - 1].first && tr[i].first <= 1) continue;
            if (tr[i] < tr[i - 1] && !(tr[i].first == 4 && tr[i - 1].first == 4 && tr[i].second == tr[i - 1].second)) ok = false;
        }
        if (!ok) std::printf("  lock order violated in %s\n", what);
        CHECK(ok);
        tr.clear();
    };
    CHECK(p.Login(3, A)); ordered("FinalizeLogin");
    CHECK(p.Login(1, B)); ordered("FinalizeLogin B");
    auto au = p.Au(3); p.m.Create(au, 0); p.d->Create(au, 0); ordered("Create");
    au = p.Au(3); auto iv = p.m.Invite(au, 1, 1); p.d->Invite(au, 1, 1); ordered("Invite");
    au = p.Au(1); p.m.Accept(au, 0, iv.value.inviteId); p.d->Accept(au, 0, iv.value.inviteId); ordered("Accept");
    au = p.Au(3); p.Mut("Release", [&] { return p.m.ReleasePresenceAndLease(au, ReleaseMode::Offline); },
                        [&] { return p.d->ReleasePresenceAndLease(au, ReleaseMode::Offline); }); ordered("Release");
    p.mc.now += 400000;
    p.Mut("Sweep", [&] { return p.m.SweepExpiredBindings(A, 64); }, [&] { return p.d->SweepExpiredBindings(A, 64); });
    ordered("Sweep");
    p.d->AuthorizeGrant(S, 1, 3); ordered("Grant");
}

inline void RunAll(const Hooks& h, int diffOps)
{
    GenerationAndInvites(h);
    Boundaries(h);
    FinalCheckExpiry(h);
    C02AndMsg085(h);
    LockOrder(h);
    Faults(h);
    for (uint64_t seed : { 1ull, 2ull, 3ull }) Differential(h, seed, diffOps);
}
}  // namespace pa15
