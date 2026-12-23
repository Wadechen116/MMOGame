// Schema17 party award on PostgreSQL: explicit 16 -> 17 upgrade (UpgradePgParty17Explicit) + gating +
// PgWorldStore::CommitKillParty16 (n = 1..7, replay, stale member rollback, conflict, durable, caps, CHECKs, fresh
// clock before COMMIT). PG cases need MMO_PG_CONNINFO (conninfo WITHOUT password); unset -> NOT TESTED list, exit 77.
// Every case uses its own schema mmo_test_p17_<pid>_<n>_<tag>; only those schemas are dropped.
#include "CappedOpen.h"
#include "DeployLock.h"
#include "Exp16KillReceipt.h"
#include "Exp16Migration.h"
#include "PartyAwardPlan17.h"
#include "PgCappedOpen.h"
#include "PgExp16Upgrade.h"
#include "PgParty17Upgrade.h"
#include "PgWorldStore.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define MMO_GETPID _getpid
#else
#include <unistd.h>
#define MMO_GETPID getpid
#endif

using namespace mmo;
using namespace mmo::store;
using namespace mmo::persist;
using pg::Param;

static int g_pass = 0, g_fail = 0;
static void Check(bool ok, const std::string& name, const std::string& d = "")
{
    if (ok) ++g_pass; else ++g_fail;
    std::printf("%s: %s%s%s\n", ok ? "PASS" : "FAIL", name.c_str(), d.empty() ? "" : " -- ", d.c_str());
}
template <typename T> static bool Ok(const WResult<T>& r) { return std::holds_alternative<T>(r); }
template <typename T> static WErr Err(const WResult<T>& r) { return Ok(r) ? WErr::Ok : std::get<WErr>(r); }
template <typename T> static const T& V(const WResult<T>& r) { return std::get<T>(r); }
static std::string S(int64_t v) { return std::to_string(v); }

static std::string g_base;
static std::unique_ptr<pg::Conn> g_admin;
static std::vector<std::string> g_schemas;
static int g_seq = 0;

static std::string Kv(const std::string& ci, const std::string& key)
{
    std::size_t p = 0;
    while (p < ci.size()) {
        while (p < ci.size() && ci[p] == ' ') ++p;
        std::size_t e = ci.find(' ', p);
        if (e == std::string::npos) e = ci.size();
        const std::string tok = ci.substr(p, e - p);
        if (tok.rfind(key + "=", 0) == 0) return tok.substr(key.size() + 1);
        p = e;
    }
    return "";
}
static std::string Q1(pg::Conn& c, const std::string& q)
{
    auto r = c.Exec(q);
    return (r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0)) ? r.Text(0, 0) : "<null/err>";
}
static int64_t I1(pg::Conn& c, const std::string& q) { auto v = Q1(c, q); return v[0] == '<' ? -999 : std::stoll(v); }

struct Schema { std::string schema, id, info; };
static Schema NewSchema(const std::string& tag)
{
    Schema f;
    ++g_seq;
    f.schema = "mmo_test_p17_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(g_seq) + "_" + tag;
    if (f.schema.size() > 63) f.schema.resize(63);
    f.id = "p17_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(g_seq);
    f.info = g_base + " options='-csearch_path=" + f.schema + "'";
    g_schemas.push_back(f.schema);
    g_admin->Run("CREATE SCHEMA " + f.schema);
    std::string e;
    auto c = pg::Conn::Open(f.info, e);
    if (!c || !ApplyPgSchemaUpTo(*c, 15, e)) std::printf("  build v15 failed: %s\n", e.c_str());
    g_admin->Run("CREATE TABLE " + f.schema + ".mmo_db_identity (k INTEGER PRIMARY KEY CHECK (k = 1), db_instance_id TEXT NOT NULL, created_by TEXT NOT NULL)");
    g_admin->Exec("INSERT INTO " + f.schema + ".mmo_db_identity VALUES (1, $1, 'party17_pg_tests')", {Param::T(f.id)});
    return f;
}
static std::unique_ptr<DeploymentSession> Session(const Schema& f)
{
    PgTarget t;
    std::string e;
    const std::string spec = "host=" + Kv(g_base, "host") + " port=" + Kv(g_base, "port") + " dbname=" + Kv(g_base, "dbname") +
                             " schema=" + f.schema + " identity=" + f.id + (Kv(g_base, "user").empty() ? "" : " user=" + Kv(g_base, "user"));
    if (!ParsePgTarget(spec, t, e)) { std::printf("  target: %s\n", e.c_str()); return nullptr; }
    deploy::LockStatus ls;
    auto s = DeploymentSession::Acquire(t, deploy::LockMode::Exclusive, ls, e);
    if (!s) std::printf("  session: %s\n", e.c_str());
    return s;
}
static bool UpgradeTo16(const Schema& f)
{
    auto s = Session(f);
    if (!s) return false;
    PgExp16Report rep;
    std::string e;
    const bool ok = UpgradePgSchemaExplicit(*s, 16, true, rep, e);
    if (!ok) std::printf("  upgrade16: %s\n", e.c_str());
    return ok;
}
static bool UpgradeTo17(const Schema& f, PgParty17Report& rep, std::string& e, bool confirm = true)
{
    auto s = Session(f);
    if (!s) return false;
    return UpgradePgParty17Explicit(*s, confirm, rep, e);
}
static int64_t NewChar(pg::Conn& c, const std::string& name, int64_t level)
{
    auto a = c.Exec("INSERT INTO accounts(username, password_hash) VALUES($1, 'x') RETURNING id", {Param::T("acc_" + name)});
    if (!a.Ok() || a.Rows() != 1) return 0;
    auto r = c.Exec("INSERT INTO characters(account_id, name, class_id, level) VALUES($1, $2, 0, $3) RETURNING id",
                    {Param::I(a.I(0, 0)), Param::T(name), Param::I(level)});
    return (r.Ok() && r.Rows() == 1) ? r.I(0, 0) : 0;
}
static bool GiveLease(pg::Conn& c, int64_t id)
{
    return c.Exec("INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) VALUES ($1, 100, 1, 1,"
                  " (extract(epoch from clock_timestamp()) * 1000)::bigint + 600000) ON CONFLICT (character_id) DO UPDATE SET"
                  " owner_node = 100, owner_boot = 1, epoch = 1, expires_db_ms = excluded.expires_db_ms",
                  {Param::I(id)}).Ok();
}
static ActorFence FenceOf(pg::Conn& c, int64_t id) { return ActorFence{id, 100, 1, 1, I1(c, "SELECT data_version FROM characters WHERE id = " + S(id))}; }
static std::string RowOf(pg::Conn& c, int64_t id)
{
    return Q1(c, "SELECT level || ',' || exp || ',' || gold || ',' || data_version FROM characters WHERE id = " + S(id));
}
static std::string StateOf(pg::Conn& c)
{
    return Q1(c, "SELECT md5(string_agg(id || ',' || level || ',' || exp || ',' || gold || ',' || data_version, ';' ORDER BY id)) FROM characters") + "#" +
           Q1(c, "SELECT count(*) FROM world_kills") + "#" + Q1(c, "SELECT count(*) FROM world_kill_awards") + "#" +
           Q1(c, "SELECT count(*) FROM world_kill_party") + "#" + Q1(c, "SELECT count(*) FROM world_events") + "#" +
           Q1(c, "SELECT count(*) FROM world_requests") + "#" +
           Q1(c, "SELECT string_agg(entity_id || ',' || alive || ',' || version, ';' ORDER BY entity_id) FROM world_entities");
}
static Exp16KillReceipt::PreKill PreOf(pg::Conn& c, int64_t id)
{
    return {I1(c, "SELECT level FROM characters WHERE id = " + S(id)), I1(c, "SELECT exp FROM characters WHERE id = " + S(id)),
            I1(c, "SELECT gold FROM characters WHERE id = " + S(id)), I1(c, "SELECT data_version FROM characters WHERE id = " + S(id))};
}
static int64_t ModelExp(int64_t base, int64_t n, int64_t monster, int64_t own)
{
    if (base == 0) return 0;
    const int64_t d = monster - own;
    if (d <= -15) return 1;
    uint64_t pct = d < -5 ? uint64_t(150 + 10 * d) : d <= 0 ? 100 : d < 10 ? 105 : d < 20 ? 110 : d < 30 ? 120 : d < 40 ? 130 : d < 50 ? 140 : 150;
    const uint64_t v = uint64_t(base) * uint64_t(10000 - 500 * (n - 1)) * pct / 1000000ull;
    return v == 0 ? 1 : int64_t(v);
}

struct Fx {
    Schema sc;
    std::unique_ptr<PgWorldStore> s;
    std::unique_ptr<pg::Conn> c;  // fixture connection (search_path = the schema)
    Fence f;
    uint64_t seq = 0, nextReq = 100;
    std::vector<int64_t> ids;
};
static bool MakeFx(Fx& x, const std::string& tag, const std::vector<int64_t>& levels)
{
    x.sc = NewSchema(tag);
    if (!UpgradeTo16(x.sc)) return false;
    PgParty17Report rep;
    std::string e;
    if (!UpgradeTo17(x.sc, rep, e)) { std::printf("  upgrade17: %s\n", e.c_str()); return false; }
    x.s = PgWorldStore::OpenParty17(x.sc.info, e);
    if (!x.s) { std::printf("  OpenParty17: %s\n", e.c_str()); return false; }
    x.c = pg::Conn::Open(x.sc.info, e);
    if (!x.c) return false;
    for (size_t i = 0; i < levels.size(); ++i) {
        const int64_t id = NewChar(*x.c, x.sc.id + "_c" + std::to_string(i), levels[i]);
        if (id <= 0 || !GiveLease(*x.c, id)) return false;
        x.ids.push_back(id);
    }
    x.f = Fence{RegionKey{1, 1, 1}, NodeIdentity{100, 1}, 0};
    auto l = x.s->Acquire(x.f.region, x.f.owner, 60000);
    if (!Ok(l)) return false;
    x.f.epoch = V(l).epoch;
    x.seq = V(l).committedSeq;
    return true;
}
static bool Spawn(Fx& x, uint64_t entity)
{
    EntityState mob{entity, 2, 1, 1, true, "hp=1"};
    auto r = x.s->Append(x.f, {9, x.nextReq++}, x.seq, {{0, 0, 10, "spawn"}}, {mob});
    if (!Ok(r)) return false;
    x.seq = V(r);
    return true;
}
static KillPartyRequest Req(Fx& x, uint64_t reqLo, uint64_t entity, int64_t killer, const std::vector<int64_t>& eligible,
                            int64_t exp, int64_t gold, int64_t monsterLevel)
{
    KillPartyRequest r;
    r.base.request = {17, reqLo};
    r.base.entityId = entity; r.base.generation = 1; r.base.killerCharacterId = killer;
    r.base.expReward = exp; r.base.goldReward = gold; r.base.eventPayload = "kill"; r.base.finalState = "hp=0";
    r.base.actor = FenceOf(*x.c, killer);
    r.monsterLevel = monsterLevel;
    std::vector<party17::Member> m;
    for (int64_t id : eligible) m.push_back({id, I1(*x.c, "SELECT level FROM characters WHERE id = " + S(id))});
    const auto plan = party17::BuildPlan(exp, gold, monsterLevel, m);
    for (const auto& l : plan.lines) r.awards.push_back({l.characterId, l.level, l.expIntended, l.goldIntended, FenceOf(*x.c, l.characterId)});
    r.eligibleN = uint8_t(r.awards.size());
    return r;
}

// ---------------- migration + gating ----------------
static void TestMigration()
{
    std::string e;
    Schema f = NewSchema("mig");
    Check(UpgradeTo16(f), "pg/mig-fixture-v16");
    {
        auto c = pg::Conn::Open(f.info, e);
        NewChar(*c, f.id + "_a", 7);
    }
    const std::string before = Q1(*g_admin, "SELECT md5(string_agg(t::text, ';' ORDER BY t::text)) FROM " + f.schema + ".characters t");
    Check(!PgWorldStore::OpenParty17(f.info, e), "pg/OpenParty17-on-v16-refused", e);
    {
        auto s16 = PgWorldStore::Open(f.info, ExperienceProfile::Exp16, e);
        KillPartyRequest any;
        Check(s16 && V(s16->CommitKillParty16(Fence{}, 0, any)).status == PartyKillStatus::Unsupported, "pg/v16-store-party-Unsupported");
    }
    PgParty17Report rep;
    Check(!UpgradeTo17(f, rep, e, false) && Q1(*g_admin, "SELECT version FROM " + f.schema + ".mmo_schema_version") == "16",
          "pg/upgrade-requires-backup-confirmation", e);
    Check(UpgradeTo17(f, rep, e) && rep.outcome == PgExp16Outcome::Committed && rep.fromVersion == 16, "pg/upgrade-16-to-17", e);
    Check(Q1(*g_admin, "SELECT version FROM " + f.schema + ".mmo_schema_version") == "17" &&
              Q1(*g_admin, "SELECT md5(string_agg(t::text, ';' ORDER BY t::text)) FROM " + f.schema + ".characters t") == before,
          "pg/additive-characters-unchanged");
    Check(!PgWorldStore::Open(f.info, ExperienceProfile::Exp16, e), "pg/Exp16-open-on-v17-refused", e);
    Check(!PgWorldStore::Open(f.info, e), "pg/legacy-open-on-v17-refused", e);
    Check(PgWorldStore::OpenParty17(f.info, e) != nullptr, "pg/OpenParty17-on-v17-accepted", e);
    PgParty17Report rep2;
    Check(!UpgradeTo17(f, rep2, e) && rep2.alreadyVerified && rep2.fromVersion == 17, "pg/rerun-already-verified-nothing-changed", e);
    // Tampered (trigger disabled): OpenParty17 + rerun refuse.
    g_admin->Run("ALTER TABLE " + f.schema + ".world_kill_awards DISABLE TRIGGER trg_world_kill_awards_immutable");
    PgParty17Report rep3;
    Check(!PgWorldStore::OpenParty17(f.info, e) && !UpgradeTo17(f, rep3, e) && !rep3.alreadyVerified, "pg/tampered-v17-refused", e);
    g_admin->Run("ALTER TABLE " + f.schema + ".world_kill_awards ENABLE TRIGGER trg_world_kill_awards_immutable");
    // v15 schema: refused, unchanged.
    Schema g = NewSchema("v15");
    PgParty17Report rep4;
    Check(!UpgradeTo17(g, rep4, e) && Q1(*g_admin, "SELECT version FROM " + g.schema + ".mmo_schema_version") == "15" &&
              Q1(*g_admin, "SELECT to_regclass('" + g.schema + ".mmo_party17') IS NULL") == "t",
          "pg/v15-refused-unchanged", e);
}

// ---------------- quiescence gate (Codex party-live-readiness Medium) ----------------
// Same semantics as the 15 -> 16 upgrade: an active lease or a ticket in flight (claimed; issued and unexpired)
// refuses with the schema completely unchanged; an expired lease and an expired issued ticket are allowed.
static void TestQuiescence()
{
    std::string e;
    const std::string now = "(extract(epoch from clock_timestamp()) * 1000)::bigint";
    auto snap = [&](const Schema& f) {
        const std::string q = f.schema + ".";
        return Q1(*g_admin, "SELECT version FROM " + q + "mmo_schema_version") + "#" +
               Q1(*g_admin, "SELECT (to_regclass('" + q + "mmo_party17') IS NULL)::text || (to_regclass('" + q +
                                "world_kill_awards') IS NULL)::text || (to_regclass('" + q + "world_kill_party') IS NULL)::text") + "#" +
               Q1(*g_admin, "SELECT coalesce(md5(string_agg(t::text, ';' ORDER BY t::text)), '-') FROM " + q + "characters t") + "#" +
               Q1(*g_admin, "SELECT coalesce(md5(string_agg(t::text, ';' ORDER BY t::text)), '-') FROM " + q + "character_leases t") + "#" +
               Q1(*g_admin, "SELECT coalesce(md5(string_agg(t::text, ';' ORDER BY t::text)), '-') FROM " + q + "transfer_tickets t") + "#" +
               Q1(*g_admin, "SELECT md5(string_agg(c.relname || ':' || c.relkind, ';' ORDER BY c.relname)) FROM pg_class c JOIN pg_namespace n"
                            " ON n.oid = c.relnamespace WHERE n.nspname = '" + f.schema + "'");
    };
    auto fixture = [&](const std::string& tag, int64_t& ch) {
        Schema f = NewSchema(tag);
        UpgradeTo16(f);
        auto c = pg::Conn::Open(f.info, e);
        ch = c ? NewChar(*c, f.id + "_q", 5) : 0;
        return f;
    };
    auto ticket = [&](const Schema& f, int64_t ch, int n, int state, const std::string& expires, const std::string& extra) {
        auto c = pg::Conn::Open(f.info, e);
        return c && c->Run("INSERT INTO transfer_tickets(transfer_id, character_id, account_id, op_id, fingerprint, source_node,"
                           " source_boot, source_epoch, dest_world, dest_map, dest_region, result_data_version, ticket_hash,"
                           " issued_db_ms, expires_db_ms, state, claimed_db_ms, finalize_by_db_ms) VALUES (decode(lpad('" +
                           std::to_string(n) + "', 32, '0'), 'hex'), " + std::to_string(ch) + ", 1, 1, 1, 1, 1, 1, 1, 1, 1, 0,"
                           " decode(lpad('" + std::to_string(n) + "', 64, '0'), 'hex'), 1, " + expires + ", " + std::to_string(state) +
                           extra + ")");
    };
    {
        int64_t ch = 0;
        Schema f = fixture("q_lease", ch);
        { auto c = pg::Conn::Open(f.info, e); Check(c && ch > 0 && GiveLease(*c, ch), "pg/q-fixture-active-lease"); }
        const std::string before = snap(f);
        PgParty17Report rep;
        const bool ok = UpgradeTo17(f, rep, e);
        Check(!ok && rep.outcome == PgExp16Outcome::NotCommitted && e.find("active character lease") != std::string::npos &&
                  snap(f) == before && before.rfind("16#truetruetrue#", 0) == 0,
              "pg/q-active-lease-refused-unchanged", e);
        g_admin->Run("UPDATE " + f.schema + ".character_leases SET expires_db_ms = " + now + " - 1000");
        PgParty17Report rep2;
        Check(UpgradeTo17(f, rep2, e) && rep2.outcome == PgExp16Outcome::Committed &&
                  Q1(*g_admin, "SELECT version FROM " + f.schema + ".mmo_schema_version") == "17",
              "pg/q-expired-lease-allowed-control", e);
    }
    {
        int64_t ch = 0;
        Schema f = fixture("q_tk_issued", ch);
        Check(ticket(f, ch, 1, 0, now + " + 600000", ", 0, 0"), "pg/q-fixture-issued-unexpired-ticket");
        const std::string before = snap(f);
        PgParty17Report rep;
        Check(!UpgradeTo17(f, rep, e) && e.find("transfer ticket") != std::string::npos && snap(f) == before,
              "pg/q-issued-unexpired-ticket-refused-unchanged", e);
        g_admin->Run("DELETE FROM " + f.schema + ".transfer_tickets");
        Check(ticket(f, ch, 2, 1, "1", ", 5, " + now + " + 30000"), "pg/q-fixture-claimed-ticket");
        const std::string before2 = snap(f);
        PgParty17Report rep2;
        Check(!UpgradeTo17(f, rep2, e) && e.find("transfer ticket") != std::string::npos && snap(f) == before2,
              "pg/q-claimed-ticket-refused-unchanged", e);
        g_admin->Run("DELETE FROM " + f.schema + ".transfer_tickets");
        ticket(f, ch, 3, 0, "1", ", 0, 0");
        PgParty17Report rep3;
        Check(UpgradeTo17(f, rep3, e) && rep3.outcome == PgExp16Outcome::Committed, "pg/q-expired-issued-ticket-allowed-control", e);
    }
}

// ---------------- n = 1..7 ----------------
static void TestCommitN()
{
    for (int n = 1; n <= 7; ++n) {
        Fx x;
        const std::string tag = "pg/n" + std::to_string(n);
        if (!MakeFx(x, "n" + std::to_string(n), {10, 25, 3, 40, 12, 60, 18, 15})) { Check(false, tag + "/fixture"); continue; }
        pg::Conn& c = *x.c;
        c.Run("UPDATE characters SET gold = 100 * id");
        std::vector<int64_t> elig(x.ids.begin(), x.ids.begin() + n);
        const bool killerEligible = n % 2 == 1;
        const int64_t killer = killerEligible ? elig[size_t(n / 2)] : x.ids[7];
        const int64_t baseExp = 21 + 1000 * n, baseGold = 1000 + n, mon = 20;
        const uint64_t ent = 7000 + uint64_t(n);
        if (!Spawn(x, ent)) { Check(false, tag + "/spawn"); continue; }
        std::map<int64_t, int64_t> wantExp, wantGold;
        std::map<int64_t, Exp16KillReceipt::After> want;
        const auto curve = Exp16Migration::BuildNewCurve();
        for (int i = 0; i < n; ++i) {
            wantExp[elig[size_t(i)]] = ModelExp(baseExp, n, mon, I1(c, "SELECT level FROM characters WHERE id = " + S(elig[size_t(i)])));
            wantGold[elig[size_t(i)]] = baseGold / n + (i < baseGold % n ? 1 : 0);
        }
        if (!killerEligible) { wantExp[killer] = 0; wantGold[killer] = 0; }
        for (const auto& kv : wantExp) want[kv.first] = Exp16KillReceipt::Compute(curve, PreOf(c, kv.first), kv.second, wantGold[kv.first]).after;
        std::vector<std::pair<char, int64_t>> trace;
        x.s->SetLockTraceForTests([&](char k, int64_t id) { trace.push_back({k, id}); });
        const KillPartyRequest rq = Req(x, 1, ent, killer, elig, baseExp, baseGold, mon);
        auto r = x.s->CommitKillParty16(x.f, x.seq, rq);
        Check(Ok(r) && V(r).status == PartyKillStatus::Committed, tag + "/committed", Ok(r) ? "" : ToString(Err(r)));
        if (!Ok(r) || V(r).status != PartyKillStatus::Committed) continue;
        x.seq = V(r).seq;
        bool rowsOk = V(r).lines.size() == want.size();
        int64_t goldSum = 0;
        for (const auto& l : V(r).lines) {
            const auto& w = want[l.characterId];
            rowsOk = rowsOk && l.expIntended == wantExp[l.characterId] && l.goldIntended == wantGold[l.characterId] &&
                     RowOf(c, l.characterId) == S(w.levelAfter) + "," + S(w.expAfter) + "," + S(w.goldAfter) + "," + S(w.dataVersionAfter);
            goldSum += l.goldApplied;
        }
        Check(rowsOk && goldSum == baseGold, tag + "/rows-equal-independent-model-gold-sums");
        Check(I1(c, "SELECT count(*) FROM world_kill_awards WHERE entity_id = " + S(int64_t(ent))) == int64_t(want.size()) &&
                  I1(c, "SELECT eligible_n FROM world_kill_party WHERE entity_id = " + S(int64_t(ent))) == n,
              tag + "/receipts");
        bool traceOk = trace.size() == 2 * want.size();
        size_t i = 0;
        for (const auto& kv : want) { traceOk = traceOk && trace[i] == std::make_pair('c', kv.first); ++i; }
        for (const auto& kv : want) { traceOk = traceOk && trace[i] == std::make_pair('l', kv.first); ++i; }
        Check(traceOk, tag + "/lock-order-grouped-ascending");
        const std::string after = StateOf(c);
        auto rp = x.s->CommitKillParty16(x.f, x.seq, rq);
        Check(Ok(rp) && V(rp).status == PartyKillStatus::Replayed && V(rp).mustReload && V(rp).historical.size() == want.size() &&
                  StateOf(c) == after,
              tag + "/replay-grants-nothing-twice");
        if (n == 7) {
            auto rejects = [&](const std::string& name, const std::string& sql) { Check(!c.Run(sql), tag + "/check/" + name); };
            const std::string pre = "INSERT INTO world_kill_awards(world_id, entity_id, generation, character_id, role, exp_intended,"
                                    " exp_applied, gold_intended, gold_applied, level_after, exp_after, gold_after, data_version_after) VALUES (9, 9, 1, ";
            Check(c.Run(pre + "1, 1, 10, 10, 5, 5, 1, 0, 0, 1)"), tag + "/check/valid-control");
            rejects("exp-applied-above-intended", pre + "2, 1, 10, 11, 5, 5, 1, 0, 0, 1)");
            rejects("gold-applied-above-intended", pre + "3, 1, 10, 10, 5, 6, 1, 0, 0, 1)");
            rejects("gold-above-u32", pre + "4, 1, 10, 10, 4294967296, 0, 1, 0, 0, 1)");
            rejects("killer-only-with-gold", pre + "8, 2, 0, 0, 5, 5, 1, 0, 0, 1)");
            rejects("update-receipt", "UPDATE world_kill_awards SET exp_applied = 0 WHERE world_id = 9");
            rejects("delete-receipt", "DELETE FROM world_kill_awards WHERE world_id = 9");
            rejects("eligible-n-8", "INSERT INTO world_kill_party VALUES (9, 9, 1, 1, 0, 0, 8, 10, 1, 1, 8)");
            rejects("award-mode-2", "INSERT INTO world_kill_party VALUES (9, 10, 1, 2, 0, 0, 1, 10, 1, 1, 1)");
            rejects("second-marker", "INSERT INTO mmo_party17 VALUES (1, 17, 'pg-operator-confirmed', 'x', 1)");
        }
    }
}

// ---------------- stale member / fresh clock / conflict / durable / caps ----------------
static void TestRefusals()
{
    Fx x;
    if (!MakeFx(x, "stale", {10, 11, 12, 13, 14, 15, 16})) { Check(false, "pg/stale/fixture"); return; }
    pg::Conn& c = *x.c;
    if (!Spawn(x, 8001)) { Check(false, "pg/stale/spawn"); return; }
    struct Mode { const char* name; WErr want; };
    const Mode modes[] = {{"lease-other-owner", WErr::ActorNotOwner}, {"lease-expired", WErr::ActorLeaseExpired},
                          {"data-version-moved", WErr::ActorVersionMismatch}, {"level-moved", WErr::ActorVersionMismatch}};
    uint64_t req = 10;
    for (const auto& m : modes)
        for (size_t idx = 0; idx < x.ids.size(); ++idx) {
            const int64_t victim = x.ids[idx];
            const KillPartyRequest rq = Req(x, ++req, 8001, x.ids[0], x.ids, 7000, 701, 14);
            const std::string mode = m.name;
            if (mode == "lease-other-owner") c.Run("UPDATE character_leases SET owner_node = 200 WHERE character_id = " + S(victim));
            if (mode == "lease-expired") c.Run("UPDATE character_leases SET expires_db_ms = 1 WHERE character_id = " + S(victim));
            if (mode == "data-version-moved") c.Run("UPDATE characters SET data_version = data_version + 1 WHERE id = " + S(victim));
            if (mode == "level-moved") c.Run("UPDATE characters SET level = level + 1 WHERE id = " + S(victim));
            const std::string before = StateOf(c);
            auto r = x.s->CommitKillParty16(x.f, x.seq, rq);
            Check(Ok(r) && V(r).status == PartyKillStatus::FenceFailed && V(r).failedCharacterId == victim && V(r).failure == m.want &&
                      StateOf(c) == before,
                  std::string("pg/stale/") + m.name + "/member" + std::to_string(idx) + "-rolls-back-everyone");
            GiveLease(c, victim);
            if (mode == "level-moved") c.Run("UPDATE characters SET level = level - 1 WHERE id = " + S(victim));
        }
    {
        const int64_t victim = x.ids[5];
        c.Run("CREATE FUNCTION expire_mid() RETURNS trigger LANGUAGE plpgsql AS $f$ BEGIN UPDATE character_leases SET expires_db_ms = 1"
              " WHERE character_id = NEW.character_id; RETURN NEW; END $f$");
        c.Run("CREATE TRIGGER expire_mid AFTER INSERT ON world_kill_awards FOR EACH ROW WHEN (NEW.character_id = " + S(victim) +
              ") EXECUTE FUNCTION expire_mid()");
        const std::string before = StateOf(c);
        auto r = x.s->CommitKillParty16(x.f, x.seq, Req(x, ++req, 8001, x.ids[0], x.ids, 7000, 701, 14));
        Check(Ok(r) && V(r).status == PartyKillStatus::FenceFailed && V(r).failedCharacterId == victim &&
                  V(r).failure == WErr::ActorLeaseExpired && StateOf(c) == before,
              "pg/stale/precommit-fresh-clock-recheck-rolls-back");
        c.Run("DROP TRIGGER expire_mid ON world_kill_awards");
        c.Run("DROP FUNCTION expire_mid()");
    }
    auto ok = x.s->CommitKillParty16(x.f, x.seq, Req(x, ++req, 8001, x.ids[0], x.ids, 7000, 701, 14));
    Check(Ok(ok) && V(ok).status == PartyKillStatus::Committed, "pg/stale/control-commits-after-restore");
    if (Ok(ok) && V(ok).status == PartyKillStatus::Committed) x.seq = V(ok).seq;
    // Conflict: same RequestId, other plan.
    const std::string before = StateOf(c);
    auto cf = x.s->CommitKillParty16(x.f, x.seq, Req(x, req, 8001, x.ids[0], {x.ids[0], x.ids[1]}, 7000, 701, 14));
    Check(Ok(cf) && V(cf).status == PartyKillStatus::Conflict && StateOf(c) == before, "pg/same-id-other-plan-Conflict");
    // Durable: Unsupported.
    if (!Spawn(x, 8002)) { Check(false, "pg/spawn2"); return; }
    auto d = Req(x, 900, 8002, x.ids[0], {x.ids[0]}, 10, 1, 5);
    d.mode = uint8_t(PartyAwardMode::Durable);
    const std::string b2 = StateOf(c);
    auto du = x.s->CommitKillParty16(x.f, x.seq, d);
    Check(Ok(du) && V(du).status == PartyKillStatus::Unsupported && StateOf(c) == b2, "pg/durable-Unsupported");
    // Empty eligible: killer gets the gold.
    const int64_t g6 = I1(c, "SELECT gold FROM characters WHERE id = " + S(x.ids[6]));
    auto em = x.s->CommitKillParty16(x.f, x.seq, Req(x, 901, 8002, x.ids[6], {}, 500, 77, 5));
    Check(Ok(em) && V(em).status == PartyKillStatus::Committed && I1(c, "SELECT gold FROM characters WHERE id = " + S(x.ids[6])) == g6 + 77 &&
              I1(c, "SELECT role FROM world_kill_awards WHERE entity_id = 8002") == 3,
          "pg/empty-eligible-killer-gets-gold");
    if (Ok(em)) x.seq = V(em).seq;
    // Caps.
    if (!Spawn(x, 8003)) { Check(false, "pg/spawn3"); return; }
    c.Run("UPDATE characters SET gold = 4294967290 WHERE id = " + S(x.ids[1]));
    c.Run("UPDATE characters SET level = 1000, exp = 9223372036854775800 WHERE id = " + S(x.ids[3]));
    auto cp = x.s->CommitKillParty16(x.f, x.seq, Req(x, 902, 8003, x.ids[1], {x.ids[1], x.ids[2], x.ids[3]}, 3000000, 30, 1000));
    bool capOk = Ok(cp) && V(cp).status == PartyKillStatus::Committed && V(cp).lines.size() == 3;
    if (capOk) {
        const auto& l = V(cp).lines;
        capOk = l[0].goldApplied == 5 && l[0].after.goldAfter == 4294967295LL && l[1].goldApplied == 10 && l[2].expApplied == 7 &&
                l[2].after.expCapped == 1 && l[2].after.expAfter == (std::numeric_limits<int64_t>::max)();
    }
    Check(capOk, "pg/caps-gold-u32-exp-int64-recorded");
}

static const char* const kPgCases[] = {"pg/migration+gating", "pg/quiescence-gate", "pg/n1..7 commit/replay/lock-order/CHECKs",
                                       "pg/stale-member-rollback x4 modes x7 members", "pg/precommit-fresh-clock",
                                       "pg/conflict", "pg/durable-Unsupported", "pg/empty-eligible", "pg/caps"};

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    mmo::pg::testing::SetUncappedProfileOpenAllowed(true);  // R-07 L4: uncapped Exp16/Party17/party-authority fixture opens
#ifdef _WIN32
    char* env = nullptr;
    size_t envLen = 0;
    if (_dupenv_s(&env, &envLen, "MMO_PG_CONNINFO") == 0 && env) g_base = env;
    std::free(env);
#else
    const char* env = std::getenv("MMO_PG_CONNINFO");
    g_base = env ? env : "";
#endif
    {
        KillPartyOutcome def;
        Check(def.status == PartyKillStatus::Unsupported && !def.mustReload && def.lines.empty(), "unit/KillPartyOutcome-default-fail-closed");
    }
    if (g_base.empty()) {
        for (const char* n : kPgCases) std::printf("NOT TESTED: %s (MMO_PG_CONNINFO not set)\n", n);
        std::printf("party17_pg_store_tests: %d passed, %d failed; PG cases SKIPPED\n", g_pass, g_fail);
        return g_fail ? 1 : 77;
    }
    std::string e;
    g_admin = pg::Conn::Open(g_base, e);
    if (!g_admin) { std::printf("FAIL: cannot connect\n"); return 1; }
    TestMigration();
    TestQuiescence();
    TestCommitN();
    TestRefusals();
    int dropped = 0;
    for (const auto& s : g_schemas)
        if (g_admin->Run("DROP SCHEMA IF EXISTS " + s + " CASCADE")) ++dropped;
    Check(dropped == int(g_schemas.size()), "pg/cleanup-own-schemas-dropped");
    std::printf("party17_pg_store_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
