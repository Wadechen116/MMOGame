// R-33 regression: a top-level guarded WRITE scope must take the SQLite write lock up front (BEGIN IMMEDIATE), so a
// commit by another connection after this scope's cap-guard read can never turn the later write into an immediate
// SQLITE_BUSY / SQLITE_BUSY_SNAPSHOT (-> Error::Io). Deterministic: connection A is a capped store (its cap guard
// reads user_version, i.e. takes a read snapshot); a trace hook on A fires right before A's first write statement
// and makes connection B try to commit a row with busy_timeout 0.
//   fixed : A holds the write lock -> B gets SQLITE_BUSY in the hook, A's write succeeds, B commits afterwards.
//   old (deferred SAVEPOINT, mutant MMO_R33_MUTANT_DEFERRED): B commits in the hook, A's snapshot is stale and
//          A's write returns Io -> this test fails.
// Covered scopes: persist::Txn (AccountRepo::Create, CharacterRepo::Save via SaveCharacter, GuildRepo::Create) and
// SqliteGameStore's GuardedSavepoint (SaveCharacterAndCreateGuild). Plus a read scope stays deferred (B can commit).
// Usage: r33_txn_upgrade_tests <work dir>.
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "CappedOpen.h"
#include "DeployLock.h"
#include "Persistence.h"
#include "SqliteGameStore.h"
#include "sqlite3.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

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

static int g_fail = 0, g_pass = 0;
static void Check(bool ok, const std::string& name)
{
    if (ok) ++g_pass; else ++g_fail;
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", name.c_str());
    std::fflush(stdout);
}

struct Hook {
    sqlite3* b = nullptr;
    bool armed = false;
    bool fired = false;
    int bRc = -1;        // result of B's in-hook commit attempt
    bool bCommitted = false;
    std::string firstWrite;
};

static bool IsWrite(const char* sql)
{
    while (*sql == ' ' || *sql == '\n') ++sql;
    return !std::strncmp(sql, "INSERT", 6) || !std::strncmp(sql, "UPDATE", 6) || !std::strncmp(sql, "DELETE", 6);
}

static int OnTrace(unsigned type, void* ctx, void* p, void* x)
{
    auto* h = static_cast<Hook*>(ctx);
    if (type != SQLITE_TRACE_STMT || !h->armed || h->fired) return 0;
    (void)p;
    const char* sql = static_cast<const char*>(x);
    if (!sql || !IsWrite(sql)) return 0;
    h->fired = true;
    h->firstWrite = sql;
    sqlite3_busy_timeout(h->b, 0);
    h->bRc = sqlite3_exec(h->b, "BEGIN IMMEDIATE; INSERT INTO r33_side(v) VALUES(1); COMMIT;", nullptr, nullptr, nullptr);
    if (h->bRc == SQLITE_OK) h->bCommitted = true;
    else sqlite3_exec(h->b, "ROLLBACK", nullptr, nullptr, nullptr);
    return 0;
}

static std::string g_dir;
static int g_seq = 0;

struct Env {
    std::string path;
    std::unique_ptr<deploy::FileDeployLock> lock;
    std::unique_ptr<SqliteGameStore> store;
    sqlite3* b = nullptr;
    Hook hook;
    AccountId account = 0;
    CharacterId character = 0;
    ~Env() { store.reset(); if (b) sqlite3_close_v2(b); }
};

static bool Make(Env& e)
{
    e.path = g_dir + "/r33_" + std::to_string(++g_seq) + ".db";
    if (!Database::OpenAtVersionForTest(e.path, 14)) return false;
    {
        sqlite3* s = nullptr;
        if (sqlite3_open_v2(e.path.c_str(), &s, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) return false;
        const bool ok = sqlite3_exec(s, "CREATE TABLE r33_side(v INTEGER)", nullptr, nullptr, nullptr) == SQLITE_OK;
        sqlite3_close_v2(s);
        if (!ok) return false;
    }
    OpenRefusal why = OpenRefusal::Io;
    std::string detail;
    auto db = OpenCappedAcquire(e.path, CapPolicy{DbMode::V1, DbIdentity::Legacy(), false}, e.lock, why, detail);
    if (!db) { std::printf("  capped open failed: %s %s\n", ToString(why), detail.c_str()); return false; }
    e.store = SqliteGameStore::FromCapped(std::move(db), 1000);
    auto a = e.store->CreateAccount("seeduser", "password1");
    auto c = a ? e.store->CreateCharacter(a.value(), "Seed", 1) : Result<CharacterId>(Error::Io);
    if (!a || !c) return false;
    e.account = a.value();
    e.character = c.value();
    if (sqlite3_open_v2(e.path.c_str(), &e.b, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) return false;
    e.hook.b = e.b;
    sqlite3_trace_v2(e.store->Db().Handle(), SQLITE_TRACE_STMT, &OnTrace, &e.hook);
    return true;
}

static long long SideRows(sqlite3* b)
{
    sqlite3_stmt* s = nullptr;
    long long n = -1;
    if (sqlite3_prepare_v2(b, "SELECT count(*) FROM r33_side", -1, &s, nullptr) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW)
        n = sqlite3_column_int64(s, 0);
    sqlite3_finalize(s);
    return n;
}

// One write scope with a concurrent commit attempted between its guard read and its first write.
static void WriteCase(const std::string& name, const std::function<bool(Env&)>& op)
{
    Env e;
    if (!Make(e)) { Check(false, name + " fixture"); return; }
    e.hook.armed = true;
    const bool ok = op(e);
    e.hook.armed = false;
    Check(e.hook.fired, name + ": hook fired before the first write");
    Check(ok, name + ": write succeeds (no Io from a read->write upgrade)");
    Check(!e.hook.bCommitted && (e.hook.bRc & 0xff) == SQLITE_BUSY,
          name + ": write lock already held at first write (B got SQLITE_BUSY, rc=" + std::to_string(e.hook.bRc) + ")");
    if (!e.hook.bCommitted) {
        sqlite3_busy_timeout(e.b, 5000);
        Check(sqlite3_exec(e.b, "BEGIN IMMEDIATE; INSERT INTO r33_side(v) VALUES(1); COMMIT;", nullptr, nullptr, nullptr) == SQLITE_OK,
              name + ": B commits after A finished (lock released)");
    }
    Check(SideRows(e.b) == 1, name + ": exactly one B row");
    Check(!e.store->Db().OwnershipLost(), name + ": cap not tripped");
    Check(sqlite3_get_autocommit(e.store->Db().Handle()) != 0, name + ": A left no open transaction");
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: r33_txn_upgrade_tests <work dir>\n"); return 2; }
    g_dir = std::string(argv[1]) + "/r33_txn_upgrade_" + std::to_string(MMO_GETPID());
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir, ec);

    WriteCase("Txn AccountRepo::Create", [](Env& e) { return bool(e.store->CreateAccount("newuser", "password2")); });
    WriteCase("Txn CharacterRepo::Save", [](Env& e) {
        auto rec = e.store->LoadCharacter(e.character);  // read scope: hook ignores reads
        if (!rec) return false;
        auto r = rec.value();
        r.gold += 5;
        return bool(e.store->SaveCharacter(r));
    });
    WriteCase("Txn CharacterRepo::Create", [](Env& e) { return bool(e.store->CreateCharacter(e.account, "Other", 2)); });
    WriteCase("GuardedSavepoint SaveCharacterAndCreateGuild", [](Env& e) {
        auto rec = e.store->LoadCharacter(e.character);
        if (!rec) return false;
        return bool(e.store->SaveCharacterAndCreateGuild(rec.value(), "Guild"));
    });

    // Read scope stays deferred: another connection can still commit while A reads (no write lock taken).
    {
        Env e;
        if (!Make(e)) Check(false, "read fixture");
        else {
            sqlite3_trace_v2(e.store->Db().Handle(), 0, nullptr, nullptr);
            auto login = e.store->VerifyLogin("seeduser", "password1");
            Check(bool(login), "read scope: VerifyLogin ok");
            sqlite3_busy_timeout(e.b, 0);
            Check(sqlite3_exec(e.b, "BEGIN IMMEDIATE; INSERT INTO r33_side(v) VALUES(1); COMMIT;", nullptr, nullptr, nullptr) == SQLITE_OK,
                  "read scope left no write lock");
        }
    }

    std::printf("r33_txn_upgrade: %d passed, %d failed\n", g_pass, g_fail);
    if (g_fail == 0) fs::remove_all(g_dir, ec);
    return g_fail == 0 ? 0 : 1;
}
