// Fail-closed expiry arithmetic, PostgreSQL backend (owner: Claude). Cases: expiry_overflow_cases.h.
// Env MMO_PG_CONNINFO = libpq conninfo WITHOUT password (password via PGPASSWORD / PGPASSFILE).
// Unset -> exit 77 (CTest SKIP_RETURN_CODE). Own schema mmo_test_exp_<pid>_<ms>, dropped at the end.
#include "PgGameStore.h"
#include "PgRegistryStore.h"
#include "PgWorldStore.h"
#include "expiry_overflow_cases.h"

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
#ifdef _WIN32
    char* env = nullptr;
    size_t envLen = 0;
    std::string base;
    if (_dupenv_s(&env, &envLen, "MMO_PG_CONNINFO") == 0 && env) base = env;
    std::free(env);
#else
    const char* env = std::getenv("MMO_PG_CONNINFO");
    const std::string base = env ? env : "";
#endif
    if (base.empty()) {
        std::printf("SKIP: MMO_PG_CONNINFO not set (PostgreSQL expiry tests not run)\n");
        return 77;
    }
    const std::string schema = "mmo_test_exp_" + std::to_string(MMO_GETPID()) + "_" +
        std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    std::string err;
    auto admin = pg::Conn::Open(base, err);
    // Never print libpq errors / conninfo (credentials may be supplied by the runner).
    if (!admin) { std::printf("FAIL: cannot connect\n"); return 1; }
    if (!admin->Run("CREATE SCHEMA " + schema)) { std::printf("FAIL: create own schema\n"); return 1; }
    const std::string conninfo = base + " options='-csearch_path=" + schema + "'";
    {
        auto game = PgGameStore::Open(conninfo, 1000, err);  // creates / migrates the schema
        auto R = game ? PgRegistryStore::Open(conninfo, err) : nullptr;
        auto W = R ? PgWorldStore::Open(conninfo, err) : nullptr;
        auto raw = W ? pg::Conn::Open(conninfo, err) : nullptr;
        if (!raw) { std::printf("FAIL: open stores\n"); ++regtest::g_fail; }
        else {
            pg::Conn& c = *raw;
            regtest::Sql sql;
            sql.exec = [&c](const std::string& q) { return c.Run(q); };
            sql.scalar = [&c](const std::string& q) -> int64_t {
                auto r = c.Exec(q);
                return (r.Ok() && r.Rows() > 0 && !r.IsNull(0, 0)) ? r.I(0, 0) : -1;
            };
            exptest::RunHelperCases();
            std::printf("%s: helper arithmetic\n", regtest::g_fail ? "FAIL" : "PASS");
            int before = regtest::g_fail;
            exptest::RunRegistryWorldCases(*R, *W, sql);
            std::printf("%s: registry admission / ready proof / region lease (pg)\n", regtest::g_fail == before ? "PASS" : "FAIL");
            before = regtest::g_fail;
            exptest::RunGameStoreCases(*game, sql);
            std::printf("%s: character lease / transfer ticket / claim (pg)\n", regtest::g_fail == before ? "PASS" : "FAIL");
        }
    }
    if (!admin->Run("DROP SCHEMA " + schema + " CASCADE")) { std::printf("FAIL: drop own schema\n"); ++regtest::g_fail; }
    else std::printf("PASS: own schema dropped\n");
    std::printf("pg_expiry_overflow_tests: %d passed, %d failed\n", regtest::g_pass, regtest::g_fail);
    return regtest::g_fail == 0 ? 0 : 1;
}
