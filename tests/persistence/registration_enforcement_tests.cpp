// Registration enforcement contract, SQLite backend (owner: Claude). Usage: registration_enforcement_tests <dir>
#include "RegistryStore.h"
#include "StoreFactory.h"
#include "registration_enforcement_cases.h"

#include "sqlite3.h"

#include <cstdio>
#include <string>

using namespace mmo;
using namespace mmo::store;

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = argc > 1 ? argv[1] : ".";
    const std::string path = dir + "/registration_enforcement_test.db";
    for (const char* s : {"", "-wal", "-shm"}) std::remove((path + s).c_str());
    {
        std::string err;
        StoreOptions on;
        on.requireRegistration = true;
        auto G = OpenGameStore("sqlite:" + path, 1000, on, err);
        auto W = G ? OpenWorldStore("sqlite:" + path, on, err) : nullptr;
        auto Goff = W ? OpenGameStore("sqlite:" + path, 1000, err) : nullptr;
        auto Woff = Goff ? OpenWorldStore("sqlite:" + path, err) : nullptr;
        auto dbR = persist::Database::Open(path);
        auto dbS = persist::Database::Open(path);
        if (!Woff || !dbR.ok() || !dbS.ok()) { std::printf("FAIL: open: %s\n", err.c_str()); return 1; }
        RegistryStore R(*dbR.value(), mmo::persist::kRawHandleForTest);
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
        auto P = OpenReadyProofPublisher("sqlite:" + path, err);
        CHECK(P != nullptr);
        if (P) enftest::Run(R, *G, *W, *Goff, *Woff, *P, sql);
    }
    std::printf("registration_enforcement_tests: %d passed, %d failed\n", regtest::g_pass, regtest::g_fail);
    return regtest::g_fail == 0 ? 0 : 1;
}
