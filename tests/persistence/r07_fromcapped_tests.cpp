// R-07: SqliteGameStore::FromCapped / SqliteSocialStore::FromCapped fail closed on a handle with no CapToken
// installed (or a poisoned one). Positive control: a real OpenCappedAcquire handle is adopted.
#include "CappedOpen.h"
#include "DeployLock.h"
#include "Persistence.h"
#include "SqliteGameStore.h"
#include "SqliteSocialStore.h"
#include "sqlite3.h"

#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>

using namespace mmo;
using namespace mmo::persist;
namespace fs = std::filesystem;
using deploy::FileDeployLock;
using offline::OfflineStatus;

static int g_fail = 0, g_pass = 0;
static void Check(bool ok, const std::string& name)
{
    if (ok) { ++g_pass; std::printf("PASS: %s\n", name.c_str()); }
    else { ++g_fail; std::printf("FAIL: %s\n", name.c_str()); }
    std::fflush(stdout);
}

static const char* kId = "r07-fromcapped-id";
static std::string g_dir;

static store::social::SocialConfig SocialCfg()
{
    store::social::SocialConfig c;
    c.self = store::NodeIdentity{21, 1};
    c.world = 7;
    return c;
}

static std::unique_ptr<Database> Capped(const std::string& p, std::unique_ptr<FileDeployLock>& lock)
{
    OpenRefusal why = OpenRefusal::Io;
    std::string d;
    return OpenCappedAcquire(p, CapPolicy{DbMode::V15, DbIdentity::Exact(kId), false}, lock, why, d);
}

int main(int argc, char** argv)
{
    g_dir = (fs::path(argc > 1 ? argv[1] : ".") / "r07_fromcapped_tmp").u8string();
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir);
    const std::string p = g_dir + "/v15.db";

    // 1. Uncapped handles from the offline seam (exclusive lock held): IsCapped false, both FromCapped refuse.
    {
        deploy::LockStatus s;
        std::string e;
        auto x = deploy::AcquireExclusive(p, s, e);
        std::unique_ptr<Database> init;
        const bool ok = x && offline::InitFresh(p, *x, 15, DbIdentity::Exact(kId), "r07", init) == OfflineStatus::Ok;
        Check(ok, "setup/initfresh-v15");
        if (!ok) return 1;
        Check(!init->IsCapped(), "uncapped/iscapped-false");
        Check(!SqliteGameStore::FromCapped(std::move(init), 1000), "uncapped/game-fromcapped-refused");
        std::unique_ptr<Database> raw;
        Check(offline::OpenOffline(p, *x, raw) == OfflineStatus::Ok && raw && !raw->IsCapped(), "uncapped/openoffline");
        std::string err;
        Check(!store::SqliteSocialStore::FromCapped(std::move(raw), SocialCfg(), err), "uncapped/social-fromcapped-refused");
        Check(err.find("not capped") != std::string::npos, "uncapped/social-refused-by-cap-check");
    }
    // 2. Null handle still refused.
    {
        std::string err;
        Check(!SqliteGameStore::FromCapped(nullptr, 1000), "null/game");
        Check(!store::SqliteSocialStore::FromCapped(nullptr, SocialCfg(), err), "null/social");
    }
    // 3. Positive control: a capped handle is adopted by both stores.
    {
        std::unique_ptr<FileDeployLock> l1, l2;
        auto a = Capped(p, l1);
        Check(a && a->IsCapped(), "capped/iscapped-true");
        Check(a && SqliteGameStore::FromCapped(std::move(a), 1000) != nullptr, "capped/game-adopted");
        auto b = Capped(p, l2);
        std::string err;
        Check(b && store::SqliteSocialStore::FromCapped(std::move(b), SocialCfg(), err) != nullptr, "capped/social-adopted");
    }
    // 4. Poisoned capped handle (ownership lost): both refuse. Last: trips the process ownership latch.
    {
        std::unique_ptr<FileDeployLock> l1, l2;
        auto a = Capped(p, l1);
        auto b = Capped(p, l2);
        Check(a && b, "lost/setup");
        if (a && b) {
            sqlite3* o = nullptr;
            sqlite3_open_v2(p.c_str(), &o, SQLITE_OPEN_READWRITE, nullptr);
            sqlite3_busy_timeout(o, 5000);
            sqlite3_exec(o, "PRAGMA user_version=14", nullptr, nullptr, nullptr);
            sqlite3_close_v2(o);
            for (Database* d : {a.get(), b.get()}) {
                sqlite3_exec(d->Handle(), "BEGIN", nullptr, nullptr, nullptr);
                detail::CapGuardCheck(d->Handle());
                sqlite3_exec(d->Handle(), "ROLLBACK", nullptr, nullptr, nullptr);
            }
            Check(a->OwnershipLost() && b->OwnershipLost(), "lost/tripped");
            Check(!SqliteGameStore::FromCapped(std::move(a), 1000), "lost/game-refused");
            std::string err;
            Check(!store::SqliteSocialStore::FromCapped(std::move(b), SocialCfg(), err), "lost/social-refused");
            // Refused up front by the cap check (not later by some schema read on the poisoned handle).
            Check(err.find("not capped") != std::string::npos, "lost/social-refused-by-cap-check");
        }
    }
    fs::remove_all(g_dir, ec);
    std::printf("r07_fromcapped_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
