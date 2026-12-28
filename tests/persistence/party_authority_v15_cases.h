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
#include "GameStore.h"
#include "RegistryStoreCommon.h"

#include <cinttypes>
#include <deque>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace pa15 {
using namespace mmo::core::partyauth;
using namespace mmo::core::partyauth::v15;
using mmo::store::IPartyAuthorityV15;
using mmo::store::TransferId16;

struct Hooks {
    std::function<IPartyAuthorityV15*()> fresh;       // empty PA + env tables, returns the store (schema 15)
    std::function<bool(const std::string&)> exec;      // raw SQL on the fixture connection of the selected store
    std::function<void(IPartyAuthorityV15*)> select;   // selects the fixture connection of that store (several worlds)
    std::function<int64_t(const std::string&)> scalar;
    std::string blobPrefix, blobSuffix;                // 16-byte literal: SQLite X'..'  PG '\x..'::bytea
    std::string boolTrue = "1", boolFalse = "0";       // registry_node_policy.enabled literal
    std::function<bool(const std::string& table, bool on)> failWrite;  // fault injection (statement error)
    // silent zero-row fault: the statement succeeds but changes no row (SQLite RAISE(IGNORE), PG trigger RETURN NULL)
    std::function<bool(const std::string& table, const std::string& event, bool on)> silentWrite;
    std::function<int64_t()> faultHits;  // non-transactional count of silentWrite trigger firings (proves the fault was hit)
    // SQL-01: row-selective silent skip. `when` is a row predicate on NEW/OLD (empty = every row of the event); only
    // the matching rows are skipped (SQLite trigger WHEN + RAISE(IGNORE), PG row trigger WHEN + RETURN NULL), and only
    // they count in faultHits.
    std::function<bool(const std::string& table, const std::string& event, const std::string& when, bool on)> silentWhere;
    // ---- acceptance fixtures (party_authority_v15_acceptance_cases.h)
    // the REAL GameStore / Registry on the database of the selected store (same file / schema), owned by the runner
    std::function<mmo::persist::IGameStore*()> game;
    std::function<mmo::store::registry::RegistryEngine*()> registry;
    std::string nowSql;  // the DB clock in ms (the clock the real GameStore / Registry writers use)
    std::function<std::string(const std::string& table)> dump;  // every row of a table, canonical text
    // migration fixtures: a NEW database / schema at `version` (0 = nothing applied) becomes the exec/scalar target;
    // openV15 opens the v15 party store on it (this applies the migration) or returns nullptr; schemaVersion reads it
    std::function<bool(int version)> freshAt;
    std::function<IPartyAuthorityV15*()> openV15;
    std::function<int64_t()> schemaVersion;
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

// v14 claimed tickets at the finalize_by bounds (migration M: finalize_by = claimed + 30000, saturating at INT64_MAX).
inline const int64_t kClaimBounds[4] = { INT64_MAX - 30000, INT64_MAX - 29999, INT64_MAX - 1, INT64_MAX };
inline int64_t ExpectedFinalizeBy(int64_t claimed) { return claimed > INT64_MAX - 30000 ? INT64_MAX : claimed + 30000; }
// character 1 must exist; blob literal syntax from the hooks
inline std::string V14ClaimedTicketsSql(const Hooks& h)
{
    std::string sql;
    for (int i = 0; i < 4; ++i)
        sql += "INSERT INTO transfer_tickets(transfer_id, character_id, account_id, op_id, fingerprint, source_node, source_boot,"
               " source_epoch, dest_world, dest_map, dest_region, result_data_version, ticket_hash, issued_db_ms, expires_db_ms,"
               " state, claim_attempt, claim_node, claim_boot, claim_epoch, claimed_db_ms) VALUES(" + Hex16(h, 900 + i) +
               ", 1, 1, " + std::to_string(i + 1) + ", 0, 1, 1, 1, 0, 0, 0, 0, " + Hex32(h, 900 + i) + ", 1, 2, 1, " +
               Hex16(h, 50 + i) + ", 2, 2, 2, " + std::to_string(kClaimBounds[i]) + ");";
    return sql;
}

// Populated v14 party authority state (both backends): two parties, a pending invite, a session + receipt, counters
// with high-bit u64 patterns, presences of a member / a non-member, members without presence. Characters 1..5 and
// account 1 must exist.
inline std::string V14PopulatedSql()
{
    const std::string hi = std::to_string(INT64_MIN), hi5 = std::to_string(INT64_MIN + 5);
    return "INSERT INTO party_auth_parties(party_id, generation) VALUES(5, -1), (6, " + hi5 + ");"
           "INSERT INTO party_auth_members(party_id, character_id, epoch, pos) VALUES(5, 1, " + hi + ", 0), (5, 2, -1, 1),"
           " (6, 5, 9, 0), (6, 4, 10, 1);"
           "INSERT INTO party_auth_invites(target_id, invite_id, inviter_id, party_id, expires_ms) VALUES(3, -2, 1, 5, 123456);"
           "INSERT INTO party_auth_presence(character_id, node, boot, session_gen) VALUES(1, 4294967295, " + hi + ", -1),"
           " (3, 7, 7, 7), (5, 1, 1, " + hi5 + ");"
           "INSERT INTO party_auth_sessions(actor_id, session_gen, high_water) VALUES(1, -1, 9);"
           "INSERT INTO party_auth_requests(actor_id, session_gen, request_id, op, target, invite_id, expected_gen, result,"
           " party_id, generation, out_invite_id, epoch, dropped) VALUES(1, -1, 5, 0, 0, 0, 0, 0, 5, -1, 0, 0, '');"
           "UPDATE party_auth_counters SET next_party_id = 7, next_invite_id = -1, next_epoch = " + hi5 + ";";
}
// Every table of the party authority + ticket state, for "unchanged" (failure rollback) comparisons.
inline const char* const kPaTables[] = { "party_auth_counters", "party_auth_parties", "party_auth_members", "party_auth_invites",
                                         "party_auth_presence", "party_auth_sessions", "party_auth_requests", "transfer_tickets",
                                         "character_leases" };
// Post-migration oracle; q = scalar query on the migrated database. Returns the migration clock M.
inline int64_t CheckMigratedPopulated(const std::function<int64_t(const std::string&)>& q)
{
    CHECK(q("SELECT COUNT(*) FROM party_auth_parties") == 2);
    CHECK(q("SELECT generation FROM party_auth_parties WHERE party_id = 5") == -1);
    CHECK(q("SELECT generation FROM party_auth_parties WHERE party_id = 6") == INT64_MIN + 5);
    CHECK(q("SELECT COUNT(*) FROM party_auth_parties WHERE pending_election = 1") == 2);
    CHECK(q("SELECT epoch FROM party_auth_members WHERE character_id = 1") == INT64_MIN);
    CHECK(q("SELECT pos FROM party_auth_members WHERE character_id = 4") == 1);
    CHECK(q("SELECT invite_id FROM party_auth_invites WHERE target_id = 3") == -2);
    CHECK(q("SELECT next_invite_id FROM party_auth_counters") == -1);
    CHECK(q("SELECT next_epoch FROM party_auth_counters") == INT64_MIN + 5);
    CHECK(q("SELECT next_party_id FROM party_auth_counters") == 7);
    CHECK(q("SELECT COUNT(*) FROM party_auth_sessions") == 0);  // dedupe retired (re-keyed by presence_seq)
    CHECK(q("SELECT COUNT(*) FROM party_auth_requests") == 0);
    for (int c : { 1, 2, 4, 5 }) CHECK(q("SELECT state FROM party_auth_presence WHERE character_id = " + std::to_string(c)) == 3);
    CHECK(q("SELECT presence_seq FROM party_auth_presence WHERE character_id = 1") == -1);
    CHECK(q("SELECT presence_seq FROM party_auth_presence WHERE character_id = 5") == INT64_MIN + 5);
    CHECK(q("SELECT presence_seq FROM party_auth_presence WHERE character_id = 2") == 1);  // member without presence
    CHECK(q("SELECT state FROM party_auth_presence WHERE character_id = 3") == 0);          // non-member: tombstone
    CHECK(q("SELECT presence_seq FROM party_auth_presence WHERE character_id = 3") == 7);
    CHECK(q("SELECT node + boot + lease_epoch FROM party_auth_presence WHERE character_id = 1") == 0);
    // one durable migration origin for every member
    CHECK(q("SELECT COUNT(DISTINCT offline_since_db_ms) FROM party_auth_presence WHERE state = 3") == 1);
    const int64_t M = q("SELECT MIN(offline_since_db_ms) FROM party_auth_presence WHERE state = 3");
    CHECK(M > 0);
    return M;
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
    Pair(const Hooks& hk, uint64_t seed, int64_t graceMs = kDefaultGraceMs, LeaderGraceMutant mutant = LeaderGraceMutant::None)
        : h(hk), mrng(seed), drng(seed), m(mc, me, ModelConfig{ Config{}, graceMs, kDefaultLeaseTtlMs, mutant })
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
    // Adopts an already opened store (e.g. a migrated database) and starts the model from `pre` at clock `now`.
    Pair(const Hooks& hk, IPartyAuthorityV15* store, const State& pre, int64_t now, uint64_t seed = 77)
        : h(hk), mrng(seed), drng(seed), m(mc, me, ModelConfig{ Config{}, kDefaultGraceMs, kDefaultLeaseTtlMs })
    {
        me.rng = &mrng;
        de.rng = &drng;
        mc.now = now;
        m.MutableStateForTest() = pre;
        d = store;
        d->SetElectionEntropy(&de);
        d->SetClockForTestsV15([this] { return mc.now; });
    }
    void Use() { if (h.select) h.select(d); }
    void Env() { Use(); CHECK(SyncEnv(h, m.GetState())); }
    bool Same(const char* what)
    {
        State ds;
        if (!d->SnapshotV15ForTest(ds)) { CHECK(!"snapshot"); return false; }
        State ms = m.GetState();
        ds.nextTicketId = ms.nextTicketId;
        const char* diff = StateDiff(ms, ds);
        if (diff) {
            if (++mismatches <= 5) {
                std::printf("  state mismatch after %s: %s\n", what, diff);
                auto dumpParties = [](const char* side, const State& st) {
                    for (auto& kv : st.parties) {
                        std::printf("    %s party %lld gen %llu pending %d members", side, (long long)kv.first,
                                    (unsigned long long)kv.second.party.generation, int(kv.second.pendingElection));
                        for (const Member& mm : kv.second.party.members)
                            std::printf(" %lld/e%llu", (long long)mm.id, (unsigned long long)mm.epoch);
                        std::printf("\n");
                    }
                };
                if (std::string(diff) == "parties") { dumpParties("model", ms); dumpParties("dal", ds); }
            }
            CHECK(diff == nullptr);
            return false;
        }
        return true;
    }
    template <class V> static bool SameValue(const V& a, const V& b) { return a == b; }
    // Sweep EXTENSION CONTRACT (DOCUMENTED DIVERGENCE, not whole-model parity): the DAL scans only ACTIONABLE
    // candidates with a keyset cursor; the frozen model scans every Offline/Unbound row from the lowest id and counts
    // the unexpired ones as examined + skipped. Every differential world here has <= 7 characters, so both candidate
    // sets fit one 64-row window and every binding either side sweeps is in both; after each sweep the full state
    // is compared exactly (Same), every effect counter must match, and examined - skipped (the rows that did work)
    // must be equal. All adversarial sweep cases of the suite still run through this comparison.
    static bool SameValue(const SweepReport& a, const SweepReport& b)
    {
        return a.result == b.result && a.markedOffline == b.markedOffline && a.left == b.left && a.tombstoned == b.tombstoned &&
               a.integrity == b.integrity && a.exhausted == b.exhausted && a.examined - a.skipped == b.examined - b.skipped &&
               b.examined <= a.examined;
    }
    template <class X, class Y> bool Eq(const char* what, const X& a, const Y& b)
    {
        const bool okA = a.status == Status::Ok, okB = b.status == mmo::store::StoreStatus::Ok;
        const bool ok = okA == okB && (!okA || SameValue(a.value, b.value));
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
    void Renew(CharId c) { CHECK(m.RenewLease(c, s[c].map, s[c].epoch) == EnvResult::Ok); Env(); }
    // party: c[0] leader, the others invited + accepted (both sides)
    void MakeParty(const std::vector<CharId>& v)
    {
        auto au = Au(v[0]);
        Mut("Create", [&] { return m.Create(au, 0); }, [&] { return d->Create(au, 0); });
        for (std::size_t i = 1; i < v.size(); ++i) {
            au = Au(v[0]);
            const uint64_t g = G(v[0]);
            auto iv = m.Invite(au, g, v[i]);
            auto dv = d->Invite(au, g, v[i]);
            Eq("Invite", iv, dv);
            au = Au(v[i]);
            Mut("Accept", [&] { return m.Accept(au, 0, iv.value.inviteId); }, [&] { return d->Accept(au, 0, iv.value.inviteId); });
        }
        Same("MakeParty");
    }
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
        // R-39 Phase 0: neither the sweep (marks 1 offline) nor the reconnect within grace touches the party
        CHECK(g1 == g0);
        p.Same("G1");
    }
    // (b) R-39 Phase 0: a leader whose binding died and who reconnects within grace never lost the lead, so its
    // invites stay valid (the old rule re-elected 1 and dropped them). Invite drops on a real leader change are
    // covered by party_authority_v15_leader_grace_cases.h (LG-05/LG-06).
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
        CHECK(p.m.InviteFor(3) != nullptr && p.m.Leader(p.m.PartyOf(1)) == 1);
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



// FR winner expiry: the election winner's lease expires between now_d and now_f (the plan hook sets now_d = X-1
// at every attempt, the pre-final-check hook sets now_f = X). Every attempt restarts; after 3 attempts: Io, no write.
inline void FrWinnerExpiry(const Hooks& h)
{
    Pair p(h, 21);
    CHECK(p.Login(1, A) && p.Login(2, A) && p.Login(3, B));
    p.MakeParty({ 1, 2, 3 });
    const int64_t X = p.m.LeaseOf(2)->expiresDbMs;
    CHECK(X == p.m.LeaseOf(3)->expiresDbMs);
    p.mc.now = X - 15000;
    p.Renew(1);  // the actor stays live past X
    State before;
    CHECK(p.d->SnapshotV15ForTest(before));
    int64_t* clk = &p.mc.now;
    int plans = 0, finals = 0;
    p.d->SetPlanHookForTests([clk, X, &plans](int) { *clk = X - 1; ++plans; });
    p.d->SetPreFinalCheckHookForTests([clk, X, &finals] { *clk = X; ++finals; });
    auto au = p.Au(1);
    auto r = p.d->ReleasePresenceAndLease(au, ReleaseMode::Leave);  // R-39 Phase 0: only a Leave elects here
    p.d->SetPlanHookForTests({});
    p.d->SetPreFinalCheckHookForTests({});
    CHECK(r.status == mmo::store::StoreStatus::Io);
    CHECK(p.d->LastAttemptsForTest() == 3 && plans == 3 && finals == 3);
    State after;
    CHECK(p.d->SnapshotV15ForTest(after) && StateDiff(before, after) == nullptr);
}

// The authority decisions at a fixed time: membership, presence, leader / pending, and a grant decision per pair.
struct Decisions {
    std::map<CharId, PartyId> memberOf;
    std::map<CharId, PresenceRow> presence;
    std::map<PartyId, std::pair<CharId, bool>> lead;
    std::vector<int> grants;
    bool operator==(const Decisions& o) const
    {
        return memberOf == o.memberOf && presence == o.presence && lead == o.lead && grants == o.grants;
    }
};
inline Decisions Decide(Pair& p, CharId n)
{
    Decisions d;
    State st;
    CHECK(p.d->SnapshotV15ForTest(st));
    d.memberOf = st.memberOf;
    d.presence = st.presence;
    for (auto& kv : st.parties) d.lead[kv.first] = { kv.second.party.members.front().id, kv.second.pendingElection };
    for (CharId a = 1; a <= n; ++a)
        for (CharId b = 1; b <= n; ++b)
            if (a != b) {
                auto g = p.d->AuthorizeGrant(S, a, b);
                d.grants.push_back(g.status == mmo::store::StoreStatus::Ok ? int(g.value.result) : -1);
            }
    return d;
}

// G1 equivalence: a sweep before the evaluation time changes nothing a later evaluation decides (generation excluded).
inline void G1Equivalence(const Hooks& h)
{
    int compared = 0;
    // (a) plain offline grace: 3 crashes (never renewed); evaluation before and after the grace deadline
    for (int64_t evalAfter : { int64_t(100000), int64_t(400000) }) {
        Pair a(h, 31), b(h, 31);
        int64_t X = 0;
        for (Pair* p : { &a, &b }) {
            CHECK(p->Login(1, A) && p->Login(2, A) && p->Login(3, B));
            p->MakeParty({ 1, 2, 3 });
            X = p->m.LeaseOf(3)->expiresDbMs;
        }
        for (Pair* p : { &a, &b })
            for (int64_t t = 20000; t <= X + evalAfter; t += 20000) { p->mc.now = t; p->Renew(1); p->Renew(2); }
        a.mc.now = X + evalAfter / 2;
        a.Mut("G1 early sweep", [&] { return a.m.SweepExpiredBindings(B, 64); }, [&] { return a.d->SweepExpiredBindings(B, 64); });
        for (Pair* p : { &a, &b }) {
            p->mc.now = X + evalAfter;
            p->Renew(1); p->Renew(2);
            uint64_t e = 0;
            CHECK(p->m.AcquireLease(3, B, &e) == EnvResult::Ok);
            p->Env();
            const PresenceClaim pc{ B, 3, e, 500 };
            auto rm = p->m.FinalizeLoginPresence(pc);
            auto rd = p->d->FinalizeLoginPresence(pc);
            p->Eq("G1 finalize", rm, rd);
            p->Same("G1 finalize");
        }
        CHECK(Decide(a, 3) == Decide(b, 3));
        ++compared;
    }
    // (b) msg-085 transfer variants: in-flight ticket expiring at 60 s; sweep at 200 s (before the deadline) or not
    for (int64_t evalAt : { int64_t(300000), int64_t(600000) }) {
        Pair a(h, 32), b(h, 32);
        for (Pair* p : { &a, &b }) {
            p->mc.now = 0;
            CHECK(p->Login(1, A) && p->Login(2, A));
            p->MakeParty({ 1, 2 });
            uint64_t tk = 0;
            CHECK(p->m.TransferIn(2, A, p->s[2].epoch, 60000, &tk) == EnvResult::Ok);
            p->Env();
            for (int64_t t = 20000; t <= evalAt; t += 20000) { p->mc.now = t; p->Renew(1); }
        }
        a.mc.now = 200000;
        a.Mut("085 sweep", [&] { return a.m.SweepExpiredBindings(A, 64); }, [&] { return a.d->SweepExpiredBindings(A, 64); });
        for (Pair* p : { &a, &b }) {
            p->mc.now = evalAt;
            p->Renew(1);
            uint64_t e = 0;
            CHECK(p->m.AcquireLease(2, B, &e) == EnvResult::Ok);
            p->Env();
            const PresenceClaim pc{ B, 2, e, 9 };
            auto rm = p->m.FinalizeLoginPresence(pc);
            auto rd = p->d->FinalizeLoginPresence(pc);
            p->Eq("085 finalize", rm, rd);
        }
        CHECK(Decide(a, 2) == Decide(b, 2));
        ++compared;
    }
    // (c) leader crash: a sweep marks 1 offline early, or 1's reconnect unbinds later; both keep 1 as leader
    {
        Pair a(h, 33), b(h, 33);
        for (Pair* p : { &a, &b }) {
            CHECK(p->Login(1, A) && p->Login(2, A) && p->Login(3, B));
            p->MakeParty({ 1, 2, 3 });
        }
        const int64_t X = a.m.LeaseOf(1)->expiresDbMs;
        for (Pair* p : { &a, &b })
            for (int64_t t = 20000; t <= X + 100000; t += 20000) { p->mc.now = t; p->Renew(2); p->Renew(3); }
        a.mc.now = X + 50000;
        a.Mut("elect sweep", [&] { return a.m.SweepExpiredBindings(A, 64); }, [&] { return a.d->SweepExpiredBindings(A, 64); });
        for (Pair* p : { &a, &b }) {
            p->mc.now = X + 100000;
            p->Renew(2); p->Renew(3);
            uint64_t e = 0;
            CHECK(p->m.AcquireLease(1, A, &e) == EnvResult::Ok);
            p->Env();
            const PresenceClaim pc{ A, 1, e, 700 };
            auto rm = p->m.FinalizeLoginPresence(pc);
            auto rd = p->d->FinalizeLoginPresence(pc);
            p->Eq("elect finalize", rm, rd);
        }
        const Decisions da = Decide(a, 3), db = Decide(b, 3);
        CHECK(da == db);
        // R-39 Phase 0: the crashed leader kept the lead through the sweep and the reconnect within grace
        CHECK(!da.lead.empty() && da.lead.begin()->second.first == 1 && !da.lead.begin()->second.second);
        ++compared;
    }
    std::printf("  G1 equivalence: %d scenario pairs compared\n", compared);
}

// Silent zero-row faults on every new v15 write: Io and no state change.
inline void SilentZero(const Hooks& h)
{
    if (!h.silentWrite) return;
    struct Case { const char* table; const char* ev; int op; const char* what; };
    const Case cases[] = {
        { "party_auth_presence", "UPDATE", 0, "presence state 2 / offline_since (Release Offline)" },
        { "party_auth_presence", "UPDATE", 1, "presence logout_intent (RecordLogoutIntent)" },
        { "party_auth_presence", "UPDATE", 2, "presence rebind (FinalizeLogin)" },
        { "character_leases", "UPDATE", 0, "W1 marker (Release revoke)" },
        { "character_leases", "UPDATE", 2, "W2 marker (FinalizeLogin)" },
        { "transfer_tickets", "UPDATE", 3, "ticket finalize (FinalizeTransfer, finalize_by window)" },
        { "party_auth_parties", "UPDATE", 4, "pending_election (leader Leave release, nobody eligible)" },
        { "party_auth_requests", "INSERT", 5, "v15 dedupe row (presence_seq key)" },
        { "party_auth_sessions", "INSERT", 5, "v15 dedupe high-water (presence_seq key)" },
    };
    int n = 0;
    for (const Case& c : cases) {
        Pair p(h, 41);
        CHECK(p.Login(1, A) && p.Login(2, A));
        if (c.op != 5) p.MakeParty({ 1, 2 });
        uint64_t e = 0, tk = 0, ce = 0;
        if (c.op == 2) { p.mc.now += 60000; CHECK(p.m.AcquireLease(2, A, &e) == EnvResult::Ok); p.Env(); }
        if (c.op == 3) {
            CHECK(p.m.TransferIn(2, A, p.s[2].epoch, 60000, &tk) == EnvResult::Ok);
            CHECK(p.m.ClaimTicket(tk, 5, B, &ce) == EnvResult::Ok);
            p.Env();
        }
        if (c.op == 4) { p.mc.now += 20000; p.Renew(1); p.mc.now += 11001; }  // 2's lease expired: nobody else eligible
        State before;
        CHECK(p.d->SnapshotV15ForTest(before));
        const int64_t hits0 = h.faultHits ? h.faultHits() : 0;
        CHECK(h.silentWrite(c.table, c.ev, true));
        mmo::store::StoreStatus st = mmo::store::StoreStatus::Ok;
        switch (c.op) {
        case 0: { auto au = p.Au(2); st = p.d->ReleasePresenceAndLease(au, ReleaseMode::Offline).status; break; }
        case 1: { auto au = p.Au(2); st = p.d->RecordLogoutIntent(au).status; break; }
        case 2: st = p.d->FinalizeLoginPresence({ A, 2, e, 900 }).status; break;
        case 3: st = p.d->FinalizeTransferWithPresence(B, mmo::store::detail::FixtureId(tk), mmo::store::detail::FixtureId(5),
                                                       TransferFence{ 2, B, ce }, 901).status; break;
        case 4: { auto au = p.Au(1); st = p.d->ReleasePresenceAndLease(au, ReleaseMode::Leave).status; break; }
        case 5: { auto au = p.Au(1); st = p.d->Create(au, 0).status; break; }
        }
        CHECK(h.silentWrite(c.table, c.ev, false));
        State after;
        CHECK(p.d->SnapshotV15ForTest(after));
        const int64_t hits = h.faultHits ? h.faultHits() - hits0 : -1;
        const bool ok = st == mmo::store::StoreStatus::Io && StateDiff(before, after) == nullptr && hits > 0;
        std::printf("  silent zero-row %-62s fault hit %lld time(s): %s\n", c.what, (long long)hits, ok ? "Io, unchanged" : "NOT DETECTED");
        CHECK(ok);
        ++n;
    }
    std::printf("  silent zero-row faults: %d cases\n", n);
}

// SQL-01 silent-row cardinality audit (proposal sql01-silent-row-audit.md): every remaining row of the audit table
// forced to a wrong row count THROUGH THE v15 ENTRY POINTS, with a trigger hit counter and the FULL v15 state
// (leases, tickets, markers, presence, counters, parties/members, invites, sessions, receipts) compared before/after.
// A fault case: Io, state unchanged and equal to the (not advanced) model, the trigger fired; then the fault is
// removed and the SAME request retries Ok against the model and (mutations) replays. A control case: the trigger
// matches no row -> Ok against the model, 0 hits.
//
// Case IDs (audit row -> case):
//   SQL01-Q01  row 11 INSERT event: SavePresenceV15 on the first finalize of a new character (also row 10 presence
//              INSERT on the v15 path)
//   SQL01-Q02  row 14: DeleteRequest eviction of the oldest receipt by the 65th request of one session
//   SQL01-P01  row 7 partial: member DELETE 1 of 3 rows skipped (Kick); P01C control (no row matches) -> Ok
//   SQL01-P02  row 15 partial: receipt retention DELETE 1 of 2 rows skipped (3rd login); P02C control -> Ok
//   SQL01-P03  row 16 partial: session retention DELETE 1 of 2 rows skipped (3rd login); P03C control -> Ok
//   SQL01-V01  row 1 counters UPDATE (Create)          SQL01-V02 row 2 party INSERT (Create)
//   SQL01-V03  row 5 party DELETE (last member Leave)  SQL01-V04 row 6 member INSERT (Create)
//   SQL01-V05  row 7 member DELETE, 0 of 2 (Kick)      SQL01-V06 row 8 invite INSERT (Invite)
//   SQL01-V07  row 9 invite DELETE (Decline)           SQL01-V08 row 12 session UPDATE (2nd request of a session)
//   SQL01-V09  row 15 receipt retention, 0 of n        SQL01-V10 row 16 session retention, 0 of n
//   (presence INSERT on the v15 path = SQL01-Q01)
//   SQL01-X17  row 17 SetGeneration: EXCLUDED, test-only helper (only caller SetGenerationForTest), no product path.
//   SQL01-NA22 row 22 RevokeBoot world_regions UPDATE and SQL01-NA23 row 23 region_ready_proof DELETE: NOT APPLICABLE,
//              idempotent set-based cleanup where 0..n rows is legitimate (no cardinality to check); not a v15 write.
namespace sql01 {
enum Kind { kCreate, kInvite, kAccept, kDecline, kLeave, kKick, kFinalize };
inline int64_t h_count(Pair& p, const std::string& sql) { p.Use(); return p.h.scalar(sql); }
struct Ctx { MutationAuth au{}; uint64_t g = 0, arg = 0; PresenceClaim pc{}; };

inline mmo::store::StoreStatus Dal(Pair& p, int k, const Ctx& c)
{
    switch (k) {
    case kCreate: return p.d->Create(c.au, c.g).status;
    case kInvite: return p.d->Invite(c.au, c.g, CharId(c.arg)).status;
    case kAccept: return p.d->Accept(c.au, c.g, c.arg).status;
    case kDecline: return p.d->Decline(c.au, c.g, c.arg).status;
    case kLeave: return p.d->Leave(c.au, c.g).status;
    case kKick: return p.d->Kick(c.au, c.g, CharId(c.arg)).status;
    default: return p.d->FinalizeLoginPresence(c.pc).status;
    }
}
// model + DAL, result and full state compared; returns the DAL status
inline mmo::store::StoreStatus Both(Pair& p, int k, const Ctx& c, const char* what)
{
    mmo::store::StoreStatus st = mmo::store::StoreStatus::Io;
    auto run = [&](auto&& fm, auto&& fd) { auto a = fm(); auto b = fd(); p.Eq(what, a, b); p.Same(what); st = b.status; };
    switch (k) {
    case kCreate: run([&] { return p.m.Create(c.au, c.g); }, [&] { return p.d->Create(c.au, c.g); }); break;
    case kInvite: run([&] { return p.m.Invite(c.au, c.g, CharId(c.arg)); }, [&] { return p.d->Invite(c.au, c.g, CharId(c.arg)); }); break;
    case kAccept: run([&] { return p.m.Accept(c.au, c.g, c.arg); }, [&] { return p.d->Accept(c.au, c.g, c.arg); }); break;
    case kDecline: run([&] { return p.m.Decline(c.au, c.g, c.arg); }, [&] { return p.d->Decline(c.au, c.g, c.arg); }); break;
    case kLeave: run([&] { return p.m.Leave(c.au, c.g); }, [&] { return p.d->Leave(c.au, c.g); }); break;
    case kKick: run([&] { return p.m.Kick(c.au, c.g, CharId(c.arg)); }, [&] { return p.d->Kick(c.au, c.g, CharId(c.arg)); }); break;
    default: run([&] { return p.m.FinalizeLoginPresence(c.pc); }, [&] { return p.d->FinalizeLoginPresence(c.pc); }); break;
    }
    return st;
}

enum Setup { sNewChar, sEvict, sParty3, sParty2, sRelogin, sReloginExtraSession, sCreate, sLeave1, sInvite, sDecline };
inline int SetUp(Pair& p, int s, Ctx& c)
{
    const mmo::store::StoreStatus Ok = mmo::store::StoreStatus::Ok;
    switch (s) {
    case sNewChar: {
        CHECK(p.Login(1, A));
        p.m.AddCharacter(3);
        uint64_t e = 0;
        CHECK(p.m.AcquireLease(3, A, &e) == EnvResult::Ok);
        p.Env();
        c.pc = PresenceClaim{ A, 3, e, ++p.sgc };
        return kFinalize;
    }
    case sEvict: {  // 64 receipts in one session; the 65th request evicts the oldest (request_id 1)
        CHECK(p.Login(1, A));
        for (int i = 0; i < 64; ++i) {
            Ctx d; d.au = p.Au(1); d.arg = 999;
            CHECK(Both(p, kDecline, d, "fill decline") == Ok);
        }
        CHECK(h_count(p, "SELECT COUNT(*) FROM party_auth_requests WHERE actor_id = 1") == 64);
        c.au = p.Au(1); c.arg = 999;
        return kDecline;
    }
    case sParty3: case sParty2: {
        const bool three = s == sParty3;
        CHECK(p.Login(1, A) && p.Login(2, A));
        if (three) CHECK(p.Login(3, A));
        p.MakeParty(three ? std::vector<CharId>{ 1, 2, 3 } : std::vector<CharId>{ 1, 2 });
        c.au = p.Au(1); c.g = p.G(1); c.arg = three ? 3 : 2;
        return kKick;
    }
    case sRelogin: case sReloginExtraSession: {  // seq 1 holds 2 receipts + 1 session; the 3rd login retains {3, 2}
        CHECK(p.Login(1, A));
        Ctx d; d.au = p.Au(1);
        CHECK(Both(p, kCreate, d, "seq1 create") == Ok);
        d.au = p.Au(1); d.g = p.G(1);
        CHECK(Both(p, kLeave, d, "seq1 leave") == Ok);
        p.mc.now += 60000;
        CHECK(p.Login(1, A));
        p.mc.now += 60000;
        if (s == sReloginExtraSession) {  // a second obsolete session row (both sides)
            p.Use();
            CHECK(p.h.exec("INSERT INTO party_auth_sessions(actor_id, presence_seq, high_water) VALUES(1, 1000, 5)"));
            p.m.MutableStateForTest().dedupe[1][1000].highWater = 5;
            CHECK(p.Same("inject obsolete session"));
        }
        uint64_t e = 0;
        CHECK(p.m.AcquireLease(1, A, &e) == EnvResult::Ok);
        p.Env();
        c.pc = PresenceClaim{ A, 1, e, ++p.sgc };
        return kFinalize;
    }
    case sCreate: CHECK(p.Login(1, A)); c.au = p.Au(1); return kCreate;
    case sLeave1: {
        CHECK(p.Login(1, A));
        Ctx d; d.au = p.Au(1);
        CHECK(Both(p, kCreate, d, "create") == Ok);
        c.au = p.Au(1); c.g = p.G(1);
        return kLeave;
    }
    case sInvite: case sDecline: {
        CHECK(p.Login(1, A) && p.Login(2, A));
        Ctx d; d.au = p.Au(1);
        CHECK(Both(p, kCreate, d, "create") == Ok);
        c.au = p.Au(1); c.g = p.G(1); c.arg = 2;
        if (s == sInvite) return kInvite;
        auto iv = p.m.Invite(c.au, c.g, 2);
        auto dv = p.d->Invite(c.au, c.g, 2);
        p.Eq("invite", iv, dv);
        CHECK(p.Same("invite") && iv.status == Status::Ok && iv.value.inviteId != 0);
        c.au = p.Au(2); c.g = 0; c.arg = iv.value.inviteId;
        return kDecline;
    }
    }
    return -1;
}
}  // namespace sql01

inline void SilentRows(const Hooks& h)
{
    if (!h.silentWhere) return;
    using namespace sql01;
    const mmo::store::StoreStatus Ok = mmo::store::StoreStatus::Ok, Io = mmo::store::StoreStatus::Io;
    // hits: exact expected trigger firings (-1 = at least one). rows: SQL counting the rows the faulted statement
    // targets (partial cases: proves 0 < hits < n).
    struct Case { const char* id; const char* table; const char* ev; const char* when; int setup; bool control; int64_t hits;
                  const char* rows; const char* what; };
    const char* kParty = "SELECT COUNT(*) FROM party_auth_members WHERE party_id = (SELECT party_id FROM party_auth_members WHERE character_id = 1)";
    const char* kReq = "SELECT COUNT(*) FROM party_auth_requests WHERE actor_id = 1 AND presence_seq NOT IN (2, 3)";
    const char* kSes = "SELECT COUNT(*) FROM party_auth_sessions WHERE actor_id = 1 AND presence_seq NOT IN (2, 3)";
    const Case cases[] = {
        { "SQL01-Q01", "party_auth_presence", "INSERT", "", sNewChar, false, 1, nullptr, "presence INSERT, first finalize of a new character" },
        { "SQL01-Q02", "party_auth_requests", "DELETE", "", sEvict, false, 1, nullptr, "receipt eviction DELETE by the 65th request" },
        { "SQL01-P01", "party_auth_members", "DELETE", "OLD.character_id = 2", sParty3, false, 1, kParty, "member DELETE partial (Kick)" },
        { "SQL01-P01C", "party_auth_members", "DELETE", "OLD.character_id = 99", sParty3, true, 0, kParty, "member DELETE control" },
        { "SQL01-P02", "party_auth_requests", "DELETE", "OLD.request_id = 1", sRelogin, false, 1, kReq, "receipt retention DELETE partial" },
        { "SQL01-P02C", "party_auth_requests", "DELETE", "OLD.request_id = 99", sRelogin, true, 0, kReq, "receipt retention DELETE control" },
        { "SQL01-P03", "party_auth_sessions", "DELETE", "OLD.presence_seq = 1000", sReloginExtraSession, false, 1, kSes, "session retention DELETE partial" },
        { "SQL01-P03C", "party_auth_sessions", "DELETE", "OLD.presence_seq = 99", sReloginExtraSession, true, 0, kSes, "session retention DELETE control" },
        { "SQL01-V01", "party_auth_counters", "UPDATE", "", sCreate, false, -1, nullptr, "counters UPDATE (Create)" },
        { "SQL01-V02", "party_auth_parties", "INSERT", "", sCreate, false, 1, nullptr, "party INSERT (Create)" },
        { "SQL01-V03", "party_auth_parties", "DELETE", "", sLeave1, false, 1, nullptr, "party DELETE (last member Leave)" },
        { "SQL01-V04", "party_auth_members", "INSERT", "", sCreate, false, 1, nullptr, "member INSERT (Create)" },
        { "SQL01-V05", "party_auth_members", "DELETE", "", sParty2, false, 2, kParty, "member DELETE 0 of 2 (Kick)" },
        { "SQL01-V06", "party_auth_invites", "INSERT", "", sInvite, false, 1, nullptr, "invite INSERT (Invite)" },
        { "SQL01-V07", "party_auth_invites", "DELETE", "", sDecline, false, 1, nullptr, "invite DELETE (Decline)" },
        { "SQL01-V08", "party_auth_sessions", "UPDATE", "", sLeave1, false, 1, nullptr, "session UPDATE (2nd request)" },
        { "SQL01-V09", "party_auth_requests", "DELETE", "", sRelogin, false, 2, kReq, "receipt retention DELETE 0 of 2" },
        { "SQL01-V10", "party_auth_sessions", "DELETE", "", sRelogin, false, 1, kSes, "session retention DELETE 0 of 1" },
    };
    int n = 0;
    for (const Case& cs : cases) {
        Pair p(h, 61);
        Ctx c;
        const int k = SetUp(p, cs.setup, c);
        const int64_t rows = cs.rows ? h_count(p, cs.rows) : -1;
        State before;
        CHECK(p.d->SnapshotV15ForTest(before) && p.Same("pre"));
        p.Use();
        const int64_t hits0 = h.faultHits();
        CHECK(h.silentWhere(cs.table, cs.ev, cs.when, true));
        bool ok;
        int64_t hits;
        if (cs.control) {
            const mmo::store::StoreStatus st = Both(p, k, c, cs.id);  // vs the model
            p.Use();
            hits = h.faultHits() - hits0;
            CHECK(h.silentWhere(cs.table, cs.ev, cs.when, false));
            ok = st == Ok && hits == 0 && rows >= 2 && p.mismatches == 0;
            std::printf("  %-10s %-52s %lld row(s), hits %lld: %s\n", cs.id, cs.what, (long long)rows, (long long)hits,
                        ok ? "Ok (control)" : "FAIL");
        } else {
            const mmo::store::StoreStatus st = Dal(p, k, c);
            p.Use();
            hits = h.faultHits() - hits0;
            CHECK(h.silentWhere(cs.table, cs.ev, cs.when, false));
            State after;
            CHECK(p.d->SnapshotV15ForTest(after));
            const bool same = StateDiff(before, after) == nullptr && p.Same("after fault");  // full rollback, model not advanced
            const bool hitOk = cs.hits < 0 ? hits > 0 : hits == cs.hits;
            const bool partOk = !cs.rows || (*cs.when ? hits > 0 && hits < rows : hits == rows);
            // the fault removed: the same request retries Ok and (mutations) replays, both against the model
            const bool retry = Both(p, k, c, cs.id) == Ok;
            const bool replay = k == kFinalize || Both(p, k, c, cs.id) == Ok;
            ok = st == Io && same && hitOk && partOk && retry && replay && p.mismatches == 0;
            std::printf("  %-10s %-52s %lld row(s), hits %lld: %s\n", cs.id, cs.what, (long long)rows, (long long)hits,
                        ok ? (k == kFinalize ? "Io, unchanged; retry Ok" : "Io, unchanged; retry Ok, replay Ok") : "NOT DETECTED");
        }
        CHECK(ok);
        ++n;
    }
    std::printf("  SQL-01 silent row cases: %d (X17 SetGeneration excluded: test-only; NA22/NA23 registry cleanup: not applicable)\n", n);
}

// Post-migration DDL grammar (reviewer M13/M14/M15), identical on both engines: every probe is one autocommit
// statement on a fresh v15 store; a rejected probe must fail, an accepted one must succeed.
inline void DdlGrammar(const Hooks& h)
{
    h.fresh();
    CHECK(h.exec("INSERT INTO accounts(id, username, password_hash) VALUES(77, 'ddl', 'x');"
                 "INSERT INTO characters(id, account_id, name, class_id) VALUES(71, 77, 'ddl1', 0), (72, 77, 'ddl2', 0)"));
    int probes = 0, wrong = 0;
    auto probe = [&](bool accept, const std::string& sql) {
        ++probes;
        const bool ok = h.exec(sql);
        if (ok != accept) { ++wrong; std::printf("  DDL probe expected %s: %s\n", accept ? "accept" : "reject", sql.c_str()); }
        if (ok) h.exec("DELETE FROM party_auth_presence WHERE character_id = 900; DELETE FROM party_auth_parties WHERE party_id = 900;"
                       " DELETE FROM character_leases WHERE character_id = 71; DELETE FROM transfer_tickets WHERE character_id = 71");
    };
    const std::string pres = "INSERT INTO party_auth_presence(character_id, state, node, boot, lease_epoch, session_gen,"
                             " presence_seq, offline_since_db_ms, logout_intent) VALUES(900, ";
    // M13 presence state grammar: one valid row per state, then one invalid field per state
    probe(true, pres + "0, 0, 0, 0, 1, 1, 0, 0)");
    probe(true, pres + "1, 1, 1, 1, 1, 1, 0, 1)");
    probe(true, pres + "2, 1, 1, 1, 1, 1, 5, 0)");
    probe(true, pres + "3, 0, 0, 0, 1, 1, 5, 0)");
    probe(true, pres + "3, 0, 0, 0, " + N(UINT64_MAX) + ", " + N((uint64_t(1) << 63) + 5) + ", 5, 0)");  // signed u64 bits
    probe(false, pres + "0, 1, 0, 0, 1, 1, 0, 0)");   // state 0 with a binding
    probe(false, pres + "0, 0, 0, 0, 1, 1, 5, 0)");   // state 0 with an origin
    probe(false, pres + "0, 0, 0, 0, 1, 1, 0, 1)");   // state 0 with intent
    probe(false, pres + "1, 0, 1, 1, 1, 1, 0, 0)");   // state 1 without node
    probe(false, pres + "1, 1, 1, 1, 1, 1, 5, 0)");   // state 1 with an origin
    probe(false, pres + "2, 1, 1, 1, 1, 1, 0, 0)");   // state 2 without origin
    probe(false, pres + "2, 1, 1, 1, 1, 1, 5, 1)");   // state 2 with intent
    probe(false, pres + "3, 1, 0, 0, 1, 1, 5, 0)");   // state 3 with a binding
    probe(false, pres + "3, 0, 0, 0, 1, 1, 0, 0)");   // state 3 without origin
    probe(false, pres + "4, 0, 0, 0, 1, 1, 0, 0)");   // state outside 0..3
    probe(false, pres + "-1, 0, 0, 0, 1, 1, 0, 0)");
    probe(false, pres + "0, 0, 0, 0, 0, 1, 0, 0)");   // SG 0
    probe(false, pres + "0, 0, 0, 0, 1, 0, 0, 0)");   // seq 0
    probe(false, pres + "1, 1, 1, 1, 1, 1, 0, 2)");   // intent outside 0/1
    // M14: pending_election only 0/1; lease party marker
    probe(true, "INSERT INTO party_auth_parties(party_id, generation, pending_election) VALUES(900, 1, 1)");
    probe(false, "INSERT INTO party_auth_parties(party_id, generation, pending_election) VALUES(900, 1, 2)");
    probe(false, "INSERT INTO party_auth_parties(party_id, generation, pending_election) VALUES(900, 1, -1)");
    const std::string lease = "INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms, party_epoch,"
                              " party_end_db_ms) VALUES(71, 1, 1, 1, 5, ";
    probe(true, lease + "0, 0)");
    probe(true, lease + "1, 7)");
    probe(false, lease + "1, -1)");   // negative marker end
    probe(false, lease + "0, 7)");    // end > 0 with party_epoch 0
    // M15: claimed (state 1) requires finalize_by <> 0; other states may keep 0
    const std::string tk = "INSERT INTO transfer_tickets(transfer_id, character_id, account_id, op_id, fingerprint, source_node,"
                           " source_boot, source_epoch, dest_world, dest_map, dest_region, result_data_version, ticket_hash,"
                           " issued_db_ms, expires_db_ms, state, claimed_db_ms, finalize_by_db_ms) VALUES(" + Hex16(h, 700) +
                           ", 71, 77, 1, 0, 1, 1, 1, 0, 0, 0, 0, " + Hex32(h, 700) + ", 1, 2, ";
    probe(false, tk + "1, 5, 0)");
    probe(true, tk + "1, 5, 30005)");
    probe(true, tk + "1, " + N(INT64_MAX) + ", " + N(INT64_MAX) + ")");
    for (int st : { 0, 2, 3 }) probe(true, tk + std::to_string(st) + ", 0, 0)");
    CHECK(probes == 32 && wrong == 0);
    std::printf("  DDL grammar (M13/M14/M15): %d probes, %d wrong\n", probes, wrong);
}

// Sweep extension contract (DAL only; the frozen model keeps its lowest-id frontier). Fixed DB clock, finite budget.
// Seeds 80 Unbound members, each the only member of its own pending party (a party holds at most 7). Rows 1..64 are
// one ms inside grace (origin = now - grace + 1), rows 65..80 exactly due (origin = now - grace). With the old
// unfiltered scan every call returned ids 1..64 (all Skip) and 65..80 were never reached.
inline void SeedSweepRows(const Hooks& h, int64_t now, int64_t grace, int expiredFrom)
{
    std::string chars = "INSERT INTO characters(id, account_id, name, class_id) VALUES";
    std::string sql = "INSERT INTO party_auth_parties(party_id, generation, pending_election) VALUES";
    std::string mem = "INSERT INTO party_auth_members(party_id, character_id, epoch, pos) VALUES";
    std::string pres = "INSERT INTO party_auth_presence(character_id, state, node, boot, lease_epoch, session_gen, presence_seq,"
                       " offline_since_db_ms, logout_intent) VALUES";
    for (int c = 1; c <= 80; ++c) {
        const std::string sep = c > 1 ? ", " : " ", id = std::to_string(c);
        chars += sep + "(" + id + ", 1, 'sw" + id + "', 0)";
        sql += sep + "(" + id + ", 1, 1)";
        mem += sep + "(" + id + ", " + id + ", " + id + ", 0)";
        pres += sep + "(" + id + ", 3, 0, 0, 0, 1, 1, " + std::to_string(c >= expiredFrom ? now - grace : now - grace + 1) + ", 0)";
    }
    h.exec("DELETE FROM party_auth_presence; DELETE FROM characters WHERE id <= 80");
    h.exec("INSERT INTO accounts(id, username, password_hash) VALUES(1, 'v15', 'x')");  // may exist already
    CHECK(h.exec(chars) && h.exec(sql) && h.exec(mem) && h.exec(pres) &&
          h.exec("UPDATE party_auth_counters SET next_party_id = 100, next_epoch = 100"));
}
inline void SweepStarvation(const Hooks& h)
{
    // (a) starvation at every grace configuration: 1, 300000, and the clamps of 0 (-> 1) and 10^9 (-> 300000)
    const int64_t raw[4] = { 1, 300000, 0, 1000000000 }, eff[4] = { 1, 300000, 1, 300000 };
    for (int g = 0; g < 4; ++g) {
        Pair p(h, 4242 + uint64_t(g));
        p.mc.now = 100000000;
        p.d->SetGraceMs(raw[g]);
        p.Use();
        SeedSweepRows(h, p.mc.now, eff[g], 65);
        int calls = 0;
        uint32_t left = 0, examinedFirst = 0;
        auto remainingQ = [&] { return h.scalar("SELECT COUNT(*) FROM party_auth_presence WHERE character_id > 64 AND state = 3"); };
        for (; calls < 10 && remainingQ() > 0; ++calls) {
            auto r = p.d->SweepExpiredBindings(A, 64);
            CHECK(r.status == mmo::store::StoreStatus::Ok);
            if (calls == 0) examinedFirst = r.value.examined;
            left += r.value.left;
        }
        const int64_t remaining = remainingQ();
        const int64_t untouched = h.scalar("SELECT COUNT(*) FROM party_auth_presence WHERE character_id <= 64 AND state = 3"
                                           " AND offline_since_db_ms = " + std::to_string(p.mc.now - eff[g] + 1));
        const int64_t members = h.scalar("SELECT COUNT(*) FROM party_auth_members WHERE character_id <= 64");
        const bool ok = remaining == 0 && calls <= 2 && left == 16 && untouched == 64 && members == 64 && examinedFirst == 16;
        std::printf("  sweep starvation grace %lld (effective %lld): %d bounded call(s), first examined %u, left %u, expired"
                    " remaining %lld, in-grace untouched %lld/64, kept members %lld/64 -> %s\n", (long long)raw[g],
                    (long long)eff[g], calls, examinedFirst, left, (long long)remaining, (long long)untouched,
                    (long long)members, ok ? "PASS" : "FAIL");
        CHECK(ok);
    }
    // (b) progress invariant: 80 actionable rows (all due), EVERY candidate transaction fails (Io: presence write
    // error), limit 64: ceil(80/64)+1 = 3 calls must examine every actionable row at least once (character lock
    // trace, level 2), the rows stay unchanged, and the cursor wraps.
    {
        Pair p(h, 4300);
        p.mc.now = 100000000;
        p.d->SetGraceMs(1000);
        p.Use();
        SeedSweepRows(h, p.mc.now, 1000, 1);
        std::set<int64_t> seen;
        p.d->SetLockTraceForTests([&](int lv, int64_t k, const std::string&) { if (lv == 2) seen.insert(k); });
        CHECK(h.failWrite("party_auth_presence", true));
        uint32_t examined = 0, skipped = 0;
        int64_t stillDuringFault = 0;
        auto* base = dynamic_cast<mmo::store::detail::PartyAuthorityStoreBase*>(p.d);
        CHECK(base != nullptr);
        const int64_t expectCursor[3] = { 64, 48, 32 };  // 1..64 | 65..80 + wrap 1..48 | 49..80 + wrap 1..32
        for (int call = 0; call < 3; ++call) {
            auto r = p.d->SweepExpiredBindings(A, 64);
            CHECK(r.status == mmo::store::StoreStatus::Ok);
            if (base) {
                if (base->SweepCursorAfter() != expectCursor[call] || base->SweepWrapped())
                    std::printf("  sweep cursor after call %d: %lld wrapped %d\n", call, (long long)base->SweepCursorAfter(), int(base->SweepWrapped()));
                CHECK(base->SweepCursorAfter() == expectCursor[call] && !base->SweepWrapped());
            }
            examined += r.value.examined;
            skipped += r.value.skipped + r.value.integrity;
        }
        stillDuringFault = h.scalar("SELECT COUNT(*) FROM party_auth_presence WHERE state = 3");
        CHECK(stillDuringFault == 80);
        CHECK(h.failWrite("party_auth_presence", false));
        p.d->SetLockTraceForTests(nullptr);
        // fault removed: the 80 due rows are swept; the pass that examines fewer than 64 resets (wrapped)
        int resetCalls = 0;
        for (int call = 0; call < 4 && h.scalar("SELECT COUNT(*) FROM party_auth_presence WHERE state = 3") > 0; ++call)
            p.d->SweepExpiredBindings(A, 64);
        auto rr = p.d->SweepExpiredBindings(A, 64);  // nothing left: examined 0 -> reset
        if (base && base->SweepWrapped() && base->SweepCursorAfter() == 0) ++resetCalls;
        CHECK(rr.value.examined == 0 && resetCalls == 1);
        int covered = 0;
        for (int c = 1; c <= 80; ++c) covered += seen.count(c) ? 1 : 0;
        const int64_t still = stillDuringFault;  // counted while the fault was active
        const bool ok = covered == 80 && examined == 3 * 64 && skipped == examined && still == 80;
        std::printf("  sweep progress invariant (all %u candidate tx Io): 3 calls examined %u, distinct rows covered %d/80,"
                    " rows unchanged %lld/80 -> %s\n", examined, examined, covered, (long long)still, ok ? "PASS" : "FAIL");
        CHECK(ok);
    }
    // (c) an expired Online binding (lease epoch 5 expired) with a transfer in flight is EXCLUDED while now < H(T)
    // (issued: H = expires_db_ms; claimed: H = finalize_by_db_ms; source node/boot/epoch = the binding). Controls:
    // equality now == H, an invalidated ticket, and a ticket of an unrelated old binding (source epoch 4) select it.
    struct TfCase { const char* what; int state; int64_t dh; int srcEpoch; bool excluded; };
    const TfCase tf[] = { { "issued, now < H", 0, 1, 5, true },       { "claimed, now < H", 1, 1, 5, true },
                          { "issued, now == H", 0, 0, 5, false },     { "claimed, now == H", 1, 0, 5, false },
                          { "invalidated (state 3)", 3, 1, 5, false }, { "old binding's ticket", 1, 1, 4, false } };
    int tfn = 0;
    for (const TfCase& t : tf) {
        Pair p(h, 4400 + uint64_t(tfn++));
        p.mc.now = 100000000;
        p.Use();
        h.exec("DELETE FROM party_auth_presence; DELETE FROM transfer_tickets; DELETE FROM character_leases WHERE character_id = 90;"
               " DELETE FROM characters WHERE id = 90");
        h.exec("INSERT INTO accounts(id, username, password_hash) VALUES(1, 'v15', 'x')");
        const int64_t H = p.mc.now + t.dh;
        // issued: expires = H, finalize_by 0; claimed: finalize_by = H (expires already passed); invalidated: both H
        const std::string exp = std::to_string(t.state == 1 ? p.mc.now - 5 : H);
        const std::string fin = std::to_string(t.state == 0 ? 0 : H);
        const std::string claim = t.state == 0 ? "NULL, 0, 0, 0, 0" : Hex16(h, 801) + ", 2, 21, 6, 1";
        CHECK(h.exec("INSERT INTO characters(id, account_id, name, class_id) VALUES(90, 1, 'tf90', 0)") &&
              h.exec("INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms, party_epoch,"
                     " party_end_db_ms) VALUES(90, 1, 11, 5, 1000, 5, 0)") &&
              h.exec("INSERT INTO party_auth_presence(character_id, state, node, boot, lease_epoch, session_gen, presence_seq,"
                     " offline_since_db_ms, logout_intent) VALUES(90, 1, 1, 11, 5, 1, 1, 0, 0)") &&
              h.exec("INSERT INTO transfer_tickets(transfer_id, character_id, account_id, op_id, fingerprint, source_node,"
                     " source_boot, source_epoch, dest_world, dest_map, dest_region, result_data_version, ticket_hash,"
                     " issued_db_ms, expires_db_ms, state, claim_attempt, claim_node, claim_boot, claim_epoch, claimed_db_ms,"
                     " finalize_by_db_ms) VALUES(" + Hex16(h, 800) + ", 90, 1, 1, 0, 1, 11, " + std::to_string(t.srcEpoch) +
                     ", 0, 0, 0, 0, " + Hex32(h, 800) + ", 1, " + exp + ", " + std::to_string(t.state) + ", " + claim + ", " + fin + ")"));
        auto r = p.d->SweepExpiredBindings(A, 64);
        const int64_t online = h.scalar("SELECT COUNT(*) FROM party_auth_presence WHERE character_id = 90 AND state = 1");
        const bool ok = r.status == mmo::store::StoreStatus::Ok && r.value.examined == (t.excluded ? 0u : 1u) &&
                        (!t.excluded || online == 1);
        std::printf("  sweep in-flight %-24s %s: examined %u, still online %lld -> %s\n", t.what,
                    t.excluded ? "(excluded)" : "(CONTROL, selected)", r.value.examined, (long long)online, ok ? "PASS" : "FAIL");
        CHECK(ok);
    }
}

inline void RunAll(const Hooks& h, int diffOps)
{
    SweepStarvation(h);
    DdlGrammar(h);
    GenerationAndInvites(h);
    Boundaries(h);
    FinalCheckExpiry(h);
    FrWinnerExpiry(h);
    G1Equivalence(h);
    C02AndMsg085(h);
    LockOrder(h);
    Faults(h);
    SilentZero(h);
    SilentRows(h);
    for (uint64_t seed : { 1ull, 2ull, 3ull }) Differential(h, seed, diffOps);
}
}  // namespace pa15
