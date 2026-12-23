// Schema16 step D (SQLite): WorldStore ExperienceProfile + V16 CommitKill, mirroring exp16_pg_kill_tests (Codex 041).
// Needs real SQLite + deploy-lock file locking (Windows / local FS). Usage: exp16_sqlite_kill_tests <work dir>.
// Fixtures in <work dir>/exp16_kill_<pid>/, removed on pass. Prints PASS/FAIL lines and a summary.
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "CappedOpen.h"
#include "DeployLock.h"
#include "Exp16KillReceipt.h"
#include "Exp16Migration.h"
#include "Persistence.h"
#include "WorldStore.h"
#include "WorldStoreCommon.h"
#include "sqlite3.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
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
namespace fs = std::filesystem;
using deploy::FileDeployLock;
using offline::OfflineStatus;

static int g_pass = 0, g_fail = 0;
static void Check(bool ok, const std::string& name, const std::string& d = "")
{
    if (ok) ++g_pass; else ++g_fail;
    std::printf("%s: %s%s%s\n", ok ? "PASS" : "FAIL", name.c_str(), d.empty() ? "" : " -- ", d.c_str());
    std::fflush(stdout);
}
template <typename T> static bool Ok(const WResult<T>& r) { return std::holds_alternative<T>(r); }
template <typename T> static WErr Err(const WResult<T>& r) { return Ok(r) ? WErr::Ok : std::get<WErr>(r); }
template <typename T> static const T& V(const WResult<T>& r) { return std::get<T>(r); }

static std::string g_dir;
static int g_seq = 0;
static const std::string kId = "exp16_kill_instance_01";
static std::string NewPath(const std::string& tag) { return g_dir + "/" + tag + "_" + std::to_string(++g_seq) + ".db"; }

struct Raw {
    sqlite3* h = nullptr;
    explicit Raw(const std::string& p) { sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READWRITE, nullptr); sqlite3_busy_timeout(h, 5000); }
    ~Raw() { sqlite3_close_v2(h); }
    std::string Exec(const std::string& sql)
    {
        char* err = nullptr;
        int rc = sqlite3_exec(h, sql.c_str(), nullptr, nullptr, &err);
        std::string m = rc == SQLITE_OK ? "" : (err ? err : "error");
        sqlite3_free(err);
        return m;
    }
    std::string Dump(const std::string& sql)
    {
        sqlite3_stmt* s = nullptr;
        std::string out;
        if (sqlite3_prepare_v2(h, sql.c_str(), -1, &s, nullptr) != SQLITE_OK) return "<prepare failed>";
        while (sqlite3_step(s) == SQLITE_ROW) {
            for (int i = 0; i < sqlite3_column_count(s); ++i) {
                auto* t = reinterpret_cast<const char*>(sqlite3_column_text(s, i));
                out += (i ? "|" : "") + std::string(t ? t : "<null>");
            }
            out += "\n";
        }
        sqlite3_finalize(s);
        return out;
    }
};
static std::string Q1(sqlite3* h, const std::string& sql)
{
    sqlite3_stmt* s = nullptr;
    std::string out = "<none>";
    if (sqlite3_prepare_v2(h, sql.c_str(), -1, &s, nullptr) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW) {
        auto* t = reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
        out = t ? t : "<null>";
    }
    sqlite3_finalize(s);
    return out;
}

static std::unique_ptr<FileDeployLock> Excl(const std::string& p)
{
    deploy::LockStatus st;
    std::string e;
    return FileDeployLock::Acquire(p, deploy::LockMode::Exclusive, st, e);
}
static std::string MakeFresh(const std::string& tag, int version)
{
    const std::string p = NewPath(tag);
    auto x = Excl(p);
    std::unique_ptr<Database> db;
    const OfflineStatus s = x ? offline::InitFresh(p, *x, version, DbIdentity::Exact(kId), "exp16_sqlite_kill_tests", db) : OfflineStatus::Io;
    if (s != OfflineStatus::Ok) std::printf("  InitFresh %s failed: %s\n", tag.c_str(), offline::ToString(s));
    return p;
}
static bool UpgradeTo16(const std::string& p)
{
    auto x = Excl(p);
    std::unique_ptr<Database> db;
    if (!x || offline::OpenOffline(p, *x, db) != OfflineStatus::Ok) return false;
    offline::Exp16UpgradeReport rep;
    const OfflineStatus s = offline::MigrateV15ToV16(*db, p, *x, "exp16_sqlite_kill_tests", std::string(64, 'b'), &rep);
    if (s != OfflineStatus::Ok) std::printf("  upgrade: %s %s\n", offline::ToString(s), rep.detail.c_str());
    return s == OfflineStatus::Ok;
}
struct Capped {
    std::unique_ptr<FileDeployLock> lock;
    std::unique_ptr<Database> db;
};
static Capped OpenCappedMode(const std::string& p, DbMode m)
{
    Capped c;
    OpenRefusal why;
    std::string d;
    c.db = OpenCappedAcquire(p, CapPolicy{m, DbIdentity::Exact(kId), false}, c.lock, why, d);
    if (!c.db) std::printf("  capped open failed: %s %s\n", ToString(why), d.c_str());
    return c;
}
static int64_t NewChar(sqlite3* h, const std::string& name)
{
    if (sqlite3_exec(h, ("INSERT INTO accounts(username, password_hash) VALUES ('acc_" + name + "', 'x')").c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) return 0;
    const int64_t acc = sqlite3_last_insert_rowid(h);
    if (sqlite3_exec(h, ("INSERT INTO characters(account_id, name, class_id) VALUES (" + std::to_string(acc) + ", '" + name + "', 0)").c_str(),
                     nullptr, nullptr, nullptr) != SQLITE_OK)
        return 0;
    return sqlite3_last_insert_rowid(h);
}
struct Arena { Fence f; uint64_t seq = 0; uint64_t nextReq = 100; };
static bool TakeLease(WorldStore& s, Arena& a)
{
    a.f = Fence{RegionKey{1, 1, 1}, NodeIdentity{100, 1}, 0};
    auto l = s.Acquire(a.f.region, a.f.owner, 60000);
    if (!Ok(l)) return false;
    a.f.epoch = V(l).epoch;
    a.seq = V(l).committedSeq;
    return true;
}
static bool Spawn(WorldStore& s, Arena& a, uint64_t entity)
{
    EntityState mob{entity, 2, 1, 1, true, "hp=1"};
    auto r = s.Append(a.f, {9, a.nextReq++}, a.seq, {{0, 0, 10, "spawn"}}, {mob});
    if (!Ok(r)) return false;
    a.seq = V(r);
    return true;
}
static KillRequest Kill(uint64_t reqLo, uint64_t entity, int64_t killer, int64_t exp, int64_t gold)
{
    KillRequest k;
    k.request = {7, reqLo}; k.entityId = entity; k.generation = 1; k.killerCharacterId = killer;
    k.expReward = exp; k.goldReward = gold; k.eventPayload = "kill"; k.finalState = "hp=0";
    return k;
}
static std::string StateOf(sqlite3* h)
{
    return Q1(h, "SELECT group_concat(id || ',' || level || ',' || exp || ',' || gold || ',' || data_version, ';') FROM (SELECT * FROM characters ORDER BY id)") +
           "#" + Q1(h, "SELECT count(*) FROM world_kills") + "#" + Q1(h, "SELECT count(*) FROM world_events") + "#" +
           Q1(h, "SELECT group_concat(entity_id || ',' || alive || ',' || version, ';') FROM (SELECT * FROM world_entities ORDER BY entity_id)");
}

// ---------------- open / profile ----------------
static void TestOpen()
{
    std::string e;
    {
        const std::string p = MakeFresh("o15", 15);
        auto c = OpenCappedMode(p, DbMode::V15);
        auto s = c.db ? WorldStore::Open(*c.db, ExperienceProfile::Exp16, e) : nullptr;
        Check(c.db && !s && c.db->SchemaVersion() == 15 && Q1(c.db->Handle(), "SELECT count(*) FROM sqlite_schema WHERE name = 'mmo_exp_profile'") == "0",
              "s/exp16-open-on-v15-refused-unchanged", e);
        auto L = c.db ? WorldStore::Open(*c.db, ExperienceProfile::Legacy, e) : nullptr;
        Check(L && L->Profile() == ExperienceProfile::Legacy, "s/legacy-open-on-v15-accepted", e);
    }
    {
        const std::string p = NewPath("ofresh");
        auto d = Database::OpenAtVersionForTest(p, 0);
        auto s = d.ok() ? WorldStore::Open(*d.value(), ExperienceProfile::Exp16, e) : nullptr;
        Check(d.ok() && !s && Q1(d.value()->Handle(), "SELECT count(*) FROM sqlite_schema") == "0", "s/exp16-open-on-fresh-refused-nothing-created", e);
    }
    const std::string p16 = MakeFresh("o16", 16);
    {
        auto c = OpenCappedMode(p16, DbMode::V16);
        auto L = c.db ? WorldStore::Open(*c.db, ExperienceProfile::Legacy, e) : nullptr;
        Check(c.db && !L, "s/legacy-open-on-v16-refused", e);
        auto s = c.db ? WorldStore::Open(*c.db, ExperienceProfile::Exp16, e) : nullptr;
        Check(s && s->Profile() == ExperienceProfile::Exp16, "s/exp16-open-on-v16-accepted", e);
        // The plain (Legacy) constructor on a v16 handle fails closed: its world_kills INSERT lacks the marker.
        if (c.db) {
            WorldStore legacy(*c.db, mmo::persist::kRawHandleForTest);
            legacy.AllowUnfencedActorsForTests(true);
            const int64_t ch = NewChar(c.db->Handle(), "lc");
            Arena a;
            const bool fx = ch > 0 && TakeLease(legacy, a) && Spawn(legacy, a, 4001);
            const std::string before = StateOf(c.db->Handle());
            auto k = legacy.CommitKill(a.f, a.seq, Kill(1, 4001, ch, 10, 0));
            Check(fx && !Ok(k) && StateOf(c.db->Handle()) == before, "s/legacy-ctor-on-v16-kill-fails-closed-nothing-written",
                  Ok(k) ? "COMMITTED" : std::to_string(int(Err(k))));
            legacy.Release(a.f);
        }
    }
    {
        // Uncapped handle (offline) on a valid v16 file: refused.
        auto x = Excl(p16);
        std::unique_ptr<Database> db;
        const bool opened = x && offline::OpenOffline(p16, *x, db) == OfflineStatus::Ok;
        auto s = opened ? WorldStore::Open(*db, ExperienceProfile::Exp16, e) : nullptr;
        Check(opened && !s, "s/exp16-open-uncapped-handle-refused", e);
    }
    // Mutation controls: each tampering of the v16 contract (out of band, by the DB owner) refuses Exp16; restoring
    // the exact definition is accepted again.
    struct Mut { const char* name; const char* sql; const char* restore; };
    const Mut muts[] = {
        {"s/mut-drop-profile-no-insert-trigger", "DROP TRIGGER mmo_exp_profile_no_insert",
         "CREATE TRIGGER mmo_exp_profile_no_insert BEFORE INSERT ON mmo_exp_profile  WHEN (SELECT count(*) FROM mmo_exp_profile) > 0 BEGIN SELECT RAISE(ABORT, 'exp profile immutable'); END"},
        {"s/mut-drop-profile-no-update-trigger", "DROP TRIGGER mmo_exp_profile_no_update", nullptr},
        {"s/mut-drop-profile-no-delete-trigger", "DROP TRIGGER mmo_exp_profile_no_delete", nullptr},
        {"s/mut-drop-audit-no-update-trigger", "DROP TRIGGER mmo_exp16_migration_no_update", nullptr},
        {"s/mut-drop-guild-leader-trigger", "DROP TRIGGER trg_guild_leader_deleted", nullptr},
        {"s/mut-delete-profile-row", "DROP TRIGGER mmo_exp_profile_no_delete; DELETE FROM mmo_exp_profile", nullptr},
        {"s/mut-world_kills-without-check",
         "ALTER TABLE world_kills RENAME TO wk_old; CREATE TABLE world_kills (world_id INTEGER NOT NULL, entity_id INTEGER NOT NULL,"
         " generation INTEGER NOT NULL, killer_character_id INTEGER NOT NULL, request_hi INTEGER NOT NULL, request_lo INTEGER NOT NULL,"
         " seq INTEGER NOT NULL, legacy_v15 INTEGER NOT NULL, level_after INTEGER, exp_after INTEGER, exp_applied INTEGER,"
         " exp_capped INTEGER, gold_after INTEGER, data_version_after INTEGER, PRIMARY KEY (world_id, entity_id, generation));"
         " DROP TABLE wk_old", nullptr},
        {"s/mut-extra-index-on-world_kills", "CREATE INDEX ix_mut ON world_kills(seq)", "DROP INDEX ix_mut"},
    };
    for (const auto& m : muts) {
        const std::string p = MakeFresh("mut", 16);
        { Raw r(p); const std::string err = r.Exec(m.sql); if (!err.empty()) { Check(false, std::string(m.name) + "-setup", err); continue; } }
        {
            auto c = OpenCappedMode(p, DbMode::V16);
            auto s = c.db ? WorldStore::Open(*c.db, ExperienceProfile::Exp16, e) : nullptr;
            // Refused either by the capped open itself (profile check) or by WorldStore::Open.
            Check(!s, m.name, e);
        }
        if (m.restore) {
            { Raw r(p); r.Exec(m.restore); }
            auto c = OpenCappedMode(p, DbMode::V16);
            auto s = c.db ? WorldStore::Open(*c.db, ExperienceProfile::Exp16, e) : nullptr;
            Check(s != nullptr, std::string(m.name) + "-restored-accepted", e);
        }
    }
}

// ---------------- kills ----------------
static void TestKills()
{
    std::string e;
    const std::string p = MakeFresh("kill", 15);
    int64_t hero = 0, rich = 0, broke = 0;
    Arena a;
    KillRequest legacyKill;
    {
        auto c = OpenCappedMode(p, DbMode::V15);
        auto L = c.db ? WorldStore::Open(*c.db, ExperienceProfile::Legacy, e) : nullptr;
        if (!L) { Check(false, "s/kill-legacy-store-open", e); return; }
        L->AllowUnfencedActorsForTests(true);
        hero = NewChar(c.db->Handle(), "hero");
        rich = NewChar(c.db->Handle(), "rich");
        broke = NewChar(c.db->Handle(), "broke");
        Check(hero > 0 && rich > 0 && broke > 0 && TakeLease(*L, a) && Spawn(*L, a, 5001), "s/kill-v15-fixture");
        legacyKill = Kill(1, 5001, hero, 50, 30);
        auto ko = L->CommitKill(a.f, a.seq, legacyKill);
        Check(Ok(ko) && !V(ko).replayed && !V(ko).after && !V(ko).mustReload, "s/v15-legacy-kill-unchanged-outcome");
        if (Ok(ko)) a.seq = V(ko).seq;
        // Legacy domain unchanged (Codex 046): a wide EXP award (UINT32_MAX + 1) is refused before any write.
        const std::string before15 = StateOf(c.db->Handle());
        const bool sp = Spawn(*L, a, 5009);
        const std::string afterSpawn = StateOf(c.db->Handle());
        Check(sp && before15 != afterSpawn && Err(L->CommitKill(a.f, a.seq, Kill(9, 5009, hero, 0x100000000LL, 0))) == WErr::InvalidInput &&
                  StateOf(c.db->Handle()) == afterSpawn,
              "s/legacy-wide-exp-refused-unchanged");
        // Control: the same Legacy store still accepts the UINT32_MAX boundary award on that entity.
        const int64_t lbc = NewChar(c.db->Handle(), "legacyb");  // separate killer: hero stays low-level for later cases
        auto lb = L->CommitKill(a.f, a.seq, Kill(90, 5009, lbc, 0xffffffffLL, 0));
        Check(lbc > 0 && Ok(lb) && !V(lb).replayed &&
                  Q1(c.db->Handle(), "SELECT exp FROM characters WHERE id = " + std::to_string(lbc)) == "4294967295",
              "s/legacy-u32max-exp-accepted-control");
        if (Ok(lb)) a.seq = V(lb).seq;
        // Reset the control killer: L1 with UINT32_MAX exp is not a valid legacy progress state for the v16 upgrade.
        sqlite3_exec(c.db->Handle(), ("UPDATE characters SET exp = 0 WHERE id = " + std::to_string(lbc)).c_str(), nullptr, nullptr, nullptr);
        L->Release(a.f);
    }
    Check(UpgradeTo16(p), "s/kill-fixture-upgraded");
    auto c = OpenCappedMode(p, DbMode::V16);
    auto s = c.db ? WorldStore::Open(*c.db, ExperienceProfile::Exp16, e) : nullptr;
    if (!s) { Check(false, "s/kill-exp16-open", e); return; }
    s->AllowUnfencedActorsForTests(true);
    sqlite3* h = c.db->Handle();
    Check(Q1(h, "SELECT legacy_v15 || ',' || ifnull(level_after, 'N') FROM world_kills WHERE entity_id = 5001") == "1,N", "s/v15-receipt-marked-legacy");
    Check(TakeLease(*s, a), "s/kill-exp16-lease");
    auto lr = s->CommitKill(a.f, a.seq, legacyKill);
    Check(Ok(lr) && V(lr).replayed && V(lr).mustReload && !V(lr).after, "s/legacy-receipt-replay-mustReload-no-after");

    // Fresh v16 kill.
    sqlite3_stmt* st = nullptr;
    sqlite3_prepare_v2(h, "SELECT level, exp, gold, data_version FROM characters WHERE id = ?1", -1, &st, nullptr);
    sqlite3_bind_int64(st, 1, hero);
    sqlite3_step(st);
    const Exp16KillReceipt::PreKill pk{sqlite3_column_int64(st, 0), sqlite3_column_int64(st, 1), sqlite3_column_int64(st, 2), sqlite3_column_int64(st, 3)};
    sqlite3_finalize(st);
    const auto want = Exp16KillReceipt::Compute(Exp16Migration::BuildNewCurve(), pk, 5000, 7);
    Check(want && want.after.levelAfter > pk.level, "s/receipt-oracle-levels-up", std::to_string(pk.level) + "/" + std::to_string(pk.exp));
    Check(Spawn(*s, a, 5002), "s/kill-v16-spawn");
    const KillRequest k = Kill(2, 5002, hero, 5000, 7);
    auto ko = s->CommitKill(a.f, a.seq, k);
    const bool fresh = Ok(ko) && !V(ko).replayed && !V(ko).mustReload && V(ko).after && want &&
                       V(ko).after->levelAfter == want.after.levelAfter && V(ko).after->expAfter == want.after.expAfter &&
                       V(ko).after->expApplied == want.after.expApplied && V(ko).after->expCapped == want.after.expCapped &&
                       V(ko).after->goldAfter == want.after.goldAfter && V(ko).after->dataVersionAfter == want.after.dataVersionAfter &&
                       V(ko).characterDataVersion == want.after.dataVersionAfter;
    Check(fresh, "s/fresh-v16-kill-after-equals-receipt");
    if (Ok(ko)) a.seq = V(ko).seq;
    const auto& w = want.after;
    Check(Q1(h, "SELECT level || ',' || exp || ',' || gold || ',' || data_version FROM characters WHERE id = " + std::to_string(hero)) ==
                  std::to_string(w.levelAfter) + "," + std::to_string(w.expAfter) + "," + std::to_string(w.goldAfter) + "," + std::to_string(w.dataVersionAfter) &&
              Q1(h, "SELECT legacy_v15 || ',' || level_after || ',' || exp_after || ',' || exp_applied || ',' || exp_capped || ',' ||"
                    " gold_after || ',' || data_version_after FROM world_kills WHERE entity_id = 5002") ==
                  "0," + std::to_string(w.levelAfter) + "," + std::to_string(w.expAfter) + "," + std::to_string(w.expApplied) + "," +
                      std::to_string(w.expCapped) + "," + std::to_string(w.goldAfter) + "," + std::to_string(w.dataVersionAfter),
          "s/fresh-v16-kill-row-and-receipt-committed-together");
    const std::string afterFresh = StateOf(h);
    auto kr = s->CommitKill(a.f, a.seq - 1, k);
    Check(Ok(kr) && V(kr).replayed && V(kr).mustReload && V(kr).after && V(kr).after->expAfter == w.expAfter && StateOf(h) == afterFresh,
          "s/v16-replay-mustReload-with-diagnostic-after-nothing-written");

    // Cap at INT64_MAX: L1000 near the cap.
    sqlite3_exec(h, ("UPDATE characters SET level = 1000, exp = 9223372036854775800 WHERE id = " + std::to_string(rich)).c_str(), nullptr, nullptr, nullptr);
    Check(Spawn(*s, a, 5003), "s/kill-cap-spawn");
    auto kc = s->CommitKill(a.f, a.seq, Kill(3, 5003, rich, 100, 0));
    Check(Ok(kc) && V(kc).after && V(kc).after->levelAfter == 1000 && V(kc).after->expAfter == INT64_MAX &&
              V(kc).after->expApplied == 7 && V(kc).after->expCapped == 1 &&
              Q1(h, "SELECT exp FROM characters WHERE id = " + std::to_string(rich)) == "9223372036854775807",
          "s/v16-kill-cap-int64-max");
    if (Ok(kc)) a.seq = V(kc).seq;
    // Gold cap u32.
    sqlite3_exec(h, ("UPDATE characters SET gold = 4294967290 WHERE id = " + std::to_string(broke)).c_str(), nullptr, nullptr, nullptr);
    Check(Spawn(*s, a, 5006), "s/kill-gold-spawn");
    auto kg = s->CommitKill(a.f, a.seq, Kill(6, 5006, broke, 1, 100));
    Check(Ok(kg) && V(kg).after && V(kg).after->goldAfter == 4294967295LL, "s/v16-kill-gold-cap-u32");
    if (Ok(kg)) a.seq = V(kg).seq;

    // Wide EXP awards (Codex 046, mirrors the PG cases): V16 accepts 0..INT64_MAX; gold stays 0..UINT32_MAX. Fresh
    // L1 / exp 0 killers, so the expected values are independent of Compute: 10*L^3 thresholds, sum(1..203) = 4287384360.
    auto wideCase = [&](const char* name, const char* tag, uint64_t ent, uint64_t req, int64_t award, int64_t wantLevel, int64_t wantExp) {
        const int64_t w = NewChar(h, tag);
        if (!Spawn(*s, a, ent) || w <= 0) { Check(false, name, "fixture"); return; }
        sqlite3_stmt* ps = nullptr;
        sqlite3_prepare_v2(h, "SELECT level, exp, gold, data_version FROM characters WHERE id = ?1", -1, &ps, nullptr);
        sqlite3_bind_int64(ps, 1, w);
        sqlite3_step(ps);
        const Exp16KillReceipt::PreKill pre{sqlite3_column_int64(ps, 0), sqlite3_column_int64(ps, 1), sqlite3_column_int64(ps, 2), sqlite3_column_int64(ps, 3)};
        sqlite3_finalize(ps);
        const auto oracle = Exp16KillReceipt::Compute(Exp16Migration::BuildNewCurve(), pre, award, 11);
        auto r = s->CommitKill(a.f, a.seq, Kill(req, ent, w, award, 11));
        bool ok = pre.level == 1 && pre.exp == 0 && Ok(r) && !V(r).replayed && !V(r).mustReload && V(r).after && oracle &&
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
        ok = ok && Q1(h, "SELECT level || ',' || exp || ',' || gold || ',' || data_version FROM characters WHERE id = " + std::to_string(w)) == row &&
             Q1(h, "SELECT legacy_v15 || ',' || level_after || ',' || exp_after || ',' || exp_applied || ',' || exp_capped || ',' ||"
                   " gold_after || ',' || data_version_after FROM world_kills WHERE entity_id = " + std::to_string(ent)) ==
                 "0," + std::to_string(wantLevel) + "," + std::to_string(wantExp) + "," + std::to_string(award) + ",0," +
                     std::to_string(pre.gold + 11) + "," + std::to_string(pre.dataVersion + 1);
        Check(ok, name, row);
        // Same request id, different wide award: the full-I64 fingerprint must not alias -> Conflict, not a replay,
        // and nothing written.
        const std::string st0 = StateOf(h);
        auto alias = s->CommitKill(a.f, a.seq - 1, Kill(req, ent, w, award == INT64_MAX ? award - 1 : award + 0x100000000LL, 11));
        Check(Err(alias) == WErr::Conflict && StateOf(h) == st0, std::string(name) + "/no-fingerprint-alias",
              Ok(alias) ? "REPLAYED" : std::to_string(int(Err(alias))));
        // Control: the identical request is a replay (so the Conflict above comes from the award alone).
        auto same = s->CommitKill(a.f, a.seq - 1, Kill(req, ent, w, award, 11));
        Check(Ok(same) && V(same).replayed && V(same).mustReload && StateOf(h) == st0, std::string(name) + "/identical-request-replays-control");
    };
    wideCase("s/v16-kill-exp-u32max-plus-1", "wide1", 5010, 10, 0x100000000LL, 204, 4294967296LL - 4287384360LL);
    {
        uint64_t sum = 0;
        for (uint64_t L = 1; L < 1000; ++L) sum += 10 * L * L * L;
        wideCase("s/v16-kill-exp-int64-max", "wide2", 5011, 11, INT64_MAX, 1000, int64_t(uint64_t(INT64_MAX) - sum));
    }
    Check(4294967296LL - 4287384360LL == 7582936, "s/wide1-expected-exp-is-7582936");
    // goldReward > UINT32_MAX stays refused in V16, nothing written.
    {
        Check(Spawn(*s, a, 5012), "s/kill-wide-gold-spawn");
        const std::string stg = StateOf(h);
        Check(Err(s->CommitKill(a.f, a.seq, Kill(12, 5012, hero, 1, 0x100000000LL))) == WErr::InvalidInput && StateOf(h) == stg,
              "s/v16-wide-gold-refused-nothing-written");
    }
    // Mutation controls on the fingerprint / bound (pure, no store): the Legacy default bound refuses the wide award
    // (so the Exp16 path admits it only through the explicit INT64_MAX bound); the I64 fingerprint distinguishes
    // award vs award + 2^32 and INT64_MAX vs INT64_MAX - 1; INT64_MAX does not widen gold.
    {
        std::string f1, f2, f3, f4, f5;
        const KillRequest kw = Kill(12, 5012, hero, 0x100000000LL, 0);
        Check(mmo::store::detail::KillFp(a.f, kw, f1) == WErr::InvalidInput && mmo::store::detail::KillFp(a.f, kw, f1, Exp16KillReceipt::kI64Max) == WErr::Ok,
              "s/mut-default-bound-refuses-wide-exp");
        Check(mmo::store::detail::KillFp(a.f, Kill(12, 5012, hero, 0, 0), f2, Exp16KillReceipt::kI64Max) == WErr::Ok && f1 != f2,
              "s/mut-fp-award-vs-award-plus-2^32-differ");
        Check(mmo::store::detail::KillFp(a.f, Kill(12, 5012, hero, INT64_MAX, 0), f3, Exp16KillReceipt::kI64Max) == WErr::Ok &&
                  mmo::store::detail::KillFp(a.f, Kill(12, 5012, hero, INT64_MAX - 1, 0), f4, Exp16KillReceipt::kI64Max) == WErr::Ok && f3 != f4,
              "s/mut-fp-int64max-vs-minus-1-differ");
        Check(mmo::store::detail::KillFp(a.f, Kill(12, 5012, hero, 1, 0x100000000LL), f5, Exp16KillReceipt::kI64Max) == WErr::InvalidInput &&
                  mmo::store::detail::KillFp(a.f, Kill(12, 5012, hero, 1, 0xffffffffLL), f5, Exp16KillReceipt::kI64Max) == WErr::Ok,
              "s/mut-i64-exp-bound-does-not-widen-gold");
    }

    // Request-side refusal: InvalidInput, nothing written.
    Check(Spawn(*s, a, 5004), "s/kill-neg-spawn");
    std::string before = StateOf(h);
    Check(Err(s->CommitKill(a.f, a.seq, Kill(4, 5004, hero, -1, 0))) == WErr::InvalidInput && StateOf(h) == before,
          "s/v16-negative-award-refused-nothing-written");
    Check(Err(s->CommitKill(a.f, a.seq, Kill(40, 5004, hero, 1, -1))) == WErr::InvalidInput && StateOf(h) == before,
          "s/v16-negative-gold-reward-refused-nothing-written");
    // Stored-state refusal: Conflict, nothing written (gold above u32; data_version at INT64_MAX; text exp).
    sqlite3_exec(h, ("UPDATE characters SET gold = 4294967296 WHERE id = " + std::to_string(broke)).c_str(), nullptr, nullptr, nullptr);
    before = StateOf(h);
    Check(Err(s->CommitKill(a.f, a.seq, Kill(41, 5004, broke, 1, 0))) == WErr::Conflict && StateOf(h) == before,
          "s/v16-stored-gold-outside-domain-Conflict-nothing-written");
    sqlite3_exec(h, ("UPDATE characters SET gold = 0, data_version = 9223372036854775807 WHERE id = " + std::to_string(broke)).c_str(), nullptr, nullptr, nullptr);
    before = StateOf(h);
    Check(Err(s->CommitKill(a.f, a.seq, Kill(42, 5004, broke, 1, 0))) == WErr::Conflict && StateOf(h) == before,
          "s/v16-stored-dv-max-Conflict-nothing-written");
    sqlite3_exec(h, ("UPDATE characters SET data_version = 0, exp = 'abc' WHERE id = " + std::to_string(broke)).c_str(), nullptr, nullptr, nullptr);
    before = StateOf(h);
    Check(Err(s->CommitKill(a.f, a.seq, Kill(43, 5004, broke, 1, 0))) == WErr::Conflict && StateOf(h) == before,
          "s/v16-stored-text-exp-Conflict-nothing-written");
    sqlite3_exec(h, ("UPDATE characters SET exp = 0 WHERE id = " + std::to_string(broke)).c_str(), nullptr, nullptr, nullptr);

    // Mutation control: a writer that changes the row after the guarded UPDATE (AFTER trigger) -> Io, rollback.
    const int trc = sqlite3_exec(h, "CREATE TEMP TRIGGER mut_gold AFTER UPDATE OF exp ON main.characters BEGIN UPDATE characters SET gold = gold + 1 WHERE id = NEW.id; END",
                 nullptr, nullptr, nullptr);
    Check(trc == SQLITE_OK, "s/mut-temp-trigger-created", sqlite3_errmsg(h));
    before = StateOf(h);
    auto km = s->CommitKill(a.f, a.seq, Kill(44, 5004, hero, 1, 0));
    Check(Err(km) == WErr::Io && StateOf(h) == before, "s/mut-row-differs-from-receipt-Io-rollback", Ok(km) ? "COMMITTED" : std::to_string(int(Err(km))));
    sqlite3_exec(h, "DROP TRIGGER temp.mut_gold", nullptr, nullptr, nullptr);
    // Control: same request now commits.
    auto kok = s->CommitKill(a.f, a.seq, Kill(44, 5004, hero, 1, 0));
    Check(Ok(kok) && !V(kok).replayed && V(kok).after, "s/mut-control-same-request-commits-after-removal");
    if (Ok(kok)) a.seq = V(kok).seq;

    // The table CHECK rejects a malformed v16 receipt.
    Check(sqlite3_exec(h, "INSERT INTO world_kills(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq, legacy_v15,"
                          " level_after, exp_after, exp_applied, exp_capped, gold_after, data_version_after) VALUES (1, 9999, 1, 1, 1, 9999, 1, 0,"
                          " 1, NULL, 0, 0, 0, 0)", nullptr, nullptr, nullptr) != SQLITE_OK,
          "s/check-rejects-malformed-v16-receipt");
    // A replay whose stored receipt row is missing: mustReload, after = nullopt.
    sqlite3_exec(h, "DELETE FROM world_kills WHERE entity_id = 5002", nullptr, nullptr, nullptr);
    auto km2 = s->CommitKill(a.f, a.seq, k);
    Check(Ok(km2) && V(km2).replayed && V(km2).mustReload && !V(km2).after, "s/replay-missing-receipt-row-mustReload-no-after");
    s->Release(a.f);
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    {
        KillOutcome legacy{true, 7, 0};
        Check(legacy.replayed && legacy.seq == 7 && legacy.characterDataVersion == 0 && !legacy.after && !legacy.mustReload,
              "unit/KillOutcome-legacy-construction-defaults");
    }
    const std::string base = argc > 1 ? argv[1] : ".";
    g_dir = base + "/exp16_kill_" + std::to_string(MMO_GETPID());
    std::error_code ec;
    fs::create_directories(fs::u8path(g_dir), ec);
    TestOpen();
    TestKills();
    std::printf("exp16_sqlite_kill_tests: %d passed, %d failed\n", g_pass, g_fail);
    if (g_fail == 0) fs::remove_all(fs::u8path(g_dir), ec);
    else std::printf("kept fixtures in %s\n", g_dir.c_str());
    return g_fail == 0 ? 0 : 1;
}
