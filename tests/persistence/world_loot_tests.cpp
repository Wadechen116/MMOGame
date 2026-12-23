// Loot windows (schema v13) of the SQLite WorldStore (owner: Claude). Usage: world_loot_tests <scratch dir>
// Shared cases: world_loot_cases.h (also run against PostgreSQL by pg_world_store_tests).
#include "WorldStore.h"

#include <cstdint>
#include <cstdio>
#include <string>

using namespace mmo;
using namespace mmo::store;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#include "world_loot_cases.h"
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

static void Run(const std::string& dir)
{
    const std::string path = dir + "/world_loot_test.db";
    Clean(path);
    {
        auto dbA = persist::Database::Open(path);
        auto dbB = persist::Database::Open(path);
        CHECK(dbA.ok() && dbB.ok());
        if (!dbA.ok() || !dbB.ok()) return;
        CHECK(dbA.value()->SchemaVersion() == 15);
        WorldStore A(*dbA.value(), mmo::persist::kRawHandleForTest), B(*dbB.value(), mmo::persist::kRawHandleForTest);
        sqlite3* h = dbA.value()->Handle();
        persist::AccountRepo acc(*dbA.value(), 1000);
        persist::CharacterRepo chars(*dbA.value());
        auto aid = acc.Create("lootuser", "password1");
        CHECK(aid.ok());
        loot_cases::Hooks hk;
        hk.newChar = [&](const std::string& name) -> int64_t {
            auto c = chars.Create(aid.value(), name, 0);
            return c.ok() ? c.value() : 0;
        };
        hk.exec = [h](const std::string& sql) { return Exec(h, sql); };
        hk.scalar = [h](const std::string& sql) { return Scalar(h, sql); };
        hk.dbNow = "CAST(unixepoch('subsec') * 1000 AS INTEGER)";
        hk.allowUnfenced = [&](bool on) { A.AllowUnfencedActorsForTests(on); B.AllowUnfencedActorsForTests(on); };
        hk.failEventInsert = [h](bool on) {
            return on ? Exec(h, "CREATE TRIGGER loot_fail_event BEFORE INSERT ON world_events BEGIN SELECT RAISE(ABORT, 'loot fixture'); END")
                      : Exec(h, "DROP TRIGGER loot_fail_event");
        };
        hk.failCasUpdate = [h](bool on) {
            return on ? Exec(h, "CREATE TRIGGER loot_fail_cas BEFORE UPDATE OF taken_by ON world_ground_items BEGIN SELECT RAISE(ABORT, 'loot fixture'); END")
                      : Exec(h, "DROP TRIGGER loot_fail_cas");
        };
        if (aid.ok()) loot_cases::Run(A, B, hk);
    }
    Clean(path);
}

// v12 -> v13: an existing ground item without loot columns stays pickable by anyone.
static void RunUpgradeV12(const std::string& dir)
{
    const std::string up = dir + "/world_loot_upgrade12.db";
    Clean(up);
    {
        auto v12 = persist::Database::OpenAtVersionForTest(up, 12);
        CHECK(v12.ok() && v12.value()->SchemaVersion() == 12);
        if (!v12.ok()) return;
        sqlite3* h = v12.value()->Handle();
        CHECK(loot_cases::SeedV12([h](const std::string& q) { return Exec(h, q); }));
    }
    {
        auto db = persist::Database::OpenAtVersionForTest(up, 15);
        CHECK(db.ok() && db.value()->SchemaVersion() == 15);
        if (db.ok()) {
            sqlite3* h = db.value()->Handle();
            CHECK(Scalar(h, "SELECT loot_owner FROM world_ground_items WHERE entity_id=70900") == 0);
            persist::AccountRepo acc(*db.value(), 1000);
            persist::CharacterRepo chars(*db.value());
            auto aid = acc.Create("upgradeuser", "password1");
            CHECK(aid.ok());
            if (aid.ok()) {
                auto cid = chars.Create(aid.value(), "Anyone", 0);
                CHECK(cid.ok());
                WorldStore S(*db.value(), mmo::persist::kRawHandleForTest);
                if (cid.ok()) loot_cases::CheckV12Public(S, cid.value());
            }
        }
    }
    Clean(up);
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = argc > 1 ? argv[1] : ".";
    Run(dir);
    RunUpgradeV12(dir);
    std::printf("world_loot_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 && g_pass > 0 ? 0 : 1;
}
