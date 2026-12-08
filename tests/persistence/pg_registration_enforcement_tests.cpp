// Registration enforcement contract, PostgreSQL backend (owner: Claude).
// Env MMO_PG_CONNINFO = libpq conninfo WITHOUT password. Unset -> exit 77 (SKIP). Own schema, dropped at the end.
#include "PgConn.h"
#include "PgRegistryStore.h"
#include "StoreFactory.h"
#include "registration_enforcement_cases.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

#ifdef _WIN32
#include <process.h>
#define MMO_GETPID _getpid
#else
#include <unistd.h>
#define MMO_GETPID getpid
#endif

using namespace mmo;
using namespace mmo::store;

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* base = std::getenv("MMO_PG_CONNINFO");
    if (!base || !*base) {
        std::printf("SKIP: MMO_PG_CONNINFO not set (PostgreSQL registration enforcement tests not run)\n");
        return 77;
    }
    const std::string schema = "mmo_re_" + std::to_string(MMO_GETPID()) + "_" +
        std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    std::string err;
    auto admin = pg::Conn::Open(base, err);
    if (!admin) { std::printf("FAIL: cannot connect: %s\n", err.c_str()); return 1; }
    if (!admin->Run("CREATE SCHEMA " + schema)) { std::printf("FAIL: create schema: %s\n", admin->LastError().c_str()); return 1; }
    const std::string conninfo = std::string(base) + " options='-csearch_path=" + schema + "'";
    const std::string url = "postgres:" + conninfo;
    {
        StoreOptions on;
        on.requireRegistration = true;
        auto G = OpenGameStore(url, 1000, on, err);
        auto W = G ? OpenWorldStore(url, on, err) : nullptr;
        auto Goff = W ? OpenGameStore(url, 1000, err) : nullptr;
        auto Woff = Goff ? OpenWorldStore(url, err) : nullptr;
        auto R = Woff ? PgRegistryStore::Open(conninfo, err) : nullptr;
        auto raw = R ? pg::Conn::Open(conninfo, err) : nullptr;
        if (!raw) { std::printf("FAIL: open stores: %s\n", err.c_str()); ++regtest::g_fail; }
        else {
            pg::Conn& c = *raw;
            regtest::Sql sql;
            sql.exec = [&c](const std::string& q) { return c.Run(q); };
            sql.scalar = [&c](const std::string& q) -> int64_t {
                auto r = c.Exec(q);
                return (r.Ok() && r.Rows() > 0 && !r.IsNull(0, 0)) ? r.I(0, 0) : -1;
            };
            auto P = OpenReadyProofPublisher(url, err);
            CHECK(P != nullptr);
            if (P) enftest::Run(*R, *G, *W, *Goff, *Woff, *P, sql);
        }
    }
    admin->Run("DROP SCHEMA " + schema + " CASCADE");
    std::printf("pg_registration_enforcement_tests: %d passed, %d failed\n", regtest::g_pass, regtest::g_fail);
    return regtest::g_fail == 0 ? 0 : 1;
}
