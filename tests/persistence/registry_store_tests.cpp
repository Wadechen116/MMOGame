// Persistent Registry storage acceptance tests, SQLite backend (owner: Claude).
// Two Database connections on one file = two Registry providers / two Map hosts.
// Usage: registry_store_tests <scratch dir>
#include "RegistryStore.h"
#include "WorldStore.h"
#include "registry_store_cases.h"

#include "sqlite3.h"

#include <cstdio>
#include <string>

using namespace mmo;
using namespace mmo::store;

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = argc > 1 ? argv[1] : ".";
    const std::string path = dir + "/registry_store_test.db";
    for (const char* s : {"", "-wal", "-shm"}) std::remove((path + s).c_str());
    {
        auto dbA = persist::Database::Open(path);
        auto dbB = persist::Database::Open(path);
        auto dbS = persist::Database::Open(path);
        CHECK(dbA.ok() && dbB.ok() && dbS.ok());
        if (!dbA.ok() || !dbB.ok() || !dbS.ok()) return 1;
        CHECK(dbA.value()->SchemaVersion() == 15);
        registry::RegistryOptions opt;
        opt.heartbeatFreshMs = regtest::kHeartbeatFreshMs;
        RegistryStore RA(*dbA.value(), mmo::persist::kRawHandleForTest, opt), RB(*dbB.value(), mmo::persist::kRawHandleForTest, opt);
        WorldStore WA(*dbA.value(), mmo::persist::kRawHandleForTest), WB(*dbB.value(), mmo::persist::kRawHandleForTest);
        WA.SetRequireRegistration(true);
        WB.SetRequireRegistration(true);
        sqlite3* raw = dbS.value()->Handle();
        regtest::Sql sql;
        sql.exec = [raw](const std::string& q) { return sqlite3_exec(raw, q.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK; };
        sql.scalar = [raw](const std::string& q) -> int64_t {
            sqlite3_stmt* s = nullptr;
            int64_t v = -1;
            if (sqlite3_prepare_v2(raw, q.c_str(), -1, &s, nullptr) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW)
                v = sqlite3_column_int64(s, 0);
            sqlite3_finalize(s);
            return v;
        };
        // Same expression as RegistryStore.cpp kDbNowMs (the SQLite store's authority clock).
        sql.nowMs = [&sql] { return sql.scalar("SELECT CAST(unixepoch('subsec') * 1000 AS INTEGER)"); };
        regtest::RunCases(RA, RB, WA, WB, sql);

        // Enforcement OFF keeps the standalone behaviour (existing fixtures).
        WorldStore plain(*dbA.value(), mmo::persist::kRawHandleForTest);
        CHECK(std::holds_alternative<Lease>(plain.Acquire(RegionKey{9, 9, 9}, NodeIdentity{4242, 1}, 1000)));
    }
    {   // reopen: fresh connection + fresh store instance
        auto db = persist::Database::Open(path);
        CHECK(db.ok());
        if (db.ok()) {
            RegistryStore R(*db.value(), mmo::persist::kRawHandleForTest);
            regtest::RunReopenCases(R);
        }
    }
    std::printf("registry_store_tests: %d passed, %d failed\n", regtest::g_pass, regtest::g_fail);
    return regtest::g_fail == 0 ? 0 : 1;
}
