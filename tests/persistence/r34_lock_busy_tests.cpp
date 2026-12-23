// R-34: a busy lock on the persist open path keeps its own class end to end (never flattened to Io).
//  - unit: PersistenceService::Start maps an opener refusal carrying LockBusy to Error::LockBusy; Io / schema-gate
//    refusals keep their classes (controls).
//  - SQLite: an exclusive deployment lock held elsewhere -> factory message "cannot open SQLite database: LockBusy"
//    and PersistenceService::Start -> Error::LockBusy.
//  - PostgreSQL (MMO_R34_PG + MMO_PG_CONNINFO): a second connection holds the schema serializer S (session advisory
//    lock); the store open waits lock_timeout, PG returns SQLSTATE 55P03 -> factory message starts "LockBusy" and
//    PersistenceService::Start -> Error::LockBusy. Control: after S is released the same open succeeds; an
//    unreachable server stays Io.
#include "DeployLock.h"
#include "Persistence.h"
#include "PersistenceService.h"
#include "StoreFactory.h"
#ifdef MMO_R34_PG
#include "PgConn.h"
#include "PgCappedOpen.h"
#include <chrono>
#include <random>
#endif

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#ifdef _WIN32
#include <process.h>
#define MMO_GETPID _getpid
#else
#include <unistd.h>
#define MMO_GETPID getpid
#endif

using namespace mmo;
using namespace mmo::persist;
namespace fs = std::filesystem;

static int g_fail = 0;
static void Check(bool ok, const std::string& name, const std::string& detail = {})
{
    std::printf("%s: %s%s%s\n", ok ? "PASS" : "FAIL", name.c_str(), detail.empty() ? "" : " -- ", detail.c_str());
    if (!ok) ++g_fail;
}
static bool Has(const std::string& s, const char* t) { return s.find(t) != std::string::npos; }

static Error StartWith(std::function<std::unique_ptr<IGameStore>(std::string&)> opener)
{
    PersistenceService::Config cfg;
    cfg.opener = std::move(opener);
    auto svc = PersistenceService::Start(cfg);
    return svc ? Error::Ok : svc.error();
}
static Error StartRefused(const std::string& message)
{
    return StartWith([message](std::string& e) -> std::unique_ptr<IGameStore> { e = message; return nullptr; });
}

int main(int argc, char** argv)
{
    // 1. Unit: the open-result mapping (PersistenceService::Run).
    Check(std::string(ToString(Error::LockBusy)) == "LockBusy", "unit/ToString");
    Check(StartRefused("Party17 PostgreSQL open refused: LockBusy (schema serializer busy)") == Error::LockBusy, "unit/pg-capped-LockBusy");
    Check(StartRefused("Exp16 PostgreSQL open refused: LockBusy (deployment session: deployment lock busy)") == Error::LockBusy, "unit/pg-session-LockBusy");
    Check(StartRefused("LockBusy: schema serializer busy (ERROR: canceling statement due to lock timeout)") == Error::LockBusy, "unit/pg-legacy-55P03-LockBusy");
    Check(StartRefused("cannot open SQLite database: LockBusy (capped Legacy15 open: LockBusy: deployment lock busy)") == Error::LockBusy, "unit/sqlite-LockBusy");
    Check(StartRefused("Exp16 PostgreSQL open refused: Io (cannot connect to PostgreSQL)") == Error::Io, "unit/control-Io");
    Check(StartRefused("cannot open SQLite database: SchemaTooNew (x)") == Error::SchemaTooNew, "unit/control-SchemaTooNew");
    Check(StartRefused("SchemaUpgradeRequired: y") == Error::SchemaUpgradeRequired, "unit/control-SchemaUpgradeRequired");
    Check(StartRefused("") == Error::Io, "unit/control-empty-Io");

    // 2. SQLite: exclusive deployment lock held -> LockBusy end to end.
    const std::string root = argc > 1 ? argv[1] : ".";
    const std::string dir = (fs::path(root) / ("r34_lock_busy_" + std::to_string(MMO_GETPID()))).string();
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    {
        const std::string p = dir + "/busy.db";
        { auto r = Database::Open(p); Check(r.ok(), "sqlite/setup-v15"); }
        deploy::LockStatus s;
        std::string e;
        {
            auto x = deploy::AcquireExclusive(p, s, e);
            Check(x != nullptr, "sqlite/exclusive-held", e);
            e.clear();
            Check(!store::OpenGameStore(p, 1000, e) && e.rfind("cannot open SQLite database: LockBusy", 0) == 0, "sqlite/factory-LockBusy", e);
            Check(StartWith([p](std::string& m) { return store::OpenGameStore(p, 1000, m); }) == Error::LockBusy, "sqlite/start-LockBusy");
        }
        Check(StartWith([p](std::string& m) { return store::OpenGameStore(p, 1000, m); }) == Error::Ok, "sqlite/control-released-Ok");
        const std::string bad = dir + "/no_such_dir/x.db";
        Check(StartWith([bad](std::string& m) { return store::OpenGameStore(bad, 1000, m); }) == Error::Io, "sqlite/control-bad-path-Io");
    }
    fs::remove_all(dir, ec);

#ifdef MMO_R34_PG
    // 3. PostgreSQL: a second connection holds S; the open's xact lock on S times out with 55P03.
    const char* base = std::getenv("MMO_PG_CONNINFO");
    if (!base || !*base) {
        std::printf("NOT TESTED: PostgreSQL cases (MMO_PG_CONNINFO not set)\n");
    } else {
        std::string err;
        auto admin = pg::Conn::Open(base, err);
        if (!admin) Check(false, "pg/admin-connect", err);
        else {
            std::mt19937_64 rng(uint64_t(std::chrono::steady_clock::now().time_since_epoch().count()) ^ uint64_t(MMO_GETPID()));
            const std::string schema = "mmo_test_r34_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(rng() % 1000000);
            const std::string url = "postgres:" + std::string(base) + " options='-csearch_path=" + schema + "'";
            if (!admin->Run("CREATE SCHEMA " + schema)) Check(false, "pg/create-schema", admin->LastError());
            else {
                err.clear();
                { auto g = store::OpenGameStore(url, 1000, err); Check(g && g->SchemaVersion() == kProductionSchemaVersion, "pg/setup-fresh-15", err); }
                auto holder = pg::Conn::Open(base, err);
                const bool held = holder && holder->Run("SELECT pg_advisory_lock(" + std::to_string(pg::kSchemaSerializerKey) + ")");
                Check(held, "pg/S-held-by-second-connection", holder ? holder->LastError() : err);
                if (held) {
                    err.clear();
                    auto g = store::OpenGameStore(url, 1000, err);
                    Check(!g && err.rfind("LockBusy", 0) == 0, "pg/factory-55P03-LockBusy", err);
                    Check(StartWith([url](std::string& m) { return store::OpenGameStore(url, 1000, m); }) == Error::LockBusy, "pg/start-55P03-LockBusy");
                    err.clear();
                    auto w = store::OpenWorldStore(url, err);
                    Check(!w && Has(err, "LockBusy"), "pg/world-55P03-LockBusy", err);
                    holder->Run("SELECT pg_advisory_unlock(" + std::to_string(pg::kSchemaSerializerKey) + ")");
                }
                holder.reset();
                Check(StartWith([url](std::string& m) { return store::OpenGameStore(url, 1000, m); }) == Error::Ok, "pg/control-released-Ok");
                // Capped Exp16 path: the deployment key held EXCLUSIVELY by another session (offline tool) -> LockBusy.
                {
                    const std::string id = "r34_ident_" + std::to_string(MMO_GETPID());
                    const std::string ci = std::string(base) + " options='-csearch_path=" + schema + "'";
                    store::StoreOptions o;
                    o.experienceProfile = store::ExperienceProfile::Exp16;
                    o.dbInstanceId = id;
                    PgTarget t;
                    std::string e;
                    Check(ParsePgRuntimeTarget(ci, id, t, e), "pg/key-target", e);
                    deploy::LockStatus st;
                    auto x = DeploymentSession::Acquire(t, deploy::LockMode::Exclusive, st, e);
                    Check(x != nullptr, "pg/key-held-exclusive", e);
                    if (x) {
                        e.clear();
                        auto g = store::OpenGameStore("postgres:" + ci, 1000, o, e);
                        Check(!g && Has(e, "LockBusy (deployment session"), "pg/exp16-key-busy-factory-LockBusy", e);
                        Check(StartWith([ci, o](std::string& m) { return store::OpenGameStore("postgres:" + ci, 1000, o, m); }) == Error::LockBusy,
                              "pg/exp16-key-busy-start-LockBusy");
                        x.reset();
                        e.clear();
                        auto g2 = store::OpenGameStore("postgres:" + ci, 1000, o, e);
                        Check(!g2 && !Has(e, "LockBusy"), "pg/exp16-key-released-control-not-LockBusy (v15 schema refused otherwise)", e);
                    }
                }
                const std::string dead = "postgres:host=127.0.0.1 port=1 dbname=x connect_timeout=2";
                Check(StartWith([dead](std::string& m) { return store::OpenGameStore(dead, 1000, m); }) == Error::Io, "pg/control-unreachable-Io");
            }
            admin->Run("DROP SCHEMA IF EXISTS " + schema + " CASCADE");
        }
    }
#else
    std::printf("NOT TESTED: PostgreSQL cases (built without libpq)\n");
#endif
    std::printf("SUMMARY: %d failed\n", g_fail);
    return g_fail ? 1 : 0;
}
