// v15 phase 3 C3a tests (plan .claude/proposals/v15-phase3-c3-plan.md §1.1 S1..S13 + T-c3-s7-guard), SQLite only.
// Every formerly-unguarded autocommit site, run on a CAPPED handle after an out-of-band owner change, must refuse with
// OwnershipLost (persist::Error / store::WErr) and the sticky Database::OwnershipLost() flag, changing zero rows.
// Control: the same call on an identical fixture without the change succeeds.
// Two owner changes are exercised for every site:
//   ver: a V1 legacy handle (schema 14) whose schema version is bumped to 15 behind it;
//   id : a V15 identified handle whose identity row is replaced (owner drops the immutability triggers) behind it.
// Usage: c3a_autocommit_tests <work dir>. Fixtures live under <work dir>/c3a_autocommit_<pid>/, removed on success.
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "CappedOpen.h"
#include "DeployLock.h"
#include "IWorldStore.h"
#include "Persistence.h"
#include "SqliteGameStore.h"
#include "WorldStore.h"
#include "sqlite3.h"

#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <variant>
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

static int g_fail = 0, g_pass = 0;
static void Check(bool ok, const std::string& name, const std::string& detail = "")
{
    if (ok) { ++g_pass; std::printf("PASS: %s\n", name.c_str()); }
    else { ++g_fail; std::printf("FAIL: %s %s\n", name.c_str(), detail.c_str()); }
    std::fflush(stdout);
}

static std::string g_dir;
static int g_seq = 0;
static std::string NewPath(const std::string& tag) { return g_dir + "/" + tag + "_" + std::to_string(++g_seq) + ".db"; }

// Raw out-of-band connection: the new owner.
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
    std::string Text(const std::string& sql)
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

static const std::string kId = "c3a_db_instance_0001";
static const std::string kId2 = "c3a_db_instance_0002";
enum class Flip { None, Version, Identity };
static const char* FlipName(Flip f) { return f == Flip::None ? "control" : f == Flip::Version ? "ver" : "id"; }

// Rows the guarded writes could touch; compared before/after every flipped call.
static std::string Counts(Raw& r)
{
    return r.Text("SELECT (SELECT count(*) FROM accounts) || '/' || (SELECT count(*) FROM characters) || '/' ||"
                  " (SELECT count(*) FROM guilds) || '/' || (SELECT count(*) FROM guild_members) || '/' ||"
                  " (SELECT group_concat(password_hash || ':' || id) FROM accounts) || '/' ||"
                  " (SELECT group_concat(gold || ':' || data_version) FROM characters)");
}

// A capped store over a fresh fixture with one account ("seeduser"/"password1", KDF 1000) and one character ("Seed").
struct Fixture {
    std::string path;
    std::unique_ptr<FileDeployLock> lock;
    std::unique_ptr<SqliteGameStore> store;
    AccountId account = 0;
    CharacterId character = 0;
    CharacterRecord rec;  // loaded before any flip
    bool ok = false;
    Database& Db() { return store->Db(); }
};

static Fixture Make(Flip mode, const std::string& tag)
{
    Fixture f;
    f.path = NewPath(tag);
    CapPolicy pol;
    if (mode == Flip::Identity) {
        deploy::LockStatus st;
        std::string e;
        auto x = FileDeployLock::Acquire(f.path, deploy::LockMode::Exclusive, st, e);
        std::unique_ptr<Database> init;
        if (!x || offline::InitFresh(f.path, *x, 15, DbIdentity::Exact(kId), "c3a_autocommit_tests", init) != OfflineStatus::Ok)
            return f;
        pol = CapPolicy{DbMode::V15, DbIdentity::Exact(kId), false};
    } else {
        if (!Database::OpenAtVersionForTest(f.path, 14)) return f;
        pol = CapPolicy{DbMode::V1, DbIdentity::Legacy(), false};
    }
    OpenRefusal why = OpenRefusal::Io;
    std::string detail;
    auto db = OpenCappedAcquire(f.path, pol, f.lock, why, detail);
    if (!db) { std::printf("  capped open %s failed: %s %s\n", tag.c_str(), ToString(why), detail.c_str()); return f; }
    f.store = SqliteGameStore::FromCapped(std::move(db), 1000);
    auto a = f.store->CreateAccount("seeduser", "password1");
    auto c = a ? f.store->CreateCharacter(a.value(), "Seed", 1) : Result<CharacterId>(Error::Io);
    if (!a || !c) return f;
    f.account = a.value();
    f.character = c.value();
    auto rec = f.store->LoadCharacter(f.character);
    if (!rec) return f;
    f.rec = rec.value();
    f.ok = !f.Db().OwnershipLost();
    return f;
}

static bool DoFlip(Flip mode, const std::string& p)
{
    Raw r(p);
    if (mode == Flip::Version) return r.Exec("PRAGMA user_version = 15").empty();
    if (mode == Flip::Identity)
        return r.Exec("DROP TRIGGER mmo_db_identity_no_delete; DELETE FROM mmo_db_identity; "
                      "INSERT INTO mmo_db_identity VALUES(1, '" + kId2 + "', 'new_owner');").empty();
    return true;
}

// Outcome of one site call: Ok, or the error.
struct Out {
    bool ok = false;
    std::string err;  // "OwnershipLost", "Io", ...
};
template <typename T>
static Out FromP(const Result<T>& r) { return r ? Out{true, ""} : Out{false, ToString(r.error())}; }
static const char* WName(store::WErr e) { return e == store::WErr::OwnershipLost ? "OwnershipLost" : e == store::WErr::Io ? "Io" : "other"; }
template <typename T>
static Out FromW(const store::WResult<T>& r)
{
    return std::holds_alternative<T>(r) ? Out{true, ""} : Out{false, WName(std::get<store::WErr>(r))};
}

struct Site {
    const char* id;
    std::function<Out(Fixture&)> call;
};

static std::vector<Site> Sites()
{
    std::vector<Site> v;
    v.push_back({"S1-AccountRepo::Create", [](Fixture& f) { return FromP(f.store->CreateAccount("newuser", "password2")); }});
    v.push_back({"S2-AccountRepo::VerifyLogin", [](Fixture& f) { return FromP(f.store->VerifyLogin("seeduser", "password1")); }});
    v.push_back({"S4-CharacterRepo::Create",
                 [](Fixture& f) { return FromP(f.store->CreateCharacter(f.account, "Other", 2)); }});
    v.push_back({"S5-CharacterRepo::ListByAccount", [](Fixture& f) {
                     auto r = f.store->ListCharacters(f.account);
                     if (r && r.value().size() != 1) return Out{false, "wrong-count"};
                     return FromP(r);
                 }});
    v.push_back({"S6-GuildRepo::FindByCharacter", [](Fixture& f) {
                     auto r = f.store->FindGuildByCharacter(f.character);
                     if (!r && r.error() == Error::NotInGuild) return Out{true, ""};  // control: domain answer
                     return FromP(r);
                 }});
    v.push_back({"S7-SaveCharacterAndCreateGuild", [](Fixture& f) {
                     CharacterRecord c = f.rec;  // loaded before the flip: the call under test is the first to see it
                     c.gold += 777;
                     return FromP(f.store->SaveCharacterAndCreateGuild(c, "NewGuild"));
                 }});
    v.push_back({"S8-LookupCharacterIdByName", [](Fixture& f) {
                     auto r = f.store->LookupCharacterIdByName("Seed");
                     if (r && !r.value().found) return Out{false, "not-found"};
                     return FromP(r);
                 }});
    v.push_back({"S9-LookupCharacterNames", [](Fixture& f) {
                     auto r = f.store->LookupCharacterNames({f.character});
                     if (r && r.value().size() != 1) return Out{false, "wrong-count"};
                     return FromP(r);
                 }});
    v.push_back({"S10-LookupAppliedOp", [](Fixture& f) { return FromP(f.store->LookupAppliedOp(f.character, 42)); }});
    v.push_back({"S11-LookupTransferReceipt", [](Fixture& f) {
                     TransferId t{};
                     t[0] = 1;
                     return FromP(f.store->LookupTransferReceipt(t));
                 }});
    v.push_back({"S12-WorldStore::ReadEvents", [](Fixture& f) {
                     store::WorldStore w(f.Db(), mmo::persist::kRawHandleForTest);
                     return FromW(w.ReadEvents({1, 1, 1}, 0, 16));
                 }});
    v.push_back({"S13-WorldStore::ReadRegionHead", [](Fixture& f) {
                     store::WorldStore w(f.Db(), mmo::persist::kRawHandleForTest);
                     return FromW(w.ReadRegionHead({1, 1, 1}));
                 }});
    return v;
}

static void TestSites()
{
    for (const Site& s : Sites()) {
        for (Flip mode : {Flip::Version, Flip::Identity}) {
            const std::string base = std::string("T-c3a/") + s.id + "/" + FlipName(mode);
            // control: identical fixture, no owner change -> the call succeeds
            {
                Fixture f = Make(mode, "ctl");
                if (!f.ok) { Check(false, base + "/setup-control"); continue; }
                Out o = s.call(f);
                Check(o.ok && !f.Db().OwnershipLost(), base + "/control-no-flip-succeeds", o.err);
            }
            Fixture f = Make(mode, "flip");
            if (!f.ok) { Check(false, base + "/setup"); continue; }
            if (!DoFlip(mode, f.path)) { Check(false, base + "/flip-sql"); continue; }
            Raw r(f.path);
            const std::string before = Counts(r);
            Out o = s.call(f);
            const std::string after = Counts(r);
            Check(!o.ok && o.err == "OwnershipLost" && f.Db().OwnershipLost(), base + "/OwnershipLost",
                  "got " + (o.ok ? std::string("Ok") : o.err));
            Check(before == after, base + "/zero-rows-changed", before + " -> " + after);
        }
    }
}

// T-c3a-savepoint: the legacy (unfenced) SaveCharacterAndCreateGuild is ONE guarded transaction.
static void TestSavepoint()
{
    // control: no flip -> both rows commit atomically
    {
        Fixture f = Make(Flip::Version, "sp_ctl");
        if (!f.ok) { Check(false, "T-c3a-savepoint/setup-control"); return; }
        auto rec = f.store->LoadCharacter(f.character);
        CharacterRecord c = rec.value();
        c.gold = 1234;
        auto g = f.store->SaveCharacterAndCreateGuild(c, "Guild1");
        Raw r(f.path);
        Check(g.ok() && r.Text("SELECT gold FROM characters WHERE id=" + std::to_string(f.character)) == "1234" &&
                  r.Text("SELECT count(*) FROM guilds WHERE name='Guild1'") == "1" &&
                  r.Text("SELECT count(*) FROM guild_members WHERE character_id=" + std::to_string(f.character)) == "1",
              "T-c3a-savepoint/control-commits-both", g ? "" : ToString(g.error()));
    }
    // flipped identity -> zero rows, OwnershipLost
    {
        Fixture f = Make(Flip::Identity, "sp_flip");
        if (!f.ok) { Check(false, "T-c3a-savepoint/setup"); return; }
        CharacterRecord c = f.store->LoadCharacter(f.character).value();
        c.gold = 4321;
        DoFlip(Flip::Identity, f.path);
        Raw r(f.path);
        const std::string before = Counts(r);
        auto g = f.store->SaveCharacterAndCreateGuild(c, "Guild2");
        Check(!g && g.error() == Error::OwnershipLost && f.Db().OwnershipLost(), "T-c3a-savepoint/flip-OwnershipLost",
              g ? "Ok" : ToString(g.error()));
        Check(before == Counts(r) && r.Text("SELECT count(*) FROM guilds") == "0" &&
                  r.Text("SELECT gold FROM characters WHERE id=" + std::to_string(f.character)) == "0",
              "T-c3a-savepoint/flip-zero-rows", before + " -> " + Counts(r));
    }
    // atomicity control: the guild step fails (name taken) AFTER the character save -> the save rolls back too
    {
        Fixture f = Make(Flip::Version, "sp_atom");
        if (!f.ok) { Check(false, "T-c3a-savepoint/setup-atomicity"); return; }
        auto other = f.store->CreateCharacter(f.account, "Holder", 1);
        auto taken = other ? f.store->CreateGuild(other.value(), "Taken") : Result<GuildId>(Error::Io);
        CharacterRecord c = f.store->LoadCharacter(f.character).value();
        c.gold = 999;
        Raw r(f.path);
        const std::string before = Counts(r);
        auto g = f.store->SaveCharacterAndCreateGuild(c, "Taken");
        Check(taken.ok() && !g && g.error() == Error::NameTaken && before == Counts(r) &&
                  r.Text("SELECT gold FROM characters WHERE id=" + std::to_string(f.character)) == "0" &&
                  !f.Db().OwnershipLost(),
              "T-c3a-savepoint/atomicity-guild-failure-rolls-back-save",
              (g ? std::string("Ok") : ToString(g.error())) + " " + before + " -> " + Counts(r));
        // and the handle still works (no transaction left open by the failure path)
        c = f.store->LoadCharacter(f.character).value();
        c.gold = 5;
        auto g2 = f.store->SaveCharacterAndCreateGuild(c, "Fresh");
        Check(g2.ok() && r.Text("SELECT gold FROM characters WHERE id=" + std::to_string(f.character)) == "5",
              "T-c3a-savepoint/atomicity-handle-reusable");
    }
}

// S3: the best-effort rehash UPDATE runs in its own guarded scope; control proves it still upgrades the hash.
static void TestRehash()
{
    Fixture f = Make(Flip::Version, "rehash");
    if (!f.ok) { Check(false, "T-c3a/S3-rehash/setup"); return; }
    Raw r(f.path);
    const std::string h0 = r.Text("SELECT password_hash FROM accounts WHERE username='seeduser'");
    AccountRepo stronger(f.Db(), 2000);
    auto v = stronger.VerifyLogin("seeduser", "password1");
    const std::string h1 = r.Text("SELECT password_hash FROM accounts WHERE username='seeduser'");
    Check(v.ok() && h0 != h1 && !f.Db().OwnershipLost(), "T-c3a/S3-rehash/control-upgrades");
    // after a flip the login (S2 scope) refuses before any rehash write
    AccountRepo strongest(f.Db(), 3000);
    DoFlip(Flip::Version, f.path);
    auto v2 = strongest.VerifyLogin("seeduser", "password1");
    Check(!v2 && v2.error() == Error::OwnershipLost &&
              r.Text("SELECT password_hash FROM accounts WHERE username='seeduser'") == h1,
          "T-c3a/S3-rehash/flip-no-write");
}

// C3a.1: the rehash UPDATE is a compare-and-set on the hash that was verified; a hash changed concurrently between the
// read and the rehash Txn must survive, and the login still succeeds (benign no-op).
static void TestRehashCas()
{
    Fixture f = Make(Flip::None, "rehash_cas");
    if (!f.ok) { Check(false, "T-c3a/S3-rehash/cas-setup"); return; }
    Raw r(f.path);
    const std::string h0 = r.Text("SELECT password_hash FROM accounts WHERE username='seeduser'");
    const std::string concurrent = "concurrent-change-sentinel-hash";
    AccountRepo stronger(f.Db(), 2000);
    bool hookRan = false;
    stronger.SetBeforeRehashHookForTest([&] {
        hookRan = r.Exec("UPDATE accounts SET password_hash='" + concurrent + "' WHERE username='seeduser'").empty();
    });
    auto v = stronger.VerifyLogin("seeduser", "password1");
    const std::string h1 = r.Text("SELECT password_hash FROM accounts WHERE username='seeduser'");
    Check(hookRan && v.ok() && h1 == concurrent && h1 != h0 && !f.Db().OwnershipLost(),
          "T-c3a/S3-rehash/cas-concurrent-change-not-overwritten", "hook=" + std::to_string(hookRan) + " hash=" + h1);
}

int main(int argc, char** argv)
{
    const std::string base = argc > 1 ? argv[1] : ".";
    g_dir = base + "/c3a_autocommit_" + std::to_string(MMO_GETPID());
    std::error_code ec;
    fs::create_directories(fs::u8path(g_dir), ec);
    TestSites();
    TestSavepoint();
    TestRehash();
    TestRehashCas();
    std::printf("c3a_autocommit_tests: %d passed, %d failed\n", g_pass, g_fail);
    if (g_fail == 0) fs::remove_all(fs::u8path(g_dir), ec);
    else std::printf("kept fixtures in %s\n", g_dir.c_str());
    return g_fail == 0 ? 0 : 1;
}
