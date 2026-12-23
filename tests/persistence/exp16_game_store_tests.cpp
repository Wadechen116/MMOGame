// Schema16 step E3 (SQLite): the game store (SqliteGameStore / StoreFactory::OpenGameStore) on a schema-16 file under
// the Exp16 profile. Real files + real deploy-lock file locking (Windows / local FS). Usage: exp16_game_store_tests <dir>
// Fixtures in <dir>/exp16_gs_<pid>/, removed at the end. Prints PASS/FAIL lines and a summary.
//   open matrix   : Legacy/Exp16 x v15/v16, uncapped handle, tampered profile / contract, factory identity rules
//   round-trip    : level 1000 with exp UINT32_MAX, UINT32_MAX+1, 2^53+1, INT64_MAX (fenced save -> reload, raw row)
//   refusals      : level 0 / 1001, exp < 0 on save; REAL / TEXT exp rows on load; nothing changed
//   regression    : data_version StaleSnapshot, foreign fence / stale epoch refused, Legacy v15 unchanged
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "CappedOpen.h"
#include "DeployLock.h"
#include "Persistence.h"
#include "PersistenceService.h"
#include "SqliteGameStore.h"
#include "StoreFactory.h"
#include "sqlite3.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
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
using namespace mmo::persist;
namespace fs = std::filesystem;
using deploy::FileDeployLock;
using offline::OfflineStatus;
using store::ExperienceProfile;

static int g_pass = 0, g_fail = 0;
static void Check(bool ok, const std::string& name, const std::string& d = "")
{
    if (ok) ++g_pass; else ++g_fail;
    std::printf("%s: %s%s%s\n", ok ? "PASS" : "FAIL", name.c_str(), d.empty() ? "" : " -- ", d.c_str());
    std::fflush(stdout);
}

static std::string g_dir;
static int g_seq = 0;
static const std::string kId = "exp16_gs_instance_01";
static std::string NewPath(const std::string& tag) { return g_dir + "/" + tag + "_" + std::to_string(++g_seq) + ".db"; }
static std::string Bytes(const std::string& p)
{
    std::ifstream f(fs::u8path(p), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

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
    std::string Q1(const std::string& sql)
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
};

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
    const OfflineStatus s = x ? offline::InitFresh(p, *x, version, DbIdentity::Exact(kId), "exp16_game_store_tests", db) : OfflineStatus::Io;
    if (s != OfflineStatus::Ok) std::printf("  InitFresh %s failed: %s\n", tag.c_str(), offline::ToString(s));
    return p;
}
struct Capped {
    std::unique_ptr<FileDeployLock> lock;
    std::unique_ptr<Database> db;
    OpenRefusal why = OpenRefusal::None;
};
static Capped OpenCappedMode(const std::string& p, DbMode m, const std::string& id = kId)
{
    Capped c;
    std::string d;
    c.db = OpenCappedAcquire(p, CapPolicy{m, DbIdentity::Exact(id), false}, c.lock, c.why, d);
    return c;
}
static std::unique_ptr<SqliteGameStore> OpenExp16(const std::string& p, std::string& e)
{
    Capped c = OpenCappedMode(p, DbMode::V16);
    if (!c.db) { e = std::string("capped: ") + ToString(c.why); return nullptr; }
    return SqliteGameStore::OpenProfile(std::move(c.db), ExperienceProfile::Exp16, 1000, e, std::move(c.lock));
}
static store::StoreOptions Opt(ExperienceProfile p, const std::string& id = kId)
{
    store::StoreOptions o;
    o.experienceProfile = p;
    o.dbInstanceId = id;
    return o;
}

// ------------------------------------------------------------------------------------------------ open matrix --------
static void TestOpenMatrix()
{
    const std::string v15 = MakeFresh("m15", 15), v16 = MakeFresh("m16", 16);
    std::string e;
    const std::string b15 = Bytes(v15), b16 = Bytes(v16);
    Check(!b15.empty() && !b16.empty(), "fixtures/v15-v16-created");

    // Legacy x v15: unchanged (FromCapped, OpenProfile(Legacy), default Open, factory default).
    {
        Capped c = OpenCappedMode(v15, DbMode::V15);
        auto s = c.db ? SqliteGameStore::OpenProfile(std::move(c.db), ExperienceProfile::Legacy, 1000, e, std::move(c.lock)) : nullptr;
        Check(s && s->ExpProfile() == ExperienceProfile::Legacy && s->SchemaVersion() == 15, "open/legacy-x-v15-openprofile-accepted", e);
    }
    {
        Capped c = OpenCappedMode(v15, DbMode::V15);
        auto s = SqliteGameStore::FromCapped(std::move(c.db), 1000);
        Check(s && s->ExpProfile() == ExperienceProfile::Legacy, "open/legacy-x-v15-fromcapped-accepted");
    }
    {
        // R-07 L2: an IDENTIFIED v15 opens on the default Legacy route only with its trusted id (capped V15 Exact);
        // without the id the capped Legacy15 open refuses the identity row.
        store::StoreOptions o;
        o.dbInstanceId = kId;
        auto s = store::OpenGameStore(v15, 1000, o, e);
        Check(s && s->ExpProfile() == ExperienceProfile::Legacy && s->SchemaVersion() == 15, "open/legacy-x-v15-factory-accepted", e);
        auto n = store::OpenGameStore(v15, 1000, store::StoreOptions{}, e);
        Check(!n && e.find("IdentityMismatch") != std::string::npos, "open/legacy-x-identified-v15-factory-without-id-refused", e);
    }
    // Legacy x v16: refused everywhere, file unchanged.
    {
        auto s = SqliteGameStore::OpenUncappedForTest(v16, 1000);
        Check(!s && s.error() == Error::SchemaTooNew, "open/legacy-x-v16-default-open-SchemaTooNew", ToString(s.error()));
        auto f = store::OpenGameStore(v16, 1000, store::StoreOptions{}, e);
        Check(!f, "open/legacy-x-v16-factory-refused", e);
        Capped c = OpenCappedMode(v16, DbMode::V16);
        Check(c.db != nullptr, "open/v16-capped-handle-opens");
        auto p = SqliteGameStore::OpenProfile(std::move(c.db), ExperienceProfile::Legacy, 1000, e, std::move(c.lock));
        Check(!p && e.find("Legacy profile refused on schema 16") != std::string::npos, "open/legacy-x-v16-openprofile-refused", e);
        Capped c2 = OpenCappedMode(v16, DbMode::V16);
        Check(!SqliteGameStore::FromCapped(std::move(c2.db), 1000), "open/legacy-x-v16-fromcapped-refused");
    }
    Check(Bytes(v16) == b16, "open/legacy-x-v16-file-unchanged");
    // Exp16 x v15: refused (capped V16 BelowRequired; a V15 handle fails the validation), file unchanged.
    const std::string b15x = Bytes(v15);
    {
        Capped c = OpenCappedMode(v15, DbMode::V16);
        Check(!c.db && c.why == OpenRefusal::BelowRequired, "open/exp16-x-v15-capped-BelowRequired", ToString(c.why));
        Capped c15 = OpenCappedMode(v15, DbMode::V15);
        auto s = SqliteGameStore::OpenProfile(std::move(c15.db), ExperienceProfile::Exp16, 1000, e, std::move(c15.lock));
        Check(!s && e.find("not from OpenCapped(DbMode::V16)") != std::string::npos, "open/exp16-x-v15-handle-refused", e);
        auto f = store::OpenGameStore(v15, 1000, Opt(ExperienceProfile::Exp16), e);
        Check(!f && e.find("BelowRequired") != std::string::npos, "open/exp16-x-v15-factory-refused", e);
    }
    Check(Bytes(v15) == b15x, "open/exp16-x-v15-file-unchanged");
    // Exp16 x uncapped handle: refused (validation needs a V16 capped handle).
    {
        Capped c = OpenCappedMode(v15, DbMode::V15);
        c.db.reset();
        c.lock.reset();
        auto plain = Database::Open(v15);
        auto s = plain ? SqliteGameStore::OpenProfile(std::move(plain.value()), ExperienceProfile::Exp16, 1000, e) : nullptr;
        Check(!s && e.find("not from OpenCapped") != std::string::npos, "open/exp16-uncapped-handle-refused", e);
    }
    // Exp16 x v16: accepted (direct and factory); factory needs the exact identity.
    {
        auto s = OpenExp16(v16, e);
        Check(s && s->ExpProfile() == ExperienceProfile::Exp16 && s->SchemaVersion() == 16, "open/exp16-x-v16-accepted", e);
        s.reset();
        auto f = store::OpenGameStore(v16, 1000, Opt(ExperienceProfile::Exp16), e);
        Check(f && f->ExpProfile() == ExperienceProfile::Exp16 && f->SchemaVersion() == 16, "open/exp16-x-v16-factory-accepted", e);
        // A second process-local store on the same file (the world store) shares the deploy lock.
        auto w = store::OpenWorldStore(v16, Opt(ExperienceProfile::Exp16), e);
        Check(w != nullptr, "open/exp16-x-v16-factory-world-and-game-together", e);
        f.reset();
        Check(!Excl(v16), "open/world-lock-outlives-game-store");
        w.reset();
        Check(Excl(v16) != nullptr, "open/all-store-locks-released");
        auto noId = store::OpenGameStore(v16, 1000, Opt(ExperienceProfile::Exp16, ""), e);
        Check(!noId && e.find("db_instance_id") != std::string::npos, "open/exp16-factory-missing-identity-refused", e);
        auto badId = store::OpenGameStore(v16, 1000, Opt(ExperienceProfile::Exp16, "other_instance_99"), e);
        Check(!badId && e.find("IdentityMismatch") != std::string::npos, "open/exp16-factory-wrong-identity-refused", e);
    }
    (void)b15;

    // Tampered profile row (immutability trigger dropped, digest changed): refused at the capped open
    // (ProfileMismatch) AND by the shared validation on an already-open V16 handle.
    {
        const std::string t = MakeFresh("tprof", 16);
        Capped pre = OpenCappedMode(t, DbMode::V16);  // opened BEFORE the tamper: the validation itself must refuse
        Raw r(t);
        // Rebuilt by hand without its CHECKs / triggers, then the curve digest changed (DROP TABLE fires no trigger).
        const std::string m1 = r.Exec("CREATE TABLE p2 AS SELECT * FROM mmo_exp_profile; DROP TABLE mmo_exp_profile;"
                                      " ALTER TABLE p2 RENAME TO mmo_exp_profile;"
                                      " UPDATE mmo_exp_profile SET curve_sha256 = '00';");
        const bool tampered = m1.empty() && r.Q1("SELECT curve_sha256 FROM mmo_exp_profile") == "00" &&
                              r.Q1("SELECT count(*) FROM mmo_exp_profile") == "1";
        Check(tampered, "tamper/profile-tamper-took-effect", m1);
        Capped c = OpenCappedMode(t, DbMode::V16);
        Check(!c.db, "tamper/profile-capped-open-refused", ToString(c.why));
        auto s = pre.db ? SqliteGameStore::OpenProfile(std::move(pre.db), ExperienceProfile::Exp16, 1000, e, std::move(pre.lock)) : nullptr;
        Check(tampered && !s && e.find("Exp16 profile refused") != std::string::npos, "tamper/profile-openprofile-refused", e);
        auto f = store::OpenGameStore(t, 1000, Opt(ExperienceProfile::Exp16), e);
        Check(!f, "tamper/profile-factory-refused", e);
    }
    // Tampered v16 contract: one immutability trigger of the audit table dropped. The profile row is intact (the capped
    // open accepts it); the shared validation compares the full contract and refuses.
    {
        const std::string t = MakeFresh("tcon", 16);
        Capped pre = OpenCappedMode(t, DbMode::V16);
        Raw r(t);
        const std::string trig = r.Q1("SELECT name FROM sqlite_master WHERE type='trigger' AND tbl_name='mmo_exp16_migration' LIMIT 1");
        const std::string m = r.Exec("DROP TRIGGER " + trig);
        Check(m.empty() && trig != "<none>", "tamper/contract-trigger-dropped", trig + " " + m);
        auto s = pre.db ? SqliteGameStore::OpenProfile(std::move(pre.db), ExperienceProfile::Exp16, 1000, e, std::move(pre.lock)) : nullptr;
        Check(!s && e.find("differ from the canonical schema") != std::string::npos, "tamper/contract-openprofile-refused", e);
    }
    // A successful open cannot publish a handle whose read-only verification failed to end its transaction.
    {
        const std::string path = MakeFresh("rollback-deny", 16);
        Capped capped = OpenCappedMode(path, DbMode::V16);
        Check(capped.db != nullptr, "open/rollback-deny-capped-handle");
        if (capped.db) {
            sqlite3_set_authorizer(capped.db->Handle(), [](void*, int action, const char* a, const char*, const char*, const char*) {
                return action == SQLITE_TRANSACTION && a && std::string(a) == "ROLLBACK" ? SQLITE_DENY : SQLITE_OK;
            }, nullptr);
            auto refused = SqliteGameStore::OpenProfile(std::move(capped.db), ExperienceProfile::Exp16, 1000, e, std::move(capped.lock));
            Check(!refused && e.find("ROLLBACK failed") != std::string::npos, "open/rollback-denied-never-publishes-store", e);
        }
    }

}

// ------------------------------------------------------------------------------------------------ round trip ---------
struct Ctx {
    std::unique_ptr<SqliteGameStore> s;
    CharacterId id = 0;
    CharacterFence f;
};
static bool Setup(const std::string& p, const std::string& who, Ctx& c)
{
    std::string e;
    c.s = OpenExp16(p, e);
    if (!c.s) { std::printf("  open: %s\n", e.c_str()); return false; }
    auto a = c.s->CreateAccount("acc_" + who, "password1");
    if (!a) return false;
    auto ch = c.s->CreateCharacter(a.value(), who, 0);
    if (!ch) return false;
    c.id = ch.value();
    auto l = c.s->AcquireCharacterLease(c.id, store::NodeIdentity{7, 9}, 60000);
    if (!l) return false;
    c.f = CharacterFence{c.id, store::NodeIdentity{7, 9}, l.value().epoch};
    return true;
}

static void TestRoundTrip()
{
    const std::string p = MakeFresh("rt", 16);
    Ctx c;
    Check(Setup(p, "Rt16", c), "rt/setup");
    if (!c.s) return;
    {
        auto created = c.s->LoadCharacter(c.id);
        Check(created && created.value().level == 1 && created.value().exp == 0, "rt/created-level1-exp0");
        Raw r(p);
        Check(r.Q1("SELECT exp_curve_version FROM characters WHERE id=" + std::to_string(c.id)) == "16", "rt/created-row-curve16");
    }
    const struct { const char* name; int64_t exp; } cases[] = {
        {"UINT32_MAX", int64_t(0xffffffffll)},
        {"UINT32_MAX+1", int64_t(0x100000000ll)},
        {"2^53+1", int64_t((1ll << 53) + 1)},
        {"INT64_MAX", std::numeric_limits<int64_t>::max()},
    };
    for (const auto& k : cases) {
        auto cur = c.s->LoadCharacter(c.id);
        if (!cur) { Check(false, std::string("rt/") + k.name + "/load-before"); continue; }
        CharacterRecord rec = cur.value();
        rec.level = 1000;
        rec.exp = k.exp;
        rec.gold = 77;
        auto sv = c.s->SaveCharacter(rec, c.f);
        Check(sv.ok(), std::string("rt/") + k.name + "/fenced-save", ToString(sv.error()));
        auto back = c.s->LoadCharacter(c.id);
        Check(back && back.value().level == 1000 && back.value().exp == k.exp && back.value().dataVersion == rec.dataVersion,
              std::string("rt/") + k.name + "/reload-exact", back ? std::to_string(back.value().exp) : ToString(back.error()));
        Raw r(p);
        const std::string where = " FROM characters WHERE id=" + std::to_string(c.id);
        Check(r.Q1("SELECT exp" + where) == std::to_string(k.exp) && r.Q1("SELECT typeof(exp)" + where) == "integer" &&
                  r.Q1("SELECT level" + where) == "1000" && r.Q1("SELECT exp_curve_version" + where) == "16",
              std::string("rt/") + k.name + "/raw-row-exact-integer", r.Q1("SELECT exp" + where));
        auto list = c.s->ListCharacters(back ? back.value().accountId : 0);
        Check(list && list.value().size() == 1 && list.value()[0].exp == k.exp && list.value()[0].level == 1000,
              std::string("rt/") + k.name + "/list-exact");
    }
    // A fresh store on the same file (a restart) reads the last value exactly.
    c.s.reset();
    std::string e;
    auto again = OpenExp16(p, e);
    auto last = again ? again->LoadCharacter(c.id) : Result<CharacterRecord>(Error::Io);
    Check(last && last.value().exp == std::numeric_limits<int64_t>::max() && last.value().level == 1000, "rt/reopen-int64max-exact", e);
}

// ------------------------------------------------------------------------------------------------ refusals ----------
static void TestRefusals()
{
    const std::string p = MakeFresh("ref", 16);
    Ctx c;
    Check(Setup(p, "Ref16", c), "ref/setup");
    if (!c.s) return;
    CharacterRecord base = c.s->LoadCharacter(c.id).value();
    base.level = 1000;
    base.exp = 12345;
    Check(c.s->SaveCharacter(base, c.f).ok(), "ref/baseline-saved");
    Raw r(p);
    const std::string where = " FROM characters WHERE id=" + std::to_string(c.id);
    const std::string before = r.Q1("SELECT level || ':' || exp || ':' || data_version" + where);
    auto bad = [&](const char* name, int32_t level, int64_t exp) {
        CharacterRecord x = base;
        x.level = level;
        x.exp = exp;
        auto f = c.s->SaveCharacter(x, c.f);
        auto u = c.s->SaveCharacter(x);
        Check(!f && f.error() == Error::InvalidInput && !u && u.error() == Error::InvalidInput &&
                  r.Q1("SELECT level || ':' || exp || ':' || data_version" + where) == before,
              std::string("ref/save-") + name + "-InvalidInput-unchanged", ToString(f.error()));
    };
    bad("level0", 0, 1);
    bad("level1001", 1001, 1);
    bad("exp-1", 1000, -1);
    bad("exp-INT64_MIN", 1000, std::numeric_limits<int64_t>::min());
    // The DB CHECKs refuse what the store would never write: level 1001, exp < 0, exp_curve_version != 16.
    Check(!r.Exec("UPDATE characters SET level = 1001 WHERE id=" + std::to_string(c.id)).empty(), "ref/db-check-level1001");
    Check(!r.Exec("UPDATE characters SET exp = -1 WHERE id=" + std::to_string(c.id)).empty(), "ref/db-check-exp-negative");
    Check(!r.Exec("UPDATE characters SET exp_curve_version = 15 WHERE id=" + std::to_string(c.id)).empty(), "ref/db-check-curve15");
    // Values the CHECKs admit but that are not exact integers: Exp16 Load refuses them (no coercion / truncation).
    Check(r.Exec("UPDATE characters SET exp = 1.5 WHERE id=" + std::to_string(c.id)).empty() &&
              r.Q1("SELECT typeof(exp)" + where) == "real",
          "ref/real-exp-planted");
    std::string reopenError;
    Check(!OpenExp16(p, reopenError), "ref/reopen-real-exp-refused", reopenError);
    auto l1 = c.s->LoadCharacter(c.id);
    auto li1 = c.s->ListCharacters(base.accountId);
    Check(!l1 && l1.error() == Error::Io && !li1 && li1.error() == Error::Io, "ref/load-real-exp-refused", ToString(l1.error()));
    Check(r.Exec("UPDATE characters SET exp = 9.3e18 WHERE id=" + std::to_string(c.id)).empty() && r.Q1("SELECT typeof(exp)" + where) == "real",
          "ref/real-above-int64-exp-planted");
    auto l2 = c.s->LoadCharacter(c.id);
    Check(!l2 && l2.error() == Error::Io, "ref/load-real-above-int64-refused", ToString(l2.error()));
    Check(r.Exec("UPDATE characters SET exp = 'x' WHERE id=" + std::to_string(c.id)).empty() && r.Q1("SELECT typeof(exp)" + where) == "text",
          "ref/text-exp-planted");
    auto l3 = c.s->LoadCharacter(c.id);
    Check(!l3 && l3.error() == Error::Io, "ref/load-text-exp-refused", ToString(l3.error()));
    Check(r.Exec("UPDATE characters SET exp = 12345 WHERE id=" + std::to_string(c.id)).empty(), "ref/restore-integer");
    auto l4 = c.s->LoadCharacter(c.id);
    Check(l4 && l4.value().exp == 12345, "ref/load-integer-again");
}

// ------------------------------------------------------------------------------------------------ regression --------
static void TestFenceAndDataVersion()
{
    const std::string p = MakeFresh("dv", 16);
    Ctx c;
    Check(Setup(p, "Dv16", c), "dv/setup");
    if (!c.s) return;
    Raw r(p);
    const std::string where = " FROM characters WHERE id=" + std::to_string(c.id);
    CharacterRecord rec = c.s->LoadCharacter(c.id).value();
    rec.level = 1000;
    rec.exp = int64_t(0x100000000ll);
    Check(c.s->SaveCharacter(rec, c.f).ok() && r.Q1("SELECT data_version" + where) == std::to_string(rec.dataVersion),
          "dv/save-keeps-data_version");
    // A DB-side grant bumps data_version: an older snapshot is refused (StaleSnapshot), nothing written.
    Check(r.Exec("UPDATE characters SET data_version = data_version + 1 WHERE id=" + std::to_string(c.id)).empty(), "dv/bump");
    CharacterRecord stale = rec;
    stale.exp = 1;
    auto s1 = c.s->SaveCharacter(stale, c.f);
    Check(!s1 && s1.error() == Error::StaleSnapshot && r.Q1("SELECT exp" + where) == std::to_string(rec.exp), "dv/stale-snapshot-refused",
          ToString(s1.error()));
    auto fresh = c.s->LoadCharacter(c.id);
    Check(fresh && fresh.value().dataVersion == rec.dataVersion + 1, "dv/reload-new-data_version");
    // Fences: a stale epoch and a foreign owner are refused; nothing written.
    CharacterRecord ok = fresh.value();
    ok.exp = std::numeric_limits<int64_t>::max();
    CharacterFence staleEpoch = c.f;
    staleEpoch.epoch += 1;
    auto s2 = c.s->SaveCharacter(ok, staleEpoch);
    CharacterFence foreign = c.f;
    foreign.owner = store::NodeIdentity{8, 9};
    auto s3 = c.s->SaveCharacter(ok, foreign);
    Check(!s2 && !s3 && r.Q1("SELECT exp" + where) == std::to_string(rec.exp), "dv/bad-fence-refused-unchanged",
          std::string(ToString(s2.error())) + "/" + ToString(s3.error()));
    auto s4 = c.s->SaveCharacter(ok, c.f);
    Check(s4.ok() && r.Q1("SELECT exp" + where) == std::to_string(ok.exp), "dv/good-fence-saves-int64max");
    // Released lease: a fenced save is refused.
    Check(c.s->ReleaseCharacterLease(c.f).ok(), "dv/lease-released");
    auto s5 = c.s->SaveCharacter(ok, c.f);
    Check(!s5, "dv/save-after-release-refused", ToString(s5.error()));
}

static void TestLegacyUnchanged()
{
    // Legacy on v15 keeps the old SQL: a REAL exp is still coerced by sqlite3_column_int64 (pre-E3 behaviour, pinned).
    const std::string p = MakeFresh("leg", 15);
    std::string e;
    store::StoreOptions o;
    o.dbInstanceId = kId;  // R-07 L2: identified v15 fixture -> capped V15 Exact route
    auto s = store::OpenGameStore(p, 1000, o, e);
    Check(s != nullptr, "legacy/open", e);
    if (!s) return;
    auto a = s->CreateAccount("acc_leg", "password1");
    auto ch = a ? s->CreateCharacter(a.value(), "Leg15", 0) : Result<CharacterId>(Error::Io);
    Check(ch.ok(), "legacy/created");
    if (!ch) return;
    CharacterRecord rec = s->LoadCharacter(ch.value()).value();
    rec.level = 1000;
    rec.exp = int64_t(0x100000000ll);  // Legacy store never capped exp (GameServer bounds it); unchanged
    Check(s->SaveCharacter(rec).ok() && s->LoadCharacter(ch.value()).value().exp == rec.exp, "legacy/save-load-unchanged");
    Raw r(p);
    Check(r.Exec("UPDATE characters SET exp = 1.5 WHERE id=" + std::to_string(ch.value())).empty(), "legacy/real-planted");
    auto l = s->LoadCharacter(ch.value());
    Check(l && l.value().exp == 1, "legacy/real-exp-coerced-as-before");
}

// PersistenceService: the opened store must report the configured profile; Exp16 has no default (opener-less) path.
static void TestService()
{
    const std::string v15 = MakeFresh("svc15", 15), v16 = MakeFresh("svc16", 16);
    auto start = [](const std::string& url, ExperienceProfile cfgProfile, ExperienceProfile storeProfile, bool opener) {
        PersistenceService::Config cfg;
        cfg.dbPath = url;
        cfg.kdfIterations = 1000;
        cfg.ticketPurgeIntervalMs = 0;
        cfg.expProfile = cfgProfile;
        if (opener)
            cfg.opener = [url, storeProfile](std::string& e) -> std::unique_ptr<IGameStore> {
                store::StoreOptions o;
                o.experienceProfile = storeProfile;
                o.dbInstanceId = kId;
                return store::OpenGameStore(url, 1000, o, e);
            };
        return PersistenceService::Start(cfg);
    };
    auto a = start(v16, ExperienceProfile::Exp16, ExperienceProfile::Exp16, true);
    Check(a && a.value()->SchemaVersion() == 16, "svc/exp16-config-exp16-store-v16-started", a ? "" : ToString(a.error()));
    a = Error::Io;  // stop it
    auto b = start(v15, ExperienceProfile::Exp16, ExperienceProfile::Legacy, true);
    Check(!b && b.error() == Error::Io, "svc/exp16-config-legacy-store-refused", b ? "" : ToString(b.error()));
    auto c = start(v16, ExperienceProfile::Legacy, ExperienceProfile::Exp16, true);
    Check(!c && c.error() == Error::Io, "svc/legacy-config-exp16-store-refused", c ? "" : ToString(c.error()));
    auto d = start(v16, ExperienceProfile::Exp16, ExperienceProfile::Exp16, false);
    Check(!d && d.error() == Error::InvalidInput, "svc/exp16-without-opener-refused", d ? "" : ToString(d.error()));
    auto f = start(v15, ExperienceProfile::Legacy, ExperienceProfile::Legacy, false);
    // R-07 L2: no raw SqliteGameStore fallback any more: Legacy without an opener fails closed as well.
    Check(!f && f.error() == Error::InvalidInput, "svc/legacy-without-opener-refused", f ? "" : ToString(f.error()));
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) { std::printf("usage: exp16_game_store_tests <work dir>\n"); return 2; }
    g_dir = std::string(argv[1]) + "/exp16_gs_" + std::to_string(MMO_GETPID());
    std::error_code ec;
    fs::remove_all(fs::u8path(g_dir), ec);
    fs::create_directories(fs::u8path(g_dir), ec);
    TestOpenMatrix();
    TestRoundTrip();
    TestRefusals();
    TestFenceAndDataVersion();
    TestLegacyUnchanged();
    TestService();
    std::printf("exp16_game_store_tests: %d passed, %d failed\n", g_pass, g_fail);
    if (g_fail == 0) fs::remove_all(fs::u8path(g_dir), ec);
    return g_fail == 0 ? 0 : 1;
}
