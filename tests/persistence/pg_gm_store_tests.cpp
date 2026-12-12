// PostgreSQL GM extension accessors (gm_extension / gm_accounts, extension version 1) in an own mmo_test_gm_* schema.
// MMO_PG_CONNINFO unset => 77 (skip). Fail closed: absent / partial / other-version extension -> level 0.
#include "PgConn.h"
#include "PgGameStore.h"
#include "../../tools/GmctlPgShow.h"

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

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* base = std::getenv("MMO_PG_CONNINFO");
    if (!base || !*base) { std::printf("SKIP: MMO_PG_CONNINFO not set\n"); return 77; }
    const std::string schema = "mmo_test_gm_" + std::to_string(MMO_GETPID()) + "_" +
        std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    std::string err;
    auto admin = pg::Conn::Open(base, err);
    if (!admin) { std::printf("FAIL: cannot connect: %s\n", err.c_str()); return 1; }
    if (!admin->Run("CREATE SCHEMA " + schema)) { std::printf("FAIL: create schema\n"); return 1; }
    const std::string conninfo = std::string(base) + " options='-csearch_path=" + schema + "'";
    auto tables = [&](const std::string& sch) {
        auto r = admin->Exec("SELECT count(*) FROM information_schema.tables WHERE table_schema=$1", { pg::Param::T(sch) });
        return r.Ok() && r.Rows() == 1 ? std::stoll(r.Text(0, 0)) : -1;
    };
    using gmctl::ShowStatus;
    int lvl = -1;
    std::string why;
    // gmctl show on an EMPTY schema: "not provisioned", and still no table at all (no ApplyPgSchema, no DDL).
    {
        const std::string empty = schema + "_e";
        CHECK(admin->Run("CREATE SCHEMA " + empty));
        CHECK(gmctl::ReadGmLevelPgReadOnly(std::string(base) + " options='-csearch_path=" + empty + "'", 1, lvl, why) ==
              ShowStatus::NotProvisioned);
        CHECK(tables(empty) == 0);
        if (!admin->Run("DROP SCHEMA " + empty + " CASCADE")) { std::printf("FAIL: own schema cleanup\n"); g_fail++; }
    }
    {
        auto s = PgGameStore::Open(conninfo, 1000, err);
        CHECK(s != nullptr);
        if (s) {
            auto acc = s->CreateAccount("gm_pg_user", "password1");
            CHECK(acc.ok());
            const persist::AccountId a = acc ? acc.value() : 0;
            auto has = [&](const char* t) {
                auto r = admin->Exec("SELECT count(*) FROM information_schema.tables WHERE table_schema=$1 AND table_name=$2",
                                     { pg::Param::T(schema), pg::Param::T(t) });
                return r.Ok() && r.Rows() == 1 && r.Text(0, 0) == "1";
            };
            CHECK(!has("gm_accounts") && !has("gm_extension"));                 // no runtime DDL
            {
                const long long before = tables(schema);
                CHECK(gmctl::ReadGmLevelPgReadOnly(conninfo, a, lvl, why) == ShowStatus::NotProvisioned);  // core only
                CHECK(tables(schema) == before && !has("gm_extension"));
            }
            CHECK(s->LoadGmLevel(a).ok() && s->LoadGmLevel(a).value() == 0);    // absent -> 0
            CHECK(!s->SetGmLevel(a, 1).ok() && s->SetGmLevel(a, 1).error() == persist::Error::NotFound);
            CHECK(s->ProvisionGmExtension().ok());
            CHECK(s->ProvisionGmExtension().ok());                              // idempotent
            CHECK(has("gm_accounts") && has("gm_extension"));
            CHECK(s->SetGmLevel(a, 2).ok() && s->LoadGmLevel(a).value() == 2);
            CHECK(gmctl::ReadGmLevelPgReadOnly(conninfo, a, lvl, why) == ShowStatus::Ok && lvl == 2);  // read-only show
            CHECK(gmctl::ReadGmLevelPgReadOnly(conninfo, a + 1000, lvl, why) == ShowStatus::Ok && lvl == 0);
            CHECK(!s->SetGmLevel(a + 1000, 1).ok() && s->SetGmLevel(a + 1000, 1).error() == persist::Error::ForeignKey);
            CHECK(s->SetGmLevel(a, 0).ok() && s->LoadGmLevel(a).value() == 0);  // revoke
            CHECK(s->SetGmLevel(a, 1).ok() && s->LoadGmLevel(a).value() == 1);
            CHECK(admin->Run("UPDATE " + schema + ".gm_extension SET version = 2"));
            CHECK(s->LoadGmLevel(a).ok() && s->LoadGmLevel(a).value() == 0);    // other version -> 0
            CHECK(!s->ProvisionGmExtension().ok());                             // refuses, writes nothing
            CHECK(gmctl::ReadGmLevelPgReadOnly(conninfo, a, lvl, why) == ShowStatus::BadVersion);
            CHECK(admin->Run("DROP TABLE " + schema + ".gm_extension"));
            CHECK(s->LoadGmLevel(a).ok() && s->LoadGmLevel(a).value() == 0);    // partial -> 0
            CHECK(!s->ProvisionGmExtension().ok());
        }
    }
    if (!admin->Run("DROP SCHEMA " + schema + " CASCADE")) { std::printf("FAIL: own schema cleanup\n"); g_fail++; }
    std::printf("pg_gm_store_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
