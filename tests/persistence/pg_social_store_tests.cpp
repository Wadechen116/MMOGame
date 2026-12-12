// Durable SocialStore contract on PostgreSQL (owner: Claude).
// Env MMO_PG_CONNINFO = libpq conninfo WITHOUT password (password via PGPASSWORD / PGPASSFILE).
// Unset -> exit 77 (CTest SKIP_RETURN_CODE): a skip is never counted as a pass. Set but unreachable -> FAIL.
// Each run uses its own schema mmo_ss_<pid>_<ms> and drops only that schema.
#include "social_store_contract.h"

#include "PgConn.h"
#include "PgWorldStore.h"  // ApplyPgSchemaUpTo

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

// C3f (R-09): the default open no longer upgrades an old schema; tests that build an old schema upgrade it through the
// explicit API first (same migration SQL, same advisory lock). Failure (e.g. an injected fault) leaves it unchanged.
static void C3fExplicitUpgrade(const std::string& info)
{
    std::string e;
    auto c = pg::Conn::Open(info, e);
    if (c) mmo::store::ApplyPgSchemaUpTo(*c, 15, e);
}

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* base = std::getenv("MMO_PG_CONNINFO");
    if (!base || !*base) {
        std::printf("SKIP: MMO_PG_CONNINFO not set (PostgreSQL social store tests not run)\n");
        return 77;
    }
    const std::string schema = "mmo_ss_" + std::to_string(MMO_GETPID()) + "_" +
        std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    std::string err;
    auto admin = pg::Conn::Open(base, err);
    if (!admin) { std::printf("FAIL: cannot connect: %s\n", err.c_str()); return 1; }
    if (!admin->Run("CREATE SCHEMA " + schema)) { std::printf("FAIL: create schema: %s\n", admin->LastError().c_str()); return 1; }
    const std::string conninfo = std::string(base) + " options='-csearch_path=" + schema + "'";
    const std::string url = "postgres:" + conninfo;
    {
        auto game = store::OpenGameStore(url, 1000, err);
        auto raw = game ? pg::Conn::Open(conninfo, err) : nullptr;
        if (!raw) {
            std::printf("FAIL: open stores: %s\n", err.c_str());
            sstest::g_fail++;
        } else {
            pg::Conn& c = *raw;
            sstest::Env e;
            e.game = game.get();
            e.open = [&url](const store::social::SocialConfig& cfg, bool reg) {
                store::StoreOptions o;
                o.requireRegistration = reg;
                std::string error;
                return store::OpenSocialStore(url, cfg, o, error);
            };
            e.exec = [&c](const std::string& q) { return c.Run(q); };
            e.scalar = [&c](const std::string& q) -> int64_t {
                auto r = c.Exec(q);
                return (r.Ok() && r.Rows() > 0 && !r.IsNull(0, 0)) ? r.I(0, 0) : -1;
            };
            // pg_sleep(kSlowMs) in a social_outbox BEFORE INSERT trigger (schema-local; dropped again after use).
            e.slowOutboxInsert = [&c](bool on) {
                if (on) {
                    SS_CHECK(c.Run("CREATE OR REPLACE FUNCTION mmo_slow_outbox() RETURNS trigger LANGUAGE plpgsql AS "
                                   "$$BEGIN PERFORM pg_sleep(" + std::to_string(sstest::kSlowMs / 1000.0) +
                                   "); RETURN NEW; END$$"));
                    SS_CHECK(c.Run("CREATE TRIGGER mmo_slow_outbox BEFORE INSERT ON social_outbox FOR EACH ROW "
                                   "EXECUTE FUNCTION mmo_slow_outbox()"));
                } else {
                    SS_CHECK(c.Run("DROP TRIGGER IF EXISTS mmo_slow_outbox ON social_outbox"));
                    SS_CHECK(c.Run("DROP FUNCTION IF EXISTS mmo_slow_outbox()"));
                }
            };
            sstest::Run(e);
            // CancelExpired scans are bounded index walks (shape check: seqscan disabled so the tiny test tables do
            // not hide the index path; the inner LIMIT bounds the walk regardless of the expired backlog).
            auto plan = [&c](const std::string& q) {
                std::string out;
                auto r = c.Exec("EXPLAIN " + q);
                if (r.Ok())
                    for (int i = 0; i < r.Rows(); ++i) out += r.Text(i, 0) + "\n";
                return out;
            };
            SS_CHECK(c.Run("SET enable_seqscan = off"));
            const std::string pe = plan("SELECT DISTINCT world_id, recipient_id FROM (SELECT world_id, recipient_id FROM"
                                        " social_outbox WHERE state=0 AND expires_db_ms<=1 ORDER BY state, expires_db_ms"
                                        " LIMIT 8) e ORDER BY world_id, recipient_id");
            const std::string pp = plan("SELECT m.id FROM (SELECT id, dedup_until_db_ms FROM social_messages WHERE"
                                        " dedup_until_db_ms < 1 ORDER BY dedup_until_db_ms, id LIMIT 32) m WHERE NOT EXISTS"
                                        " (SELECT 1 FROM social_outbox o WHERE o.message_id = m.id AND o.state = 0)"
                                        " ORDER BY m.dedup_until_db_ms, m.id LIMIT 8");
            SS_CHECK(pe.find("idx_social_outbox_expiry") != std::string::npos && pe.find("Limit") != std::string::npos);
            SS_CHECK(pp.find("idx_social_messages_dedup") != std::string::npos && pp.find("Limit") != std::string::npos);
            if (pe.find("idx_social_outbox_expiry") == std::string::npos || pp.find("idx_social_messages_dedup") == std::string::npos)
                std::printf("plans:\n%s---\n%s", pe.c_str(), pp.c_str());
            SS_CHECK(c.Run("RESET enable_seqscan"));
        }
    }
    admin->Run("DROP SCHEMA " + schema + " CASCADE");

    // v6 -> v7 upgrade of an existing database, in its own schema.
    const std::string upSchema = schema + "_up";
    if (!admin->Run("CREATE SCHEMA " + upSchema)) {
        std::printf("FAIL: create upgrade schema: %s\n", admin->LastError().c_str());
        sstest::g_fail++;
    } else {
        const std::string upInfo = std::string(base) + " options='-csearch_path=" + upSchema + "'";
        auto raw = pg::Conn::Open(upInfo, err);
        if (!raw || !store::ApplyPgSchemaUpTo(*raw, 6, err)) {
            std::printf("FAIL: build v6 schema: %s\n", err.c_str());
            sstest::g_fail++;
        } else {
            pg::Conn& c = *raw;
            sstest::UpgradeEnv u;
            u.exec = [&c](const std::string& q) { return c.Run(q); };
            u.scalar = [&c](const std::string& q) -> int64_t {
                auto r = c.Exec(q);
                return (r.Ok() && r.Rows() > 0 && !r.IsNull(0, 0)) ? r.I(0, 0) : -1;
            };
            u.schemaVersionSql = "SELECT version FROM mmo_schema_version";
            const std::string upUrl = "postgres:" + upInfo;
            u.openGame = [&upUrl, &upInfo] {
                C3fExplicitUpgrade(upInfo);
                std::string e2;
                return store::OpenGameStore(upUrl, 1000, e2);
            };
            u.openSocial = [&upUrl] {
                std::string e2;
                return store::OpenSocialStore(upUrl, sstest::Config(), store::StoreOptions{}, e2);
            };
            sstest::RunUpgradeFromV6(u);
        }
    }
    admin->Run("DROP SCHEMA " + upSchema + " CASCADE");

    // v9 -> v10 upgrade of an existing database with social rows, in its own schema.
    const std::string up9Schema = schema + "_up9";
    if (!admin->Run("CREATE SCHEMA " + up9Schema)) {
        std::printf("FAIL: create v9 upgrade schema: %s\n", admin->LastError().c_str());
        sstest::g_fail++;
    } else {
        const std::string upInfo = std::string(base) + " options='-csearch_path=" + up9Schema + "'";
        auto raw = pg::Conn::Open(upInfo, err);
        if (!raw || !store::ApplyPgSchemaUpTo(*raw, 9, err)) {
            std::printf("FAIL: build v9 schema: %s\n", err.c_str());
            sstest::g_fail++;
        } else {
            pg::Conn& c = *raw;
            sstest::UpgradeEnv u;
            u.exec = [&c](const std::string& q) { return c.Run(q); };
            u.scalar = [&c](const std::string& q) -> int64_t {
                auto r = c.Exec(q);
                return (r.Ok() && r.Rows() > 0 && !r.IsNull(0, 0)) ? r.I(0, 0) : -1;
            };
            u.schemaVersionSql = "SELECT version FROM mmo_schema_version";
            u.blob = [](const std::string& b) { return "'\\x" + sstest::Hex(b) + "'::bytea"; };
            const std::string upUrl = "postgres:" + upInfo;
            u.openGame = [&upUrl, &upInfo] {
                C3fExplicitUpgrade(upInfo);
                std::string e2;
                return store::OpenGameStore(upUrl, 1000, e2);
            };
            u.openSocial = [&upUrl] {
                std::string e2;
                return store::OpenSocialStore(upUrl, sstest::Config(), store::StoreOptions{}, e2);
            };
            sstest::RunUpgradeFromV9(u);
        }
    }
    admin->Run("DROP SCHEMA " + up9Schema + " CASCADE");
    std::printf("pg_social_store_tests: %d passed, %d failed\n", sstest::g_pass, sstest::g_fail);
    return sstest::g_fail == 0 ? 0 : 1;
}
