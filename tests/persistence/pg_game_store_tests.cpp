// IGameStore contract on PostgreSQL (owner: Claude).
// Env MMO_PG_CONNINFO = libpq conninfo WITHOUT password (password via PGPASSWORD / PGPASSFILE).
// Unset -> exit 77 (CTest SKIP_RETURN_CODE): a skip is never counted as a pass. Set but unreachable -> FAIL.
// Each run uses its own schema mmo_gs_<pid>_<ms> and drops only that schema.
#include "game_store_contract.h"

#include "Crypto.h"
#include "PgGameStore.h"
#include "StoreFactory.h"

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
using pg::Param;

static std::string StoredHash(pg::Conn& c, const char* user)
{
    auto r = c.Exec("SELECT password_hash FROM accounts WHERE username=$1", {Param::T(user)});
    return (r.Ok() && r.Rows() == 1) ? r.Text(0, 0) : std::string();
}

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* base = std::getenv("MMO_PG_CONNINFO");
    if (!base || !*base) {
        std::printf("SKIP: MMO_PG_CONNINFO not set (PostgreSQL game store tests not run)\n");
        return 77;
    }
    const std::string schema = "mmo_gs_" + std::to_string(MMO_GETPID()) + "_" +
        std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    std::string err;
    auto admin = pg::Conn::Open(base, err);
    if (!admin) { std::printf("FAIL: cannot connect: %s\n", err.c_str()); return 1; }
    if (!admin->Run("CREATE SCHEMA " + schema)) { std::printf("FAIL: create schema: %s\n", admin->LastError().c_str()); return 1; }
    const std::string conninfo = std::string(base) + " options='-csearch_path=" + schema + "'";
    {
        auto A = PgGameStore::Open(conninfo, 1000, err);
        auto B = A ? PgGameStore::Open(conninfo, 1000, err) : nullptr;
        if (!A || !B) {
            std::printf("FAIL: open store: %s\n", err.c_str());
            gs_contract::g_fail++;
        } else {
            gs_contract::Hooks h;
            pg::Conn& raw = B->Connection();
            h.bumpDataVersion = [&raw](persist::CharacterId id) {
                GS_CHECK(raw.Exec("UPDATE characters SET data_version = data_version + 1 WHERE id=$1", {Param::I(id)}).Ok());
            };
            h.second = B.get();
            gs_contract::Run(*A, h);

            // Best-effort rehash on login with a stronger work factor.
            const std::string before = StoredHash(raw, "Alice_1");
            GS_CHECK(persist::crypto::NeedsRehash(before, 2000));
            auto strong = PgGameStore::Open(conninfo, 2000, err);
            GS_CHECK(strong != nullptr);
            if (strong) {
                GS_CHECK(strong->VerifyLogin("alice_1", "secret1").ok());
                const std::string after = StoredHash(raw, "Alice_1");
                GS_CHECK(after != before && !persist::crypto::NeedsRehash(after, 2000));
            }
            // Factory path opens the same database.
            auto f = OpenGameStore("postgres:" + conninfo, 1000, err);
            GS_CHECK(f != nullptr);
            if (f) GS_CHECK(f->VerifyLogin("Alice_1", "secret1").ok() && f->SchemaVersion() == A->SchemaVersion());
            GS_CHECK(OpenGameStore("postgres:" + conninfo + " password=x", 1000, err) == nullptr);
        }
    }
    admin->Run("DROP SCHEMA " + schema + " CASCADE");
    std::printf("pg_game_store_tests: %d passed, %d failed\n", gs_contract::g_pass, gs_contract::g_fail);
    return gs_contract::g_fail == 0 ? 0 : 1;
}
