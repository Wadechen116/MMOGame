// R-07 lane L1: the public SQLite adoption entry points refuse uncapped or ownership-lost handles
// (SqliteGameStore::OpenProfile(Legacy), SqliteSocialStore::OpenProfile(Legacy), WorldStore::OpenCapped,
// PartyAuthorityStore::FromCapped), while the default Legacy raw paths (Open(path), factory default,
// WorldStore::Open(Legacy) on a raw handle) keep working unchanged. Usage: r07_sqlite_entry_tests <scratch dir>
#include "CappedOpen.h"
#include "DeployLock.h"
#include "PartyAuthorityStore.h"
#include "Persistence.h"
#include "SqliteGameStore.h"
#include "SqliteSocialStore.h"
#include "StoreFactory.h"
#include "WorldStore.h"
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
using store::ExperienceProfile;

static int g_fail = 0, g_pass = 0;
static void Check(bool ok, const std::string& name, const std::string& detail = {})
{
    if (ok) { ++g_pass; std::printf("PASS: %s\n", name.c_str()); }
    else { ++g_fail; std::printf("FAIL: %s %s\n", name.c_str(), detail.c_str()); }
    std::fflush(stdout);
}
static bool Has(const std::string& s, const char* needle) { return s.find(needle) != std::string::npos; }

static const char* kId = "r07-l1-entry-id";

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

static std::unique_ptr<Database> Raw(const std::string& p)
{
    auto r = Database::Open(p);
    return r ? std::move(r.value()) : nullptr;
}

int main(int argc, char** argv)
{
    const std::string dir = (fs::path(argc > 1 ? argv[1] : ".") / "r07_sqlite_entry_tmp").u8string();
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const std::string p = dir + "/v15.db";
    {
        deploy::LockStatus s;
        std::string e;
        auto x = deploy::AcquireExclusive(p, s, e);
        std::unique_ptr<Database> init;
        const bool ok = x && offline::InitFresh(p, *x, 15, DbIdentity::Exact(kId), "r07l1", init) == OfflineStatus::Ok;
        Check(ok, "setup/initfresh-v15", e);
        if (!ok) return 1;
    }

    // 1. Uncapped (raw Database::Open) handles: every public adopter refuses, by its cap check.
    {
        std::string e;
        auto g = SqliteGameStore::OpenProfile(Raw(p), ExperienceProfile::Legacy, 1000, e);
        Check(!g && e == "OpenProfile(Legacy): handle is not capped", "raw/game-openprofile-legacy-refused", e);
        auto so = store::SqliteSocialStore::OpenProfile(Raw(p), ExperienceProfile::Legacy, SocialCfg(), e);
        Check(!so && e == "OpenProfile: handle is not capped", "raw/social-openprofile-legacy-refused", e);
        auto sf = store::SqliteSocialStore::FromCapped(Raw(p), SocialCfg(), e);
        Check(!sf && e == "FromCapped: handle is not capped", "raw/social-fromcapped-refused-by-own-check", e);
        auto d = Raw(p);
        Check(d && !d->IsCapped(), "raw/handle-uncapped");
        if (d) {
            auto w = store::WorldStore::OpenCapped(*d, ExperienceProfile::Legacy, e);
            Check(!w && e == "WorldStore::OpenCapped: handle is not capped", "raw/world-opencapped-refused", e);
            auto pa = store::PartyAuthorityStore::FromCapped(*d, {}, e);
            Check(!pa && e == "PartyAuthorityStore::FromCapped: handle is not capped", "raw/party-fromcapped-refused", e);
            // R-07 L2 (S7 closed): WorldStore::Open(Legacy) no longer takes a raw handle either.
            auto wl = store::WorldStore::Open(*d, ExperienceProfile::Legacy, e);
            Check(!wl && e == "WorldStore::Open(Legacy): handle is not capped", "raw/world-open-legacy-refused", e);
        }
    }
    // 2. Test-only raw entries still work; the default factory (R-07 L2) is capped: on this IDENTIFIED v15 it needs
    //    the trusted id (capped V15 Exact) and refuses without it (capped Legacy15: no identity row allowed).
    {
        std::string e;
        auto g = SqliteGameStore::OpenUncappedForTest(p, 1000);
        Check(g.ok() && g.value()->ExpProfile() == ExperienceProfile::Legacy, "legacy/game-open-uncapped-for-test");
        auto s = store::SqliteSocialStore::OpenUncappedForTest(p, SocialCfg(), e);
        Check(s && s->ExpProfile() == ExperienceProfile::Legacy, "legacy/social-open-uncapped-for-test", e);
        store::StoreOptions o;
        o.dbInstanceId = kId;
        auto fg = store::OpenGameStore(p, 1000, o, e);
        Check(fg != nullptr, "legacy/factory-game-identified-with-id-accepted", e);
        auto fs2 = store::OpenSocialStore(p, SocialCfg(), o, e);
        Check(fs2 != nullptr, "legacy/factory-social-identified-with-id-accepted", e);
        auto ng = store::OpenGameStore(p, 1000, store::StoreOptions{}, e);
        Check(!ng && Has(e, "IdentityMismatch"), "legacy/factory-game-identified-without-id-refused", e);
        auto ns = store::OpenSocialStore(p, SocialCfg(), store::StoreOptions{}, e);
        Check(!ns && Has(e, "IdentityMismatch"), "legacy/factory-social-identified-without-id-refused", e);
    }
    // 3. Positive control: live capped handles are adopted by every strict entry point.
    {
        std::string e;
        std::unique_ptr<FileDeployLock> l1, l2, l3;
        auto a = Capped(p, l1);
        auto g = a ? SqliteGameStore::OpenProfile(std::move(a), ExperienceProfile::Legacy, 1000, e) : nullptr;
        Check(g != nullptr, "capped/game-openprofile-legacy-adopted", e);
        auto b = Capped(p, l2);
        auto s = b ? store::SqliteSocialStore::OpenProfile(std::move(b), ExperienceProfile::Legacy, SocialCfg(), e) : nullptr;
        Check(s != nullptr, "capped/social-openprofile-legacy-adopted", e);
        auto c = Capped(p, l3);
        Check(c && c->IsCapped(), "capped/setup");
        if (c) {
            auto w = store::WorldStore::OpenCapped(*c, ExperienceProfile::Legacy, e);
            Check(w != nullptr, "capped/world-opencapped-adopted", e);
            auto pa = store::PartyAuthorityStore::FromCapped(*c, {}, e);
            Check(pa != nullptr, "capped/party-fromcapped-adopted", e);
        }
    }
    // 4. Ownership-lost capped handles: refused. Last: trips the process ownership latch.
    {
        std::unique_ptr<FileDeployLock> l1, l2, l3;
        auto a = Capped(p, l1);
        auto b = Capped(p, l2);
        auto c = Capped(p, l3);
        Check(a && b && c, "lost/setup");
        if (a && b && c) {
            sqlite3* o = nullptr;
            sqlite3_open_v2(p.c_str(), &o, SQLITE_OPEN_READWRITE, nullptr);
            sqlite3_busy_timeout(o, 5000);
            sqlite3_exec(o, "PRAGMA user_version=14", nullptr, nullptr, nullptr);
            sqlite3_close_v2(o);
            for (Database* d : {a.get(), b.get(), c.get()}) {
                sqlite3_exec(d->Handle(), "BEGIN", nullptr, nullptr, nullptr);
                detail::CapGuardCheck(d->Handle());
                sqlite3_exec(d->Handle(), "ROLLBACK", nullptr, nullptr, nullptr);
            }
            Check(a->OwnershipLost() && b->OwnershipLost() && c->OwnershipLost() && c->IsCapped(), "lost/tripped");
            std::string e;
            auto g = SqliteGameStore::OpenProfile(std::move(a), ExperienceProfile::Legacy, 1000, e);
            Check(!g && e == "OpenProfile(Legacy): handle is not capped", "lost/game-openprofile-legacy-refused", e);
            auto s = store::SqliteSocialStore::OpenProfile(std::move(b), ExperienceProfile::Legacy, SocialCfg(), e);
            Check(!s, "lost/social-openprofile-legacy-refused", e);
            auto w = store::WorldStore::OpenCapped(*c, ExperienceProfile::Legacy, e);
            Check(!w && e == "WorldStore::OpenCapped: handle is not capped", "lost/world-opencapped-refused", e);
            auto pa = store::PartyAuthorityStore::FromCapped(*c, {}, e);
            Check(!pa && e == "PartyAuthorityStore::FromCapped: handle is not capped", "lost/party-fromcapped-refused", e);
        }
    }
    fs::remove_all(dir, ec);
    std::printf("r07_sqlite_entry_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
