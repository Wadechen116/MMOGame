// Schema16 step D (Codex 041): Exp16 store profile + V16 CommitKill on PostgreSQL. Unit cases always run; PG cases
// need MMO_PG_CONNINFO (conninfo WITHOUT password); unset -> unit cases, NOT TESTED list, exit 77. Every PG case uses
// its own schema mmo_test_exp16k_<pid>_<n>_<tag> and identity exp16k_<pid>_<n>; only those schemas are dropped.
#include "CappedOpen.h"
#include "DeployLock.h"
#include "Exp16KillReceipt.h"
#include "Exp16Profile.h"
#include "PgCappedOpen.h"
#include "PgExp16Upgrade.h"
#include "PgWorldStore.h"

#include <cstdio>
#include <cstdint>
#include <cstdlib>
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
static void Check(bool ok, const char* name, const std::string& d = "")
{
    if (ok) ++g_pass; else ++g_fail;
    std::printf("%s: %s%s%s\n", ok ? "PASS" : "FAIL", name, d.empty() ? "" : " -- ", d.c_str());
}
template <typename T> static bool Ok(const WResult<T>& r) { return std::holds_alternative<T>(r); }
template <typename T> static WErr Err(const WResult<T>& r) { return Ok(r) ? WErr::Ok : std::get<WErr>(r); }
template <typename T> static const T& V(const WResult<T>& r) { return std::get<T>(r); }

static Exp16ProfileRow GoodRow()
{
    Exp16ProfileRow r;
    r.id = 1; r.curveVersion = 16; r.oldCurve = "legacy-reference-capped-u32"; r.oldMaxLevel = 100;
    r.oldCurveFnv64 = kExp16OldCurveFnv64; r.newCurve = "cubic-10L3"; r.newMaxLevel = 1000; r.newCurveFnv64 = kExp16NewCurveFnv64;
    r.fromSchema = 15; r.migratedRows = 0; r.backupEvidence = "pg-operator-confirmed"; r.migratedDbMs = 1;
    return r;
}

static void UnitTests()
{
    KillOutcome legacy{true, 7, 0};
    Check(legacy.replayed && legacy.seq == 7 && legacy.characterDataVersion == 0 && !legacy.after && !legacy.mustReload,
          "unit/KillOutcome-legacy-construction-defaults");
    KillOutcome def;
    Check(!def.replayed && def.seq == 0 && !def.after && !def.mustReload, "unit/KillOutcome-default");
    std::string why;
    Check(Exp16ProfileRowApproved(GoodRow(), why), "unit/profile-row-approved", why);
    int rejected = 0, total = 0;
    auto mut = [&](auto f) { Exp16ProfileRow r = GoodRow(); f(r); ++total; if (!Exp16ProfileRowApproved(r, why)) ++rejected; };
    mut([](Exp16ProfileRow& r) { r.id = 2; });
    mut([](Exp16ProfileRow& r) { r.curveVersion = 15; });
    mut([](Exp16ProfileRow& r) { r.oldCurve = "x"; });
    mut([](Exp16ProfileRow& r) { r.oldMaxLevel = 99; });
    mut([](Exp16ProfileRow& r) { r.oldCurveFnv64[0] = 'd'; });
    mut([](Exp16ProfileRow& r) { r.newCurve = "cubic"; });
    mut([](Exp16ProfileRow& r) { r.newMaxLevel = 999; });
    mut([](Exp16ProfileRow& r) { r.newCurveFnv64[15] = '4'; });
    mut([](Exp16ProfileRow& r) { r.fromSchema = 14; });
    mut([](Exp16ProfileRow& r) { r.migratedRows = -1; });
    mut([](Exp16ProfileRow& r) { r.backupEvidence = "sha256:abc"; });
    mut([](Exp16ProfileRow& r) { r.migratedDbMs = 0; });
    Check(rejected == total && total == 12, "unit/profile-row-every-field-mutation-refused", std::to_string(rejected) + "/" + std::to_string(total));
    std::string e;
    const pg::CapExpect anyEx;
    auto none = PgWorldStore::AdoptCapped(nullptr, ExperienceProfile::Exp16, e, &anyEx);
    Check(!none && !e.empty(), "unit/AdoptCapped-Exp16-null-conn-refused", e);
}

// ------------------------------------------------------------------ PG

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
struct Fx { std::string schema, id, info; };
static Fx NewSchema(const std::string& tag, bool build15)
{
    Fx f;
    ++g_seq;
    f.schema = "mmo_test_exp16k_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(g_seq) + "_" + tag;
    if (f.schema.size() > 63) f.schema.resize(63);
    f.id = "exp16k_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(g_seq);
    f.info = g_base + " options='-csearch_path=" + f.schema + "'";
    g_schemas.push_back(f.schema);
    g_admin->Run("CREATE SCHEMA " + f.schema);
    if (build15) {
        std::string e;
        auto c = pg::Conn::Open(f.info, e);
        if (!c || !ApplyPgSchemaUpTo(*c, 15, e)) std::printf("  build v15 failed: %s\n", e.c_str());
        g_admin->Run("CREATE TABLE " + f.schema + ".mmo_db_identity (k INTEGER PRIMARY KEY CHECK (k = 1), db_instance_id TEXT NOT NULL, created_by TEXT NOT NULL)");
        g_admin->Exec("INSERT INTO " + f.schema + ".mmo_db_identity VALUES (1, $1, 'exp16_pg_kill_tests')", {Param::T(f.id)});
    }
    return f;
}
static bool UpgradeTo16(const Fx& f)
{
    PgTarget t;
    std::string e;
    const std::string spec = "host=" + Kv(g_base, "host") + " port=" + Kv(g_base, "port") + " dbname=" + Kv(g_base, "dbname") +
                             " schema=" + f.schema + " identity=" + f.id + (Kv(g_base, "user").empty() ? "" : " user=" + Kv(g_base, "user"));
    if (!ParsePgTarget(spec, t, e)) { std::printf("  target: %s\n", e.c_str()); return false; }
    deploy::LockStatus ls;
    auto session = DeploymentSession::Acquire(t, deploy::LockMode::Exclusive, ls, e);
    if (!session) { std::printf("  session: %s\n", e.c_str()); return false; }
    PgExp16Report rep;
    const bool ok = UpgradePgSchemaExplicit(*session, 16, true, rep, e);
    if (!ok) std::printf("  upgrade: %s\n", e.c_str());
    return ok;
}
static int64_t NewChar(pg::Conn& c, const std::string& name)
{
    auto a = c.Exec("INSERT INTO accounts(username, password_hash) VALUES($1, 'x') RETURNING id", {Param::T("acc_" + name)});
    if (!a.Ok() || a.Rows() != 1) return 0;
    auto r = c.Exec("INSERT INTO characters(account_id, name, class_id) VALUES($1, $2, 0) RETURNING id", {Param::I(a.I(0, 0)), Param::T(name)});
    return (r.Ok() && r.Rows() == 1) ? r.I(0, 0) : 0;
}
// Region lease + one monster per call; returns the fence and the next expected seq.
struct Arena { Fence f; uint64_t seq = 0; uint64_t nextReq = 100; };
static bool Spawn(PgWorldStore& s, Arena& a, uint64_t entity)
{
    EntityState mob{entity, 2, 1, 1, true, "hp=1"};
    auto r = s.Append(a.f, {9, a.nextReq++}, a.seq, {{0, 0, 10, "spawn"}}, {mob});
    if (!Ok(r)) return false;
    a.seq = V(r);
    return true;
}
static bool TakeLease(PgWorldStore& s, Arena& a)
{
    a.f = Fence{RegionKey{1, 1, 1}, NodeIdentity{100, 1}, 0};
    auto l = s.Acquire(a.f.region, a.f.owner, 60000);
    if (!Ok(l)) return false;
    a.f.epoch = V(l).epoch;
    a.seq = V(l).committedSeq;
    return true;
}
static KillRequest Kill(uint64_t reqLo, uint64_t entity, int64_t killer, int64_t exp, int64_t gold)
{
    KillRequest k;
    k.request = {7, reqLo}; k.entityId = entity; k.generation = 1; k.killerCharacterId = killer;
    k.expReward = exp; k.goldReward = gold; k.eventPayload = "kill"; k.finalState = "hp=0";
    return k;
}

static void TestMismatch()
{
    std::string e;
    Fx v15 = NewSchema("m15", true);
    const std::string before = Q1(*g_admin, "SELECT version FROM " + v15.schema + ".mmo_schema_version");
    auto s1 = PgWorldStore::Open(v15.info, ExperienceProfile::Exp16, e);
    Check(!s1 && before == "15" && Q1(*g_admin, "SELECT version FROM " + v15.schema + ".mmo_schema_version") == "15" &&
              Q1(*g_admin, "SELECT to_regclass('" + v15.schema + ".mmo_exp_profile') IS NULL") == "t",
          "pg/exp16-open-on-v15-refused-unchanged", e);
    Fx fresh = NewSchema("mfresh", false);
    auto s2 = PgWorldStore::Open(fresh.info, ExperienceProfile::Exp16, e);
    Check(!s2 && Q1(*g_admin, "SELECT count(*) FROM pg_class WHERE relnamespace = '" + fresh.schema + "'::regnamespace") == "0",
          "pg/exp16-open-on-fresh-refused-nothing-created", e);
    Fx v16 = NewSchema("m16", true);
    Check(UpgradeTo16(v16), "pg/m16-fixture-upgraded");
    auto s3 = PgWorldStore::Open(v16.info, e);
    Check(!s3, "pg/legacy-open-on-v16-refused", e);
    auto s4 = PgWorldStore::Open(v16.info, ExperienceProfile::Exp16, e);
    Check(s4 && s4->Profile() == ExperienceProfile::Exp16, "pg/exp16-open-on-v16-accepted", e);
    s4.reset();
    // Tampered profile: an admin disables the immutability trigger AND drops the column CHECK that pins the digest
    // (the CHECK alone rejects the UPDATE), changes the digest, then re-enables the trigger. The tamper must be
    // proven to have taken effect before Open is asserted to refuse it on the profile row itself.
    const std::string prof = v16.schema + ".mmo_exp_profile";
    Check(g_admin->Run("ALTER TABLE " + prof + " DISABLE TRIGGER trg_mmo_exp_profile_immutable"), "pg/tamper-trigger-disabled");
    e.clear();
    auto s5 = PgWorldStore::Open(v16.info, ExperienceProfile::Exp16, e);
    Check(!s5 && e.find("immutability triggers missing or disabled") != std::string::npos, "pg/exp16-open-disabled-trigger-refused", e);
    const std::string ck = Q1(*g_admin, "SELECT conname FROM pg_constraint WHERE conrelid = '" + prof + "'::regclass AND contype = 'c'"
                                        " AND pg_get_constraintdef(oid) LIKE '%new_curve_fnv64%'");
    const bool tampered = ck != "<null/err>" && g_admin->Run("ALTER TABLE " + prof + " DROP CONSTRAINT " + ck) &&
                          g_admin->Run("UPDATE " + prof + " SET new_curve_fnv64 = '0000000000000000'") &&
                          Q1(*g_admin, "SELECT new_curve_fnv64 FROM " + prof) == "0000000000000000" &&
                          g_admin->Run("ALTER TABLE " + prof + " ENABLE TRIGGER trg_mmo_exp_profile_immutable") &&
                          Q1(*g_admin, "SELECT count(*) FROM pg_trigger WHERE NOT tgisinternal AND tgenabled = 'O' AND tgrelid = '" +
                                           prof + "'::regclass") == "2";
    Check(tampered, "pg/tamper-step-took-effect", ck);
    e.clear();
    auto s6 = PgWorldStore::Open(v16.info, ExperienceProfile::Exp16, e);
    Check(tampered && !s6 && e.find("not the approved profile") != std::string::npos, "pg/exp16-open-tampered-profile-refused", e);
    std::string e2;
    auto plain = pg::Conn::Open(v16.info, e2);
    const pg::CapExpect anyEx;  // unfenced connection: refused before any expectation matters
    auto s7 = PgWorldStore::AdoptCapped(std::move(plain), ExperienceProfile::Exp16, e2, &anyEx);
    Check(!s7, "pg/exp16-adopt-unfenced-refused", e2);
}

static void TestKills()
{
    std::string e;
    Fx f = NewSchema("kill", true);
    // A v15 kill first (Legacy store), so the upgrade turns it into a legacy_v15 = 1 receipt.
    int64_t hero = 0, rich = 0;
    Arena a;
    KillRequest legacyKill;
    {
        auto L = PgWorldStore::Open(f.info, e);
        if (!L) { Check(false, "pg/kill-legacy-store-open", e); return; }
        L->AllowUnfencedActorsForTests(true);
        hero = NewChar(L->Connection(), "hero");
        rich = NewChar(L->Connection(), "rich");
        Check(hero > 0 && rich > 0 && TakeLease(*L, a) && Spawn(*L, a, 5001), "pg/kill-v15-fixture");
        legacyKill = Kill(1, 5001, hero, 50, 30);
        auto ko = L->CommitKill(a.f, a.seq, legacyKill);
        Check(Ok(ko) && !V(ko).replayed && !V(ko).after && !V(ko).mustReload, "pg/v15-legacy-kill-unchanged-outcome");
        if (Ok(ko)) a.seq = V(ko).seq;
        // Legacy domain unchanged: a wide EXP award (UINT32_MAX + 1) is refused before any write.
        const std::string cnt = Q1(L->Connection(), "SELECT count(*) FROM world_kills");
        Check(Spawn(*L, a, 5009) && Err(L->CommitKill(a.f, a.seq, Kill(9, 5009, hero, 0x100000000LL, 0))) == WErr::InvalidInput &&
                  Q1(L->Connection(), "SELECT count(*) FROM world_kills") == cnt,
              "pg/legacy-wide-exp-refused-unchanged");
        L->Release(a.f);
    }
    Check(UpgradeTo16(f), "pg/kill-fixture-upgraded");
    auto s = PgWorldStore::Open(f.info, ExperienceProfile::Exp16, e);
    if (!s) { Check(false, "pg/kill-exp16-open", e); return; }
    s->AllowUnfencedActorsForTests(true);
    pg::Conn& c = s->Connection();
    Check(TakeLease(*s, a), "pg/kill-exp16-lease");
    // Legacy receipt replay: idempotent result, mustReload, after = nullopt.
    auto lr = s->CommitKill(a.f, a.seq, legacyKill);
    Check(Ok(lr) && V(lr).replayed && V(lr).mustReload && !V(lr).after, "pg/legacy-receipt-replay-mustReload-no-after");
    // Fresh v16 kill.
    const std::string pre = Q1(c, "SELECT level || ',' || exp || ',' || gold || ',' || data_version FROM characters WHERE id = " + std::to_string(hero));
    auto p = c.Exec("SELECT level, exp, gold, data_version FROM characters WHERE id = $1", {Param::I(hero)});
    const Exp16KillReceipt::PreKill pk{p.I(0, 0), p.I(0, 1), p.I(0, 2), p.I(0, 3)};
    const auto want = Exp16KillReceipt::Compute(Exp16Migration::BuildNewCurve(), pk, 5000, 7);
    Check(Spawn(*s, a, 5002), "pg/kill-v16-spawn");
    const KillRequest k = Kill(2, 5002, hero, 5000, 7);
    auto ko = s->CommitKill(a.f, a.seq, k);
    const bool fresh = Ok(ko) && !V(ko).replayed && !V(ko).mustReload && V(ko).after && want &&
                       V(ko).after->levelAfter == want.after.levelAfter && V(ko).after->expAfter == want.after.expAfter &&
                       V(ko).after->expApplied == want.after.expApplied && V(ko).after->expCapped == want.after.expCapped &&
                       V(ko).after->goldAfter == want.after.goldAfter && V(ko).after->dataVersionAfter == want.after.dataVersionAfter &&
                       V(ko).characterDataVersion == want.after.dataVersionAfter;
    Check(fresh, "pg/fresh-v16-kill-after-equals-receipt", pre);
    if (Ok(ko)) a.seq = V(ko).seq;
    Check(Q1(c, "SELECT level || ',' || exp || ',' || gold || ',' || data_version FROM characters WHERE id = " + std::to_string(hero)) ==
                  std::to_string(want.after.levelAfter) + "," + std::to_string(want.after.expAfter) + "," +
                      std::to_string(want.after.goldAfter) + "," + std::to_string(want.after.dataVersionAfter) &&
              Q1(c, "SELECT legacy_v15 || ',' || level_after || ',' || exp_after || ',' || exp_applied || ',' || exp_capped || ',' ||"
                    " gold_after || ',' || data_version_after FROM world_kills WHERE entity_id = 5002") ==
                  "0," + std::to_string(want.after.levelAfter) + "," + std::to_string(want.after.expAfter) + "," +
                      std::to_string(want.after.expApplied) + "," + std::to_string(want.after.expCapped) + "," +
                      std::to_string(want.after.goldAfter) + "," + std::to_string(want.after.dataVersionAfter),
          "pg/fresh-v16-kill-row-and-receipt-committed-together");
    // v16 replay: mustReload, stored after for diagnostics.
    auto kr = s->CommitKill(a.f, a.seq - 1, k);
    Check(Ok(kr) && V(kr).replayed && V(kr).mustReload && V(kr).after && V(kr).after->expAfter == want.after.expAfter,
          "pg/v16-replay-mustReload-with-diagnostic-after");
    // Cap at INT64_MAX: L1000 near the cap.
    c.Run("UPDATE characters SET level = 1000, exp = 9223372036854775800 WHERE id = " + std::to_string(rich));
    Check(Spawn(*s, a, 5003), "pg/kill-cap-spawn");
    auto kc = s->CommitKill(a.f, a.seq, Kill(3, 5003, rich, 100, 0));
    Check(Ok(kc) && V(kc).after && V(kc).after->levelAfter == 1000 && V(kc).after->expAfter == INT64_MAX &&
              V(kc).after->expApplied == 7 && V(kc).after->expCapped == 1,
          "pg/v16-kill-cap-int64-max");
    if (Ok(kc)) a.seq = V(kc).seq;
    // Request-side refusal writes nothing.
    Check(Spawn(*s, a, 5004), "pg/kill-neg-spawn");
    const std::string st = Q1(c, "SELECT md5(string_agg(t::text, ';' ORDER BY t::text)) FROM (SELECT * FROM characters) t") +
                           Q1(c, "SELECT count(*) FROM world_kills");
    Check(Err(s->CommitKill(a.f, a.seq, Kill(4, 5004, hero, -1, 0))) == WErr::InvalidInput &&
              Q1(c, "SELECT md5(string_agg(t::text, ';' ORDER BY t::text)) FROM (SELECT * FROM characters) t") +
                      Q1(c, "SELECT count(*) FROM world_kills") == st,
          "pg/v16-negative-award-refused-nothing-written");
    // Wide EXP awards (Codex 046): V16 accepts 0..INT64_MAX; gold stays 0..UINT32_MAX. Fresh L1 / exp 0 killers, so the
    // expected values are independent of Compute: 10*L^3 thresholds, sum(1..203) = 4287384360.
    auto wideCase = [&](const char* name, const char* tag, uint64_t ent, uint64_t req, int64_t award, int64_t wantLevel, int64_t wantExp) {
        const int64_t w = NewChar(c, tag);
        if (!Spawn(*s, a, ent) || w <= 0) { Check(false, name, "fixture"); return; }
        auto pw = c.Exec("SELECT level, exp, gold, data_version FROM characters WHERE id = $1", {Param::I(w)});
        const Exp16KillReceipt::PreKill pre{pw.I(0, 0), pw.I(0, 1), pw.I(0, 2), pw.I(0, 3)};
        const auto oracle = Exp16KillReceipt::Compute(Exp16Migration::BuildNewCurve(), pre, award, 11);
        auto r = s->CommitKill(a.f, a.seq, Kill(req, ent, w, award, 11));
        bool ok = pre.level == 1 && pre.exp == 0 && Ok(r) && !V(r).replayed && V(r).after && oracle &&
                  V(r).after->levelAfter == wantLevel && V(r).after->expAfter == wantExp && V(r).after->expApplied == award &&
                  V(r).after->expCapped == 0 && V(r).after->goldAfter == pre.gold + 11 &&
                  V(r).after->dataVersionAfter == pre.dataVersion + 1 && V(r).characterDataVersion == pre.dataVersion + 1 &&
                  oracle.after.levelAfter == wantLevel && oracle.after.expAfter == wantExp;
        // Exact accounting: thresholds consumed + exp_after == exp_before + exp_applied (no unit created or lost).
        if (ok) {
            uint64_t consumed = 0;
            for (int64_t L = pre.level; L < V(r).after->levelAfter; ++L) consumed += 10ull * uint64_t(L) * uint64_t(L) * uint64_t(L);
            ok = consumed + uint64_t(V(r).after->expAfter) == uint64_t(pre.exp) + uint64_t(V(r).after->expApplied);
        }
        if (Ok(r)) a.seq = V(r).seq;
        const std::string row = std::to_string(wantLevel) + "," + std::to_string(wantExp) + "," + std::to_string(pre.gold + 11) + "," +
                                std::to_string(pre.dataVersion + 1);
        ok = ok && Q1(c, "SELECT level || ',' || exp || ',' || gold || ',' || data_version FROM characters WHERE id = " + std::to_string(w)) == row &&
             Q1(c, "SELECT legacy_v15 || ',' || level_after || ',' || exp_after || ',' || exp_applied || ',' || exp_capped || ',' ||"
                   " gold_after || ',' || data_version_after FROM world_kills WHERE entity_id = " + std::to_string(ent)) ==
                 "0," + std::to_string(wantLevel) + "," + std::to_string(wantExp) + "," + std::to_string(award) + ",0," +
                     std::to_string(pre.gold + 11) + "," + std::to_string(pre.dataVersion + 1);
        Check(ok, name, row);
        // Same request id, different wide award: the full-I64 fingerprint must not alias -> Conflict, not a replay.
        auto alias = s->CommitKill(a.f, a.seq - 1, Kill(req, ent, w, award == INT64_MAX ? award - 1 : award + 0x100000000LL, 11));
        Check(Err(alias) == WErr::Conflict, (std::string(name) + "/no-fingerprint-alias").c_str());
    };
    wideCase("pg/v16-kill-exp-u32max-plus-1", "wide1", 5010, 10, 0x100000000LL, 204, 4294967296LL - 4287384360LL);
    {
        uint64_t sum = 0;
        for (uint64_t L = 1; L < 1000; ++L) sum += 10 * L * L * L;
        wideCase("pg/v16-kill-exp-int64-max", "wide2", 5011, 11, INT64_MAX, 1000, int64_t(uint64_t(INT64_MAX) - sum));
    }
    // goldReward > UINT32_MAX stays refused in V16, nothing written.
    Check(Spawn(*s, a, 5012), "pg/kill-wide-gold-spawn");
    const std::string stg = Q1(c, "SELECT md5(string_agg(t::text, ';' ORDER BY t::text)) FROM (SELECT * FROM characters) t") +
                            Q1(c, "SELECT count(*) FROM world_kills");
    Check(Err(s->CommitKill(a.f, a.seq, Kill(12, 5012, hero, 1, 0x100000000LL))) == WErr::InvalidInput &&
              Q1(c, "SELECT md5(string_agg(t::text, ';' ORDER BY t::text)) FROM (SELECT * FROM characters) t") +
                      Q1(c, "SELECT count(*) FROM world_kills") == stg,
          "pg/v16-wide-gold-refused-nothing-written");
    // The DB CHECK rejects a malformed v16 receipt.
    Check(!c.Run("INSERT INTO world_kills(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq, legacy_v15,"
                 " level_after, exp_after, exp_applied, exp_capped, gold_after, data_version_after) VALUES (1, 9999, 1, 1, 1, 9999, 1, 0,"
                 " 1, NULL, 0, 0, 0, 0)"),
          "pg/check-rejects-malformed-v16-receipt");
    s->Release(a.f);
}

static const char* const kPgCases[] = {
    "pg/exp16-open-on-v15-refused-unchanged", "pg/exp16-open-on-fresh-refused-nothing-created", "pg/legacy-open-on-v16-refused",
    "pg/exp16-open-on-v16-accepted", "pg/exp16-open-disabled-trigger-refused", "pg/exp16-open-tampered-profile-refused",
    "pg/exp16-adopt-unfenced-refused", "pg/v15-legacy-kill-unchanged-outcome", "pg/legacy-receipt-replay-mustReload-no-after",
    "pg/fresh-v16-kill-after-equals-receipt", "pg/fresh-v16-kill-row-and-receipt-committed-together",
    "pg/v16-replay-mustReload-with-diagnostic-after", "pg/v16-kill-cap-int64-max", "pg/v16-negative-award-refused-nothing-written",
    "pg/check-rejects-malformed-v16-receipt", "pg/tamper-trigger-disabled", "pg/tamper-step-took-effect",
    "pg/legacy-wide-exp-refused-unchanged", "pg/v16-kill-exp-u32max-plus-1", "pg/v16-kill-exp-u32max-plus-1/no-fingerprint-alias",
    "pg/v16-kill-exp-int64-max", "pg/v16-kill-exp-int64-max/no-fingerprint-alias", "pg/v16-wide-gold-refused-nothing-written",
};

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    mmo::pg::testing::SetUncappedProfileOpenAllowed(true);  // R-07 L4: uncapped Exp16/Party17/party-authority fixture opens
    UnitTests();
#ifdef _WIN32
    char* env = nullptr;
    size_t envLen = 0;
    if (_dupenv_s(&env, &envLen, "MMO_PG_CONNINFO") == 0 && env) g_base = env;
    std::free(env);
#else
    const char* env = std::getenv("MMO_PG_CONNINFO");
    g_base = env ? env : "";
#endif
    if (g_base.empty()) {
        for (const char* n : kPgCases) std::printf("NOT TESTED: %s (MMO_PG_CONNINFO not set)\n", n);
        std::printf("exp16_pg_kill_tests: %d passed, %d failed; PG cases SKIPPED\n", g_pass, g_fail);
        return g_fail ? 1 : 77;
    }
    std::string e;
    g_admin = pg::Conn::Open(g_base, e);
    if (!g_admin) { std::printf("FAIL: cannot connect\n"); return 1; }
    TestMismatch();
    TestKills();
    int dropped = 0;
    for (const auto& s : g_schemas)
        if (g_admin->Run("DROP SCHEMA IF EXISTS " + s + " CASCADE")) ++dropped;
    Check(dropped == int(g_schemas.size()), "pg/cleanup-own-schemas-dropped");
    std::printf("exp16_pg_kill_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
