// R-07 L2: the default (Legacy, no --exp-profile) SQLite production paths go through OpenCappedAcquire(Legacy15):
// store::OpenGameStore / OpenWorldStore / OpenSocialStore / OpenReadyProofPublisher and
// services::OpenRegistryBackend. Each route is proven capped by (a) holding the SHARED deployment lock for the store's
// lifetime (an offline EXCLUSIVE acquire is Busy while it is open and succeeds after it is destroyed) and (b) for the
// game / world stores, the per-transaction guard tripping on an out-of-band user_version change. Fresh and existing
// v15 databases open; an identity row / v14 / v16 is refused with the C3f gate names kept. PersistenceService without
// an opener fails closed (no raw SqliteGameStore fallback). Usage: r07_factory_routing_tests <scratch dir>
#include "CappedOpen.h"
#include "DeployLock.h"
#include "OwnershipLatch.h"
#include "Persistence.h"
#include "PersistenceService.h"
#include "RegistryBackendFactory.h"
#include "StoreFactory.h"
#include "sqlite3.h"

#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <variant>

using namespace mmo;
using namespace mmo::persist;
namespace fs = std::filesystem;
using offline::OfflineStatus;

static int g_fail = 0, g_pass = 0;
static void Check(bool ok, const std::string& name, const std::string& detail = {})
{
    if (ok) { ++g_pass; std::printf("PASS: %s\n", name.c_str()); }
    else { ++g_fail; std::printf("FAIL: %s %s\n", name.c_str(), detail.c_str()); }
    std::fflush(stdout);
}
static bool Has(const std::string& s, const char* needle) { return s.find(needle) != std::string::npos; }

static bool ExclusiveBusy(const std::string& p)
{
    deploy::LockStatus s;
    std::string e;
    auto x = deploy::AcquireExclusive(p, s, e);
    return !x && s == deploy::LockStatus::Busy;
}
static bool ExclusiveFree(const std::string& p)
{
    deploy::LockStatus s;
    std::string e;
    auto x = deploy::AcquireExclusive(p, s, e);
    return x != nullptr;
}
static bool RawExec(const std::string& p, const char* sql)
{
    sqlite3* h = nullptr;
    bool ok = sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_busy_timeout(h, 5000);
        ok = sqlite3_exec(h, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
    }
    sqlite3_close_v2(h);
    return ok;
}
static int RawVersion(const std::string& p)
{
    sqlite3* h = nullptr;
    int v = -1;
    if (sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(h, "PRAGMA user_version", -1, &s, nullptr) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW)
            v = sqlite3_column_int(s, 0);
        sqlite3_finalize(s);
    }
    sqlite3_close_v2(h);
    return v;
}

static store::social::SocialConfig SocialCfg()
{
    store::social::SocialConfig c;
    c.self = store::NodeIdentity{21, 1};
    c.world = 7;
    return c;
}

// Every default route on one database: each one alone holds the shared lock while open and releases it on close.
static void RoutesHoldLock(const std::string& p, const std::string& tag)
{
    std::string e;
    {
        auto g = store::OpenGameStore(p, 1000, e);
        Check(g && g->SchemaVersion() == 15, tag + "/game-opens", e);
        Check(ExclusiveBusy(p), tag + "/game-holds-shared-lock");
    }
    Check(ExclusiveFree(p), tag + "/game-released-lock");
    {
        auto w = store::OpenWorldStore(p, e);
        Check(w != nullptr, tag + "/world-opens", e);
        Check(ExclusiveBusy(p), tag + "/world-holds-shared-lock");
    }
    Check(ExclusiveFree(p), tag + "/world-released-lock");
    {
        auto s = store::OpenSocialStore(p, SocialCfg(), store::StoreOptions{}, e);
        Check(s != nullptr, tag + "/social-opens", e);
        Check(ExclusiveBusy(p), tag + "/social-holds-shared-lock");
    }
    Check(ExclusiveFree(p), tag + "/social-released-lock");
    {
        auto r = store::OpenReadyProofPublisher(p, e);
        Check(r != nullptr, tag + "/proof-opens", e);
        Check(ExclusiveBusy(p), tag + "/proof-holds-shared-lock");
    }
    Check(ExclusiveFree(p), tag + "/proof-released-lock");
    {
        services::RegistryBackendError f = services::RegistryBackendError::OpenFailed;
        auto r = services::OpenRegistryBackend(p, e, {}, &f);
        Check(r && f == services::RegistryBackendError::None, tag + "/registry-opens", e);
        Check(ExclusiveBusy(p), tag + "/registry-holds-shared-lock");
    }
    Check(ExclusiveFree(p), tag + "/registry-released-lock");
    // All five together on one file (one Map + Social + Registry on one host): shared owners coexist.
    {
        auto g = store::OpenGameStore(p, 1000, e);
        auto w = store::OpenWorldStore(p, e);
        auto s = store::OpenSocialStore(p, SocialCfg(), store::StoreOptions{}, e);
        auto r = store::OpenReadyProofPublisher(p, e);
        auto b = services::OpenRegistryBackend(p, e);
        Check(g && w && s && r && b, tag + "/all-routes-coexist", e);
    }
}

int main(int argc, char** argv)
{
    const std::string dir = (fs::path(argc > 1 ? argv[1] : ".") / "r07_factory_routing_tmp").u8string();
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);

    // 1. Fresh databases: every default route creates at 15 and holds the lock.
    {
        const std::string p = dir + "/fresh_game.db";
        std::string e;
        { auto g = store::OpenGameStore("sqlite:" + p, 1000, e); Check(g && g->SchemaVersion() == 15, "fresh/game-creates-15", e); }
        Check(RawVersion(p) == 15, "fresh/game-file-at-15");
        const std::string w = dir + "/fresh_world.db";
        { auto s = store::OpenWorldStore(w, e); Check(s != nullptr && RawVersion(w) == 15, "fresh/world-creates-15", e); }
        const std::string s = dir + "/fresh_social.db";
        { auto st = store::OpenSocialStore(s, SocialCfg(), store::StoreOptions{}, e); Check(st && RawVersion(s) == 15, "fresh/social-creates-15", e); }
        const std::string r = dir + "/fresh_proof.db";
        { auto st = store::OpenReadyProofPublisher(r, e); Check(st && RawVersion(r) == 15, "fresh/proof-creates-15", e); }
        const std::string g2 = dir + "/fresh_registry.db";
        { auto st = services::OpenRegistryBackend(g2, e); Check(st && RawVersion(g2) == 15, "fresh/registry-creates-15", e); }
        RoutesHoldLock(dir + "/fresh_all.db", "fresh-all");
    }
    // 2. Existing v15 created by the default raw Database::Open (the pre-L2 production file).
    {
        const std::string p = dir + "/existing.db";
        { auto r = Database::Open(p); Check(r.ok(), "existing/setup-v15"); }
        RoutesHoldLock(p, "existing");
    }
    // 3. The guard runs on the routed handles: out-of-band user_version change -> OwnershipLost (game + world).
    {
        const std::string p = dir + "/trip.db";
        std::string e;
        ownership::ResetForTests();
        auto g = store::OpenGameStore(p, 1000, e);
        auto w = store::OpenWorldStore(p, e);
        Check(g && w, "trip/open", e);
        Check(g && g->CreateAccount("route_user", "secret1").ok(), "trip/game-write-before-ok");
        Check(RawExec(p, "PRAGMA user_version = 14"), "trip/out-of-band-14");
        auto r = g ? g->CreateAccount("route_user2", "secret1") : Result<AccountId>(Error::Io);
        Check(!r.ok() && r.error() == Error::OwnershipLost, "trip/game-OwnershipLost", ToString(r.error()));
        auto a = w ? w->Acquire(store::RegionKey{1, 1, 1}, store::NodeIdentity{2, 200}, 5000)
                   : store::WResult<store::Lease>(store::WErr::Io);
        Check(std::holds_alternative<store::WErr>(a) && std::get<store::WErr>(a) == store::WErr::OwnershipLost,
              "trip/world-OwnershipLost");
        Check(ownership::Tripped(), "trip/process-latch");
        ownership::ResetForTests();
    }
    // 4. Refusals: identity row (identified v15), v14, v16 -> every route refuses, the C3f names are kept.
    {
        const std::string p = dir + "/ident.db";
        {
            deploy::LockStatus s;
            std::string e;
            auto x = deploy::AcquireExclusive(p, s, e);
            std::unique_ptr<Database> init;
            Check(x && offline::InitFresh(p, *x, 15, DbIdentity::Exact("r07-l2-route-id"), "r07l2", init) == OfflineStatus::Ok,
                  "refuse/setup-identified-v15", e);
        }
        std::string e;
        Check(!store::OpenGameStore(p, 1000, e) && Has(e, "IdentityMismatch"), "refuse/identity/game", e);
        Check(!store::OpenWorldStore(p, e) && Has(e, "IdentityMismatch"), "refuse/identity/world", e);
        Check(!store::OpenSocialStore(p, SocialCfg(), store::StoreOptions{}, e) && Has(e, "IdentityMismatch"), "refuse/identity/social", e);
        Check(!store::OpenReadyProofPublisher(p, e) && Has(e, "IdentityMismatch"), "refuse/identity/proof", e);
        services::RegistryBackendError f = services::RegistryBackendError::None;
        Check(!services::OpenRegistryBackend(p, e, {}, &f) && f == services::RegistryBackendError::Refused,
              "refuse/identity/registry-Refused", e);
    }
    {
        const std::string p = dir + "/v14.db";
        { auto r = Database::OpenAtVersionForTest(p, 14); Check(r.ok(), "refuse/setup-v14"); }
        std::string e;
        Check(!store::OpenGameStore(p, 1000, e) && Has(e, "SchemaUpgradeRequired"), "refuse/v14/game", e);
        Check(!store::OpenWorldStore(p, e) && Has(e, "SchemaUpgradeRequired"), "refuse/v14/world", e);
        Check(!store::OpenSocialStore(p, SocialCfg(), store::StoreOptions{}, e) && Has(e, "SchemaUpgradeRequired"), "refuse/v14/social", e);
        Check(!store::OpenReadyProofPublisher(p, e) && Has(e, "SchemaUpgradeRequired"), "refuse/v14/proof", e);
        services::RegistryBackendError f = services::RegistryBackendError::None;
        Check(!services::OpenRegistryBackend(p, e, {}, &f) && f == services::RegistryBackendError::Refused, "refuse/v14/registry-Refused", e);
        Check(RawVersion(p) == 14, "refuse/v14-untouched");
    }
    {
        const std::string p = dir + "/v16.db";
        {
            deploy::LockStatus s;
            std::string e;
            auto x = deploy::AcquireExclusive(p, s, e);
            std::unique_ptr<Database> init;
            Check(x && offline::InitFresh(p, *x, 16, DbIdentity::Exact("r07-l2-route16"), "r07l2", init) == OfflineStatus::Ok,
                  "refuse/setup-v16", e);
        }
        std::string e;
        Check(!store::OpenGameStore(p, 1000, e) && Has(e, "SchemaTooNew"), "refuse/v16/game", e);
        Check(!store::OpenWorldStore(p, e) && Has(e, "SchemaTooNew"), "refuse/v16/world", e);
        Check(!store::OpenSocialStore(p, SocialCfg(), store::StoreOptions{}, e) && Has(e, "SchemaTooNew"), "refuse/v16/social", e);
        Check(!store::OpenReadyProofPublisher(p, e) && Has(e, "SchemaTooNew"), "refuse/v16/proof", e);
    }
    // 5. An offline exclusive holder (migrator / backup) blocks every default route: LockBusy, nothing opened.
    {
        const std::string p = dir + "/busy.db";
        { auto r = Database::Open(p); Check(r.ok(), "busy/setup-v15"); }
        deploy::LockStatus s;
        std::string e;
        auto x = deploy::AcquireExclusive(p, s, e);
        Check(x != nullptr, "busy/exclusive-held", e);
        Check(!store::OpenGameStore(p, 1000, e) && Has(e, "LockBusy"), "busy/game-LockBusy", e);
        Check(!store::OpenWorldStore(p, e) && Has(e, "LockBusy"), "busy/world-LockBusy", e);
        Check(!store::OpenSocialStore(p, SocialCfg(), store::StoreOptions{}, e) && Has(e, "LockBusy"), "busy/social-LockBusy", e);
        Check(!store::OpenReadyProofPublisher(p, e) && Has(e, "LockBusy"), "busy/proof-LockBusy", e);
        services::RegistryBackendError f = services::RegistryBackendError::None;
        Check(!services::OpenRegistryBackend(p, e, {}, &f) && f == services::RegistryBackendError::Refused, "busy/registry-Refused", e);
    }
    // 6. PersistenceService without an opener: fails closed (no raw SqliteGameStore fallback), file not created.
    {
        PersistenceService::Config cfg;
        cfg.dbPath = dir + "/noopener.db";
        cfg.kdfIterations = 1000;
        auto svc = PersistenceService::Start(cfg);
        Check(!svc.ok() && svc.error() == Error::InvalidInput && !fs::exists(fs::u8path(cfg.dbPath)),
              "service/no-opener-InvalidInput-no-file", ToString(svc.error()));
        // With the production opener (StoreFactory) it starts on the capped route.
        cfg.opener = [p = cfg.dbPath](std::string& err) { return store::OpenGameStore(p, 1000, err); };
        auto ok = PersistenceService::Start(cfg);
        Check(ok.ok() && ExclusiveBusy(cfg.dbPath), "service/factory-opener-starts-capped", ToString(ok.error()));
    }

    fs::remove_all(dir, ec);
    std::printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
