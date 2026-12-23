// R-07 L2 option A: DbMode::Legacy15 (CappedOpen.h). The default production database: schema exactly 15 and no
// mmo_db_identity row. Fresh create -> 15, existing v15 opens, v14 / v16 refused, an identity row refused, the
// per-transaction guard trips on an out-of-band user_version / identity change (sticky OwnershipLost + process latch),
// lock semantics equal to the other modes (shared owners coexist, an exclusive holder refuses), no write on refusal.
// Usage: r07_legacy15_tests <scratch dir>
#include "CappedOpen.h"
#include "DeployLock.h"
#include "OwnershipLatch.h"
#include "Persistence.h"
#include "SqliteGameStore.h"
#include "sqlite3.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

using namespace mmo;
using namespace mmo::persist;
namespace fs = std::filesystem;
using deploy::FileDeployLock;
using offline::OfflineStatus;

static int g_fail = 0, g_pass = 0;
static void Check(bool ok, const std::string& name, const std::string& detail = {})
{
    if (ok) { ++g_pass; std::printf("PASS: %s\n", name.c_str()); }
    else { ++g_fail; std::printf("FAIL: %s %s\n", name.c_str(), detail.c_str()); }
    std::fflush(stdout);
}

static const CapPolicy kCreate{DbMode::Legacy15, DbIdentity::Legacy(), true};
static const CapPolicy kOpen{DbMode::Legacy15, DbIdentity::Legacy(), false};

struct Opened {
    std::unique_ptr<FileDeployLock> lock;
    std::unique_ptr<Database> db;
    OpenRefusal why = OpenRefusal::Io;
    std::string detail;
};
static Opened Open(const std::string& p, const CapPolicy& pol)
{
    Opened o;
    o.db = OpenCappedAcquire(p, pol, o.lock, o.why, o.detail);
    return o;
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

// Raw (unlocked, read-only) look at version + identity rows; -1 on failure.
static int RawVersion(const std::string& p, int* identityRows = nullptr)
{
    sqlite3* h = nullptr;
    int v = -1;
    if (sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(h, "PRAGMA user_version", -1, &s, nullptr) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW)
            v = sqlite3_column_int(s, 0);
        sqlite3_finalize(s);
        if (identityRows) {
            *identityRows = -1;
            if (sqlite3_prepare_v2(h, "SELECT count(*) FROM mmo_db_identity", -1, &s, nullptr) == SQLITE_OK &&
                sqlite3_step(s) == SQLITE_ROW)
                *identityRows = sqlite3_column_int(s, 0);
            sqlite3_finalize(s);
        }
    }
    sqlite3_close_v2(h);
    return v;
}

static std::string Slurp(const std::string& p)
{
    std::ifstream f(fs::u8path(p), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

static void MakeV15Closed(const std::string& p)
{
    auto o = Open(p, kCreate);
    Check(o.db && o.db->SchemaVersion() == 15, "setup/v15 " + fs::u8path(p).filename().u8string(), o.detail);
}

int main(int argc, char** argv)
{
    const std::string dir = (fs::path(argc > 1 ? argv[1] : ".") / "r07_legacy15_tmp").u8string();
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);

    // 1. Fresh create (absent file) -> 15, capped, identity table present but no row, WAL on, not lost.
    {
        const std::string p = dir + "/fresh.db";
        auto o = Open(p, kCreate);
        Check(o.db != nullptr && o.why == OpenRefusal::None, "fresh/create-opens", o.detail);
        if (o.db) {
            Check(o.db->SchemaVersion() == 15, "fresh/schema-15");
            Check(o.db->IsCapped() && !o.db->OwnershipLost(), "fresh/capped-not-lost");
            auto g = SqliteGameStore::FromCapped(std::move(o.db), 1000);
            Check(g && g->CreateAccount("fresh_user", "secret1").ok(), "fresh/guarded-write-ok");
        }
        int rows = -2;
        Check(RawVersion(p, &rows) == 15 && rows == 0, "fresh/raw-v15-no-identity-row", std::to_string(rows));
    }
    // 1b. A 0-byte existing file is fresh too (same rule as Database::Open); without allowCreate it is refused.
    {
        const std::string p = dir + "/zero.db";
        { std::ofstream(fs::u8path(p), std::ios::binary); }
        auto r = Open(p, kOpen);
        Check(!r.db && r.why == OpenRefusal::IdentityMissing && fs::file_size(fs::u8path(p)) == 0,
              "fresh/zero-byte-without-allowCreate-refused-untouched", r.detail);
        auto o = Open(p, kCreate);
        Check(o.db && o.db->SchemaVersion() == 15, "fresh/zero-byte-created-at-15", o.detail);
        auto m = Open(dir + "/missing.db", kOpen);
        Check(!m.db && m.why == OpenRefusal::IdentityMissing && !fs::exists(fs::u8path(dir + "/missing.db")),
              "fresh/missing-without-allowCreate-refused-not-created", m.detail);
    }
    // 1c. Fresh create is the same schema as Database::Open (sqlite_master dump equal).
    {
        const std::string a = dir + "/ddl_a.db", b = dir + "/ddl_b.db";
        { auto o = Open(a, kCreate); }
        { auto r = Database::Open(b); Check(r.ok(), "ddl/database-open-fresh"); }
        auto dump = [](const std::string& p) {
            std::string out;
            sqlite3* h = nullptr;
            if (sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
                sqlite3_stmt* s = nullptr;
                if (sqlite3_prepare_v2(h, "SELECT type, name, tbl_name, sql FROM sqlite_master ORDER BY type, name", -1, &s,
                                       nullptr) == SQLITE_OK)
                    while (sqlite3_step(s) == SQLITE_ROW)
                        for (int i = 0; i < 4; ++i) {
                            const unsigned char* t = sqlite3_column_text(s, i);
                            out += t ? reinterpret_cast<const char*>(t) : "";
                            out += i == 3 ? "\n" : "|";
                        }
                sqlite3_finalize(s);
            }
            sqlite3_close_v2(h);
            return out;
        };
        const std::string da = dump(a), db = dump(b);
        Check(!da.empty() && da == db, "ddl/legacy15-create-equals-database-open");
    }
    // 2. Existing closed v15 (created by the default Database::Open) opens with and without allowCreate.
    {
        const std::string p = dir + "/v15.db";
        { auto r = Database::Open(p); Check(r.ok() && r.value()->SchemaVersion() == 15, "existing/setup-database-open-v15"); }
        auto o = Open(p, kOpen);
        Check(o.db && o.db->SchemaVersion() == 15 && o.db->IsCapped(), "existing/v15-opens", o.detail);
        o.db.reset();
        o.lock.reset();
        auto c = Open(p, kCreate);
        Check(c.db && c.db->SchemaVersion() == 15, "existing/v15-opens-with-allowCreate", c.detail);
    }
    // 3. v14 -> BelowRequired, v16 -> AboveCap, both before any write (file bytes unchanged).
    {
        const std::string p = dir + "/v14.db";
        { auto r = Database::OpenAtVersionForTest(p, 14); Check(r.ok(), "refuse/setup-v14"); }
        const std::string before = Slurp(p);
        auto o = Open(p, kCreate);
        Check(!o.db && o.why == OpenRefusal::BelowRequired, "refuse/v14-BelowRequired", ToString(o.why));
        Check(Slurp(p) == before && RawVersion(p) == 14, "refuse/v14-untouched");
        Check(!fs::exists(fs::u8path(p + "-wal")) || fs::file_size(fs::u8path(p + "-wal")) == 0, "refuse/v14-no-wal-written");
    }
    {
        const std::string p = dir + "/v16.db";
        {
            deploy::LockStatus s;
            std::string e;
            auto x = deploy::AcquireExclusive(p, s, e);
            std::unique_ptr<Database> init;
            Check(x && offline::InitFresh(p, *x, 16, DbIdentity::Exact("r07-l2-v16-id"), "r07l2", init) == OfflineStatus::Ok,
                  "refuse/setup-v16", e);
        }
        const std::string before = Slurp(p);
        auto o = Open(p, kCreate);
        Check(!o.db && o.why == OpenRefusal::AboveCap, "refuse/v16-AboveCap", ToString(o.why));
        Check(Slurp(p) == before, "refuse/v16-untouched");
    }
    // 3b. Unversioned non-fresh file (garbage / non-SQLite) -> Io, untouched.
    {
        const std::string p = dir + "/garbage.db";
        { std::ofstream f(fs::u8path(p), std::ios::binary); f << std::string(200, 'x'); }
        auto o = Open(p, kCreate);
        Check(!o.db && o.why == OpenRefusal::Io && Slurp(p) == std::string(200, 'x'), "refuse/garbage-Io-untouched", o.detail);
    }
    // 3c. A non-empty rollback journal next to a v15 file: refused (Io) by the no-write probe BEFORE sqlite3_open,
    //     so SQLite never gets to roll back / delete it (same rule as Database::Open).
    {
        const std::string p = dir + "/hotjournal.db";
        MakeV15Closed(p);
        { std::ofstream f(fs::u8path(p + "-journal"), std::ios::binary); f << std::string(1024, '\xd9'); }
        const std::string before = Slurp(p);
        auto o = Open(p, kCreate);
        Check(!o.db && o.why == OpenRefusal::Io, "refuse/hot-journal-Io", ToString(o.why) + std::string(" ") + o.detail);
        Check(Slurp(p) == before && Slurp(p + "-journal") == std::string(1024, '\xd9'), "refuse/hot-journal-untouched");
    }
    // 4. An identity row present (identified v15) -> IdentityMismatch, untouched.
    {
        const std::string p = dir + "/ident15.db";
        {
            deploy::LockStatus s;
            std::string e;
            auto x = deploy::AcquireExclusive(p, s, e);
            std::unique_ptr<Database> init;
            Check(x && offline::InitFresh(p, *x, 15, DbIdentity::Exact("r07-l2-ident-id"), "r07l2", init) == OfflineStatus::Ok,
                  "identity/setup-v15-with-row", e);
        }
        auto o = Open(p, kCreate);
        Check(!o.db && o.why == OpenRefusal::IdentityMismatch, "identity/row-present-refused", ToString(o.why));
        int rows = -2;
        Check(RawVersion(p, &rows) == 15 && rows == 1, "identity/untouched");
    }
    // 5. Policy validation: Legacy15 + exact id -> Config; V15 + legacy still Config; V1 allowCreate unchanged.
    {
        const std::string p = dir + "/policy.db";
        MakeV15Closed(p);
        auto a = Open(p, CapPolicy{DbMode::Legacy15, DbIdentity::Exact("r07-l2-policy-id"), false});
        Check(!a.db && a.why == OpenRefusal::Config, "policy/legacy15-exact-id-Config", a.detail);
        auto b = Open(p, CapPolicy{DbMode::V15, DbIdentity::Legacy(), false});
        Check(!b.db && b.why == OpenRefusal::Config, "policy/v15-legacy-still-Config", b.detail);
        auto c = Open(p, CapPolicy{DbMode::V1, DbIdentity::Legacy(), false});
        Check(!c.db && c.why == OpenRefusal::AboveCap, "policy/v1-still-refuses-v15", ToString(c.why));
    }
    // 6. Out-of-band user_version change trips the guard: sticky OwnershipLost, OwnershipLost error, process latch.
    {
        const std::string p = dir + "/trip_version.db";
        MakeV15Closed(p);
        ownership::ResetForTests();
        auto o = Open(p, kOpen);
        Database* raw = o.db.get();
        auto g = SqliteGameStore::FromCapped(std::move(o.db), 1000);
        Check(g && g->CreateAccount("before_trip", "secret1").ok(), "trip-version/write-before-ok");
        Check(RawExec(p, "PRAGMA user_version = 14"), "trip-version/out-of-band-set-14");
        auto r = g ? g->CreateAccount("after_trip", "secret1") : Result<AccountId>(Error::Io);
        Check(!r.ok() && r.error() == Error::OwnershipLost, "trip-version/write-after-OwnershipLost", ToString(r.error()));
        Check(raw->OwnershipLost() && ownership::Tripped(), "trip-version/sticky-and-latched");
        Check(RawExec(p, "PRAGMA user_version = 15"), "trip-version/restore-15");
        auto r2 = g ? g->CreateAccount("after_restore", "secret1") : Result<AccountId>(Error::Io);
        Check(!r2.ok() && r2.error() == Error::OwnershipLost, "trip-version/sticky-after-restore");
        ownership::ResetForTests();
    }
    // 6b. Out-of-band identity row insert trips (legacy expectation: still no row).
    {
        const std::string p = dir + "/trip_identity.db";
        MakeV15Closed(p);
        ownership::ResetForTests();
        auto o = Open(p, kOpen);
        Database* raw = o.db.get();
        auto g = SqliteGameStore::FromCapped(std::move(o.db), 1000);
        Check(RawExec(p, "INSERT INTO mmo_db_identity(k, db_instance_id, created_by) VALUES(1, 'r07-l2-sneaky-id', 'oob')"),
              "trip-identity/out-of-band-insert");
        auto r = g ? g->CreateAccount("after_ident", "secret1") : Result<AccountId>(Error::Io);
        Check(!r.ok() && r.error() == Error::OwnershipLost && raw->OwnershipLost() && ownership::Tripped(),
              "trip-identity/write-after-OwnershipLost", ToString(r.error()));
        ownership::ResetForTests();
    }
    // 6c. Out-of-band bump to 16 trips as well (above the cap).
    {
        const std::string p = dir + "/trip_16.db";
        MakeV15Closed(p);
        ownership::ResetForTests();
        auto o = Open(p, kOpen);
        auto g = SqliteGameStore::FromCapped(std::move(o.db), 1000);
        Check(RawExec(p, "PRAGMA user_version = 16"), "trip-16/out-of-band-set-16");
        auto r = g ? g->CreateAccount("after_16", "secret1") : Result<AccountId>(Error::Io);
        Check(!r.ok() && r.error() == Error::OwnershipLost, "trip-16/write-after-OwnershipLost", ToString(r.error()));
        ownership::ResetForTests();
    }
    // 7. Lock semantics = the other modes: shared owners coexist (one Map process opens game + world + proof on one
    //    file); an EXCLUSIVE holder (offline migrator) refuses with LockBusy, and a Legacy15 owner blocks exclusive.
    {
        const std::string p = dir + "/lock.db";
        MakeV15Closed(p);
        auto a = Open(p, kOpen);
        auto b = Open(p, kOpen);
        Check(a.db && b.db, "lock/two-shared-owners-coexist (as V1/V15/V16)", a.detail + b.detail);
        deploy::LockStatus s;
        std::string e;
        auto x = deploy::AcquireExclusive(p, s, e);
        Check(!x && s == deploy::LockStatus::Busy, "lock/exclusive-refused-while-legacy15-open");
        a.db.reset();
        a.lock.reset();
        b.db.reset();
        b.lock.reset();
        x = deploy::AcquireExclusive(p, s, e);
        Check(x != nullptr, "lock/exclusive-after-close", e);
        auto c = Open(p, kOpen);
        Check(!c.db && c.why == OpenRefusal::LockBusy, "lock/legacy15-refused-while-exclusive-held", ToString(c.why));
    }
    // 8. Wrong lock (another database's lock) -> Config (OpenCapped with an explicit lock).
    {
        const std::string p = dir + "/wl.db", q = dir + "/wl_other.db";
        MakeV15Closed(p);
        deploy::LockStatus s;
        std::string e;
        auto other = deploy::AcquireShared(q, s, e);
        OpenRefusal why = OpenRefusal::None;
        std::string d;
        auto db = other ? OpenCapped(p, kOpen, *other, why, d) : nullptr;
        Check(!db && why == OpenRefusal::Config, "lock/foreign-lock-Config", d);
    }

    fs::remove_all(dir, ec);
    std::printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
