// Fail-closed expiry arithmetic, SQLite backend (owner: Claude). Cases: expiry_overflow_cases.h.
// Usage: expiry_overflow_tests <scratch dir>
#include "RegistryStore.h"
#include "SqliteGameStore.h"
#include "WorldStore.h"
#include "expiry_overflow_cases.h"

#include "sqlite3.h"

#include <cstdio>
#include <string>

using namespace mmo;
using namespace mmo::store;

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = argc > 1 ? argv[1] : ".";
    const std::string path = dir + "/expiry_overflow_test.db";
    for (const char* s : {"", "-wal", "-shm"}) std::remove((path + s).c_str());
    exptest::RunHelperCases();
    std::printf("%s: helper arithmetic\n", regtest::g_fail ? "FAIL" : "PASS");
    {
        auto game = persist::SqliteGameStore::OpenUncappedForTest(path, 1000);  // creates / migrates the schema
        auto dbR = persist::Database::Open(path);
        auto dbW = persist::Database::Open(path);
        auto dbS = persist::Database::Open(path);
        CHECK(game.ok() && dbR.ok() && dbW.ok() && dbS.ok());
        if (!game.ok() || !dbR.ok() || !dbW.ok() || !dbS.ok()) return 1;
        RegistryStore R(*dbR.value(), mmo::persist::kRawHandleForTest);
        WorldStore W(*dbW.value(), mmo::persist::kRawHandleForTest);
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
        int before = regtest::g_fail;
        exptest::RunRegistryWorldCases(R, W, sql);
        std::printf("%s: registry admission / ready proof / region lease (sqlite)\n", regtest::g_fail == before ? "PASS" : "FAIL");
        before = regtest::g_fail;
        exptest::RunGameStoreCases(*game.value(), sql);
        std::printf("%s: character lease / transfer ticket / claim (sqlite)\n", regtest::g_fail == before ? "PASS" : "FAIL");
    }
    for (const char* s : {"", "-wal", "-shm"}) std::remove((path + s).c_str());
    std::printf("expiry_overflow_tests: %d passed, %d failed\n", regtest::g_pass, regtest::g_fail);
    return regtest::g_fail == 0 ? 0 : 1;
}
