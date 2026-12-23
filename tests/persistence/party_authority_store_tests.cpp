// SQLite PartyAuthorityStore (schema v14) contract tests (owner: Claude). Usage: party_authority_store_tests <scratch dir>
// Shared cases: party_authority_store_cases.h (also run against PostgreSQL by pg_world_store_tests).
#include "PartyAuthorityStore.h"

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>

using namespace mmo;
using namespace mmo::store;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#include "party_authority_store_cases.h"
#include "sqlite3.h"

static int64_t Scalar(sqlite3* h, const std::string& sql)
{
    sqlite3_stmt* s = nullptr;
    if (sqlite3_prepare_v2(h, sql.c_str(), -1, &s, nullptr) != SQLITE_OK) return INT64_MIN;
    const int64_t v = sqlite3_step(s) == SQLITE_ROW ? sqlite3_column_int64(s, 0) : INT64_MIN;
    sqlite3_finalize(s);
    return v;
}
static bool Exec(sqlite3* h, const std::string& sql) { return sqlite3_exec(h, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK; }
static void Clean(const std::string& path) { for (const char* s : {"", "-wal", "-shm"}) std::remove((path + s).c_str()); }

// A store that owns its own connection (a "reopened process").
struct Owned {
    std::unique_ptr<persist::Database> db;
    std::unique_ptr<PartyAuthorityStore> s;
};
static pa_cases::StorePtr OpenOwned(const std::string& path, partyauth::Config cfg)
{
    auto db = persist::Database::Open(path);
    if (!db.ok()) { std::printf("FAIL: open %s\n", path.c_str()); std::abort(); }
    auto o = std::make_shared<Owned>();
    o->db = std::move(db.value());
    o->s = std::make_unique<PartyAuthorityStore>(*o->db, mmo::persist::kRawHandleForTest, cfg);
    return pa_cases::StorePtr(o, o->s.get());
}

static void Run(const std::string& dir)
{
    const std::string path = dir + "/party_authority_test.db";
    Clean(path);
    {
        auto fx = persist::Database::Open(path);
        CHECK(fx.ok());
        if (!fx.ok()) return;
        CHECK(fx.value()->SchemaVersion() == 15);
        sqlite3* h = fx.value()->Handle();
        pa_cases::Hooks hk;
        hk.open = [&](partyauth::Config c) { return OpenOwned(path, c); };
        hk.exec = [h](const std::string& sql) { return Exec(h, sql); };
        hk.scalar = [h](const std::string& sql) { return Scalar(h, sql); };
        hk.dbNow = "CAST(unixepoch('subsec') * 1000 AS INTEGER)";
        hk.failInsert = [h](const std::string& table, bool on) {
            return on ? Exec(h, "CREATE TRIGGER pa_fail_" + table + " BEFORE INSERT ON " + table +
                                    " BEGIN SELECT RAISE(ABORT, 'party authority fixture'); END")
                      : Exec(h, "DROP TRIGGER pa_fail_" + table);
        };
        hk.silentSkip = [h](const std::string& table, const std::string& ev, bool on) {
            const std::string name = "pa_skip_" + table + "_" + ev;
            return on ? Exec(h, "CREATE TRIGGER " + name + " BEFORE " + ev + " ON " + table +
                                    " BEGIN SELECT RAISE(IGNORE); END")
                      : Exec(h, "DROP TRIGGER " + name);
        };
        pa_cases::Run(hk, 3000, 25);
    }
    Clean(path);
}

// v13 -> v14: an existing database (with characters) gains the empty party authority tables.
static void RunUpgradeV13(const std::string& dir)
{
    const std::string up = dir + "/party_authority_upgrade13.db";
    Clean(up);
    {
        auto v13 = persist::Database::OpenAtVersionForTest(up, 13);
        CHECK(v13.ok() && v13.value()->SchemaVersion() == 13);
        if (!v13.ok()) return;
        persist::AccountRepo acc(*v13.value(), 1000);
        persist::CharacterRepo chars(*v13.value());
        auto aid = acc.Create("partyupgrade", "password1");
        CHECK(aid.ok() && chars.Create(aid.value(), "Old13", 0).ok());
        CHECK(Scalar(v13.value()->Handle(), "SELECT COUNT(*) FROM sqlite_master WHERE name = 'party_auth_counters'") == 0);
    }
    {
        auto db = persist::Database::OpenAtVersionForTest(up, 15);
        CHECK(db.ok() && db.value()->SchemaVersion() == 15);
        if (db.ok()) {
            sqlite3* h = db.value()->Handle();
            CHECK(Scalar(h, "SELECT COUNT(*) FROM characters WHERE name = 'Old13'") == 1);
            PartyAuthorityStore S(*db.value(), mmo::persist::kRawHandleForTest);
            pa_cases::CheckUpgraded(S);
        }
        auto again = persist::Database::Open(up);  // idempotent reopen
        CHECK(again.ok() && again.value()->SchemaVersion() == 15);
    }
    Clean(up);
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = argc > 1 ? argv[1] : ".";
    Run(dir);
    RunUpgradeV13(dir);
    std::printf("party_authority_store_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 && g_pass > 0 ? 0 : 1;
}
