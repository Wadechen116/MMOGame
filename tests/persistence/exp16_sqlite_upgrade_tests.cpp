// Schema16 step B: SQLite schema 16 + offline::MigrateV15ToV16 (needs real file locks: run on Windows, not /mnt/c 9p).
// Usage: exp16_sqlite_upgrade_tests <work dir>. Fixtures live in <work dir>/exp16_sqlite_<pid>/ and are removed when
// the run passes. Prints "PASS: <id>" / "FAIL: <id>" and a summary line.
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "CappedOpen.h"
#include "Crypto.h"
#include "DeployLock.h"
#include "Exp16Migration.h"
#include "Persistence.h"
#include "SqliteGameStore.h"
#include "sqlite3.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define MMO_GETPID _getpid
#else
#include <unistd.h>
#define MMO_GETPID getpid
#endif

namespace mmo::persist::detail { int LatestSchemaVersion(); }

using namespace mmo;
using namespace mmo::persist;
namespace fs = std::filesystem;
using deploy::FileDeployLock;
using offline::OfflineStatus;
namespace X = offline::exp16;

static int g_pass = 0, g_fail = 0;
static void Check(bool ok, const std::string& name, const std::string& detail = "")
{
    if (ok) { ++g_pass; std::printf("PASS: %s\n", name.c_str()); }
    else { ++g_fail; std::printf("FAIL: %s %s\n", name.c_str(), detail.c_str()); }
    std::fflush(stdout);
}

static std::string g_dir;
static int g_seq = 0;
static std::string NewPath(const std::string& tag) { return g_dir + "/" + tag + "_" + std::to_string(++g_seq) + ".db"; }
static bool Exists(const std::string& p) { std::error_code ec; return fs::exists(fs::u8path(p), ec); }
static std::string Bytes(const std::string& p)
{
    std::ifstream in(fs::u8path(p), std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}
static std::string Sha(const std::string& p)
{
    const std::string b = Bytes(p);
    auto d = crypto::Sha256(reinterpret_cast<const uint8_t*>(b.data()), b.size());
    return crypto::ToHex(d.data(), d.size());
}
// SHA-256 of the main file + which sidecars exist (a cleanly closed WAL database has none).
static std::string Snapshot(const std::string& p)
{
    std::string s = Sha(p);
    for (const char* sfx : {"-wal", "-shm", "-journal"}) s += Exists(p + sfx) ? std::string("|1") + sfx : std::string("|0") + sfx;
    return s;
}

struct Raw {
    sqlite3* h = nullptr;
    explicit Raw(const std::string& p) { sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READWRITE, nullptr); sqlite3_busy_timeout(h, 5000); }
    ~Raw() { sqlite3_close_v2(h); }
    std::string Exec(const std::string& sql)
    {
        char* err = nullptr;
        int rc = sqlite3_exec(h, sql.c_str(), nullptr, nullptr, &err);
        std::string m = rc == SQLITE_OK ? "" : (err ? err : "error");
        sqlite3_free(err);
        return m;
    }
    std::string Text(const std::string& sql)
    {
        sqlite3_stmt* s = nullptr;
        std::string out = "<none>";
        if (sqlite3_prepare_v2(h, sql.c_str(), -1, &s, nullptr) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW) {
            auto* t = reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
            out = t ? t : "<null>";
        }
        sqlite3_finalize(s);
        return out;
    }
    // Every row, columns joined by '|', rows by '\n'.
    std::string Dump(const std::string& sql)
    {
        sqlite3_stmt* s = nullptr;
        std::string out;
        if (sqlite3_prepare_v2(h, sql.c_str(), -1, &s, nullptr) != SQLITE_OK) return "<prepare failed>";
        while (sqlite3_step(s) == SQLITE_ROW) {
            for (int i = 0; i < sqlite3_column_count(s); ++i) {
                auto* t = reinterpret_cast<const char*>(sqlite3_column_text(s, i));
                out += (i ? "|" : "") + std::string(t ? t : "<null>");
            }
            out += "\n";
        }
        sqlite3_finalize(s);
        return out;
    }
};

static std::unique_ptr<FileDeployLock> Lock(const std::string& db, deploy::LockMode m)
{
    deploy::LockStatus st;
    std::string e;
    auto l = FileDeployLock::Acquire(db, m, st, e);
    if (!l) std::printf("  lock acquire failed: %s %s\n", deploy::ToString(st), e.c_str());
    return l;
}
static std::unique_ptr<FileDeployLock> Excl(const std::string& db) { return Lock(db, deploy::LockMode::Exclusive); }

static const std::string kId = "exp16_test_instance_01";

// Only fixture setup is cached. Every migration/open/refusal below still runs
// on its own freshly copied database, lock and handle. No live handle is cached.
static void FixtureRequire(bool ok, const std::string& detail)
{
    if (!ok) {
        Check(false, "fixture-prerequisite", detail);
        throw std::runtime_error(detail);
    }
}
static void RequireStandalone(const std::string& p)
{
    std::error_code ec;
    const auto main = fs::symlink_status(fs::u8path(p), ec);
    FixtureRequire(!ec && fs::is_regular_file(main), "template/clone main must be a regular file: " + p);
    for (const char* suffix : {"-wal", "-shm", "-journal"}) {
        ec.clear();
        const auto side = fs::symlink_status(fs::u8path(p + suffix), ec);
        const bool absent = side.type() == fs::file_type::not_found &&
                            (!ec || ec == std::errc::no_such_file_or_directory);
        FixtureRequire(absent, "refuse sidecar or stat error; no recovery/repair: " + p + suffix);
    }
    FixtureRequire(!Bytes(p).empty(), "template/clone main must be readable and nonempty: " + p);
}
static std::string MakeFreshDirect(const std::string& tag, int version)
{
    const std::string p = NewPath(tag);
    auto x = Excl(p);
    std::unique_ptr<Database> db;
    const OfflineStatus status = x ? offline::InitFresh(p, *x, version, DbIdentity::Exact(kId),
                                                       "exp16_sqlite_upgrade_tests", db) : OfflineStatus::Io;
    FixtureRequire(status == OfflineStatus::Ok && db != nullptr,
                   "official InitFresh v" + std::to_string(version) + ": " + offline::ToString(status));
    // Finish official initialization while still holding EX, then close before
    // sealing/copying the main file. Never copy a WAL-dependent image.
    int frames = -1, checkpointed = -1;
    FixtureRequire(sqlite3_wal_checkpoint_v2(db->Handle(), nullptr, SQLITE_CHECKPOINT_TRUNCATE,
                                           &frames, &checkpointed) == SQLITE_OK,
                   "fixture initialization checkpoint failed");
    db.reset();
    RequireStandalone(p);
    return p;
}
// Refuse destination collisions before creating the main file. A dangling link,
// directory, sidecar or stat failure is a collision too; never clean/repair it.
static bool CopyFixtureMain(const std::string& source, const std::string& destination)
{
    for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
        std::error_code ec;
        const auto status = fs::symlink_status(fs::u8path(destination + suffix), ec);
        if (status.type() != fs::file_type::not_found ||
            (ec && ec != std::errc::no_such_file_or_directory)) return false;
    }
    std::error_code ec;
    return fs::copy_file(fs::u8path(source), fs::u8path(destination), fs::copy_options::none, ec) && !ec;
}
struct FixtureTemplate { std::string path, sha256; };
static FixtureTemplate g_v15Template; // Paths/hashes only; no handle or lock survives a call.
static std::string MakeFresh(const std::string& tag, int version)
{
    // Fresh16 schema comparison and direct API rejection tests retain real InitFresh.
    if (version != 15) return MakeFreshDirect(tag, version);
    if (g_v15Template.path.empty()) {
        const std::string path = MakeFreshDirect("canonical_empty_v15", 15);
        g_v15Template = {path, Sha(path)};
    }
    const std::string p = NewPath(tag);
    auto sourceLock = Excl(g_v15Template.path);
    auto destinationLock = Excl(p);
    FixtureRequire(sourceLock && destinationLock, "clone requires distinct source and destination EX locks");
    RequireStandalone(g_v15Template.path);
    FixtureRequire(Sha(g_v15Template.path) == g_v15Template.sha256, "sealed v15 template changed before copy");
    FixtureRequire(CopyFixtureMain(g_v15Template.path, p),
                   "refuse occupied destination/main sidecars or create-new copy failure");
    RequireStandalone(p);
    FixtureRequire(Sha(p) == g_v15Template.sha256, "fresh v15 clone does not match sealed template");
    RequireStandalone(g_v15Template.path);
    FixtureRequire(Sha(g_v15Template.path) == g_v15Template.sha256, "sealed v15 template changed during copy");
    return p;
}
static void TestFixtureCloneIsolation()
{
    const std::string first = MakeFresh("clone_isolation_first", 15);
    const std::string second = MakeFresh("clone_isolation_second", 15);
    Check(first != second && Sha(first) == Sha(second), "fixture-clones-distinct-equal-preimages");
    for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
        const std::string target = NewPath("clone_occupied_destination");
        auto destinationLock = Excl(target);
        auto sourceLock = Excl(g_v15Template.path);
        FixtureRequire(destinationLock && sourceLock, "collision control requires source/destination EX locks");
        const std::string occupied = target + suffix;
        { std::ofstream out(fs::u8path(occupied), std::ios::binary); out << "owned-negative-control";
          FixtureRequire(bool(out), "create collision control failed"); }
        const std::string before = Bytes(occupied);
        const bool refused = !CopyFixtureMain(g_v15Template.path, target);
        Check(refused && Bytes(occupied) == before &&
              (std::string(suffix).empty() || !Exists(target)) &&
              Sha(g_v15Template.path) == g_v15Template.sha256,
              "fixture-reject-destination" + std::string(suffix) + "-without-change");
    }

    {
        auto x = Excl(first);
        FixtureRequire(x != nullptr, "isolation mutation requires its own EX lock");
        Raw r(first);
        FixtureRequire(r.Exec("INSERT INTO accounts(id,username,password_hash) VALUES(1,'clonecheck','x')").empty(),
                       "clone isolation control mutation failed");
    }
    RequireStandalone(first);
    RequireStandalone(second);
    Check(Sha(first) != Sha(second) && Sha(second) == g_v15Template.sha256,
          "fixture-clone-mutation-isolated");
    auto x = Excl(g_v15Template.path);
    FixtureRequire(x != nullptr, "template verification requires EX lock");
    RequireStandalone(g_v15Template.path);
    Check(Sha(g_v15Template.path) == g_v15Template.sha256, "fixture-template-unchanged-after-clone-mutation");
}

// Seeds accounts / characters / an inventory row / a guild / a lease / legacy kill receipts on a CLOSED v15 file.
struct Seed { int64_t id, level, exp, dv; };
static const std::vector<Seed> kSeeds = {
    {1, 1, 0, 0},              // unchanged (0 -> 0)
    {2, 1, 50, 4},             // 50/100 -> 5/10
    {3, 1, 100, 0},            // full stays full: 100/100 -> 10/10, level NOT advanced
    {4, 10, 1000, 2},
    {5, 44, 3731849658LL, 9},  // full at the last exact legacy level
    {6, 45, 4294967295LL, 1},  // capped legacy level, full -> 911250
    {7, 50, 12345, 0},
    {8, 100, 0, 0},            // unchanged
    {9, 100, 2147483648LL, 5},
};
static bool SeedV15(const std::string& p, const std::vector<Seed>& seeds, std::string& err)
{
    Raw r(p);
    std::string sql = "BEGIN; INSERT INTO accounts(id, username, password_hash) VALUES (1, 'acct1', 'x');";
    for (const auto& s : seeds) {
        sql += "INSERT INTO characters(id, account_id, name, class_id, level, exp, gold, data_version) VALUES (" +
               std::to_string(s.id) + ", 1, 'c" + std::to_string(s.id) + "', 1, " + std::to_string(s.level) + ", " +
               std::to_string(s.exp) + ", " + std::to_string(s.id * 11) + ", " + std::to_string(s.dv) + ");";
    }
    sql += "INSERT INTO inventory(character_id, slot, item_id, count) VALUES (2, 0, 7, 3);"
           "INSERT INTO guilds(id, name, leader_id) VALUES (1, 'g1', 2);"
           "INSERT INTO guild_members(guild_id, character_id, rank) VALUES (1, 2, 2);"
           "INSERT INTO world_kills(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq)"
           "  VALUES (1, 100, 1, 2, 9, 9, 1), (1, 101, 1, 3, 9, 10, 2);"
           "COMMIT;";
    err = r.Exec(sql);
    return err.empty();
}

static OfflineStatus Upgrade(const std::string& p, offline::Exp16UpgradeReport* rep = nullptr, bool* fkOnAfter = nullptr)
{
    auto x = Excl(p);
    if (!x) return OfflineStatus::Io;
    std::unique_ptr<Database> db;
    OfflineStatus s = offline::OpenOffline(p, *x, db);
    if (s != OfflineStatus::Ok) return s;
    s = offline::MigrateV15ToV16(*db, p, *x, "exp16_sqlite_upgrade_tests", std::string(64, 'a'), rep);
    if (fkOnAfter) {
        sqlite3_stmt* st = nullptr;
        *fkOnAfter = sqlite3_prepare_v2(db->Handle(), "PRAGMA foreign_keys", -1, &st, nullptr) == SQLITE_OK &&
                     sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 1;
        sqlite3_finalize(st);
    }
    return s;
}

static std::string Row(const std::string& p, CharacterId cid);
static TransferTicketIssue Ticket(uint8_t tag);
static const char* kSchemaDump = "SELECT type, name, tbl_name, sql FROM sqlite_schema ORDER BY type, name";

// ---------------- T1: fresh v16 schema == upgraded v15 -> 16 schema ----------------
static void TestSchemaEquivalence()
{
    const std::string fresh = MakeFresh("fresh16", 16);
    const std::string up = MakeFresh("up15", 15);
    std::string err;
    Check(SeedV15(up, kSeeds, err), "T1-seed", err);
    offline::Exp16UpgradeReport rep;
    const OfflineStatus s = Upgrade(up, &rep);
    Check(s == OfflineStatus::Ok, "T1-upgrade-ok", std::string(offline::ToString(s)) + " " + rep.detail);
    Raw a(fresh), b(up);
    const std::string da = a.Dump(kSchemaDump), db = b.Dump(kSchemaDump);
    Check(!da.empty() && da == db, "T1-schema-dump-equal", "\n--fresh--\n" + da + "--upgraded--\n" + db);
    Check(a.Text("PRAGMA user_version") == "16" && b.Text("PRAGMA user_version") == "16", "T1-both-v16");
    const char* prof = "SELECT k, exp_curve_version, max_level, exp_cap, curve_sha256, legacy_max_level, legacy_curve_sha256 FROM mmo_exp_profile";
    Check(a.Dump(prof) == b.Dump(prof) && !a.Dump(prof).empty(), "T1-profile-equal");
    Check(a.Text("SELECT backup_sha256 FROM mmo_exp_profile") == "<null>" &&
          b.Text("SELECT backup_sha256 FROM mmo_exp_profile") == std::string(64, 'a'), "T1-backup-digest-recorded");
    Check(a.Dump("PRAGMA foreign_key_check").empty() && b.Dump("PRAGMA foreign_key_check").empty(), "T1-fk-check-empty");
    Check(a.Text("PRAGMA integrity_check") == "ok" && b.Text("PRAGMA integrity_check") == "ok", "T1-integrity-ok");
    // Immutability of profile + audit.
    Check(!b.Exec("UPDATE mmo_exp_profile SET migrated_by = 'x'").empty(), "T1-profile-no-update");
    Check(!b.Exec("DELETE FROM mmo_exp_profile").empty(), "T1-profile-no-delete");
    Check(!a.Exec("INSERT INTO mmo_exp_profile(k, exp_curve_version, max_level, exp_cap, curve_sha256, legacy_max_level, legacy_curve_sha256, migrated_by, migrated_db_ms) SELECT 1, 16, 1000, 9223372036854775807, curve_sha256, 100, legacy_curve_sha256, 'x', 1 FROM mmo_exp_profile").empty(),
          "T1-profile-no-second-insert");
    Check(!b.Exec("UPDATE mmo_exp16_migration SET new_exp = 0").empty() && !b.Exec("DELETE FROM mmo_exp16_migration").empty(),
          "T1-audit-immutable");
    // New CHECKs.
    Check(!a.Exec("INSERT INTO accounts(id, username, password_hash) VALUES (1, 'u1', 'x');"
                  "INSERT INTO characters(account_id, name, class_id, level) VALUES (1, 'lv1001', 1, 1001)").empty(),
          "T1-level-1001-refused");
    Check(a.Exec("INSERT INTO characters(account_id, name, class_id, level) VALUES (1, 'lv1000', 1, 1000)").empty() &&
          a.Text("SELECT exp_curve_version FROM characters WHERE name = 'lv1000'") == "16", "T1-level-1000-default-curve-16");
    Check(!a.Exec("INSERT INTO characters(account_id, name, class_id, exp_curve_version) VALUES (1, 'cv15', 1, 15)").empty(),
          "T1-curve-version-15-refused");
    // world_kills contract (shared with PG step C): legacy_v15 (no default) + 6 after-columns.
    const std::string k = "INSERT INTO world_kills(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq, legacy_v15, level_after, exp_after, exp_applied, exp_capped, gold_after, data_version_after) VALUES ";
    int e = 100;
    auto kill = [&](const std::string& legacy, const std::string& vals) {
        ++e;
        return a.Exec(k + "(1, " + std::to_string(e) + ", 1, 1, 1, " + std::to_string(e) + ", 1, " + legacy + ", " + vals + ")");
    };
    const char* good = "1000, 9223372036854775807, 10000000000, 1, 4294967295, 9223372036854775807";
    Check(kill("0", good).empty(), "T1-kill-v16-row-ok-at-bounds");
    Check(kill("0", "1, 0, 0, 0, 0, 0").empty(), "T1-kill-v16-row-ok-at-low-bounds");
    Check(kill("1", "NULL, NULL, NULL, NULL, NULL, NULL").empty(), "T1-kill-legacy-row-ok");
    Check(!a.Exec("INSERT INTO world_kills(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq) VALUES (1, 3, 1, 1, 1, 3, 1)").empty(),
          "T1-kill-marker-has-no-default");
    Check(!kill("2", "NULL, NULL, NULL, NULL, NULL, NULL").empty(), "T1-kill-marker-2-refused");
    Check(!kill("NULL", "NULL, NULL, NULL, NULL, NULL, NULL").empty(), "T1-kill-marker-null-refused");
    Check(!kill("NULL", good).empty(), "T1-kill-marker-null-with-values-refused");
    Check(!kill("0", "NULL, NULL, NULL, NULL, NULL, NULL").empty(), "T1-kill-v16-all-null-refused");
    const char* cols[6] = {"level_after", "exp_after", "exp_applied", "exp_capped", "gold_after", "data_version_after"};
    for (int i = 0; i < 6; ++i) {
        std::string nulled, setOne;
        for (int j = 0; j < 6; ++j) {
            const char* g[6] = {"5", "1", "1", "0", "7", "3"};
            nulled += std::string(j ? ", " : "") + (i == j ? "NULL" : g[j]);
            setOne += std::string(j ? ", " : "") + (i == j ? g[j] : "NULL");
        }
        Check(!kill("0", nulled).empty(), std::string("T1-kill-v16-null-") + cols[i] + "-refused");
        Check(!kill("1", setOne).empty(), std::string("T1-kill-legacy-with-") + cols[i] + "-refused");
    }
    Check(!kill("0", "0, 0, 0, 0, 0, 0").empty(), "T1-kill-level-after-0-refused");
    Check(!kill("0", "1001, 0, 0, 0, 0, 0").empty(), "T1-kill-level-after-1001-refused");
    Check(!kill("0", "1, -1, 0, 0, 0, 0").empty(), "T1-kill-exp-after-negative-refused");
    Check(!kill("0", "1, 0, -1, 0, 0, 0").empty(), "T1-kill-exp-applied-negative-refused");
    Check(!kill("0", "1, 0, 0, 2, 0, 0").empty(), "T1-kill-exp-capped-2-refused");
    Check(!kill("0", "1, 0, 0, 0, -1, 0").empty(), "T1-kill-gold-after-negative-refused");
    Check(!kill("0", "1, 0, 0, 0, 4294967296, 0").empty(), "T1-kill-gold-after-above-u32-refused");
    Check(!kill("0", "1, 0, 0, 0, 0, -1").empty(), "T1-kill-dv-after-negative-refused");
}

// ---------------- T2: v15 openers refuse a v16 DB; V16 opener ----------------
static void TestOpeners()
{
    const std::string p = MakeFresh("open16", 16);
    const std::string before = Snapshot(p);
    {
        auto r = Database::Open(p);
        Check(!r.ok() && r.error() == Error::SchemaTooNew, "T2-default-open-SchemaTooNew", ToString(r.error()));
        auto t = Database::OpenAtVersionForTest(p, 15);
        Check(!t.ok() && t.error() == Error::SchemaTooNew, "T2-test-open-15-SchemaTooNew", ToString(t.error()));
        auto t14 = Database::OpenAtVersionForTest(p, 14);
        Check(!t14.ok() && t14.error() == Error::SchemaTooNew, "T2-test-open-14-SchemaTooNew", ToString(t14.error()));
    }
    auto capped = [&](DbMode m, OpenRefusal want, const std::string& name, const DbIdentity& id) {
        OpenRefusal why = OpenRefusal::None;
        std::string d;
        std::unique_ptr<FileDeployLock> l;
        auto db = OpenCappedAcquire(p, CapPolicy{m, id, false}, l, why, d);
        Check((want == OpenRefusal::None) == (db != nullptr) && why == want, name, std::string(ToString(why)) + " " + d);
    };
    capped(DbMode::V15, OpenRefusal::AboveCap, "T2-capped-V15-AboveCap", DbIdentity::Exact(kId));
    capped(DbMode::V1, OpenRefusal::AboveCap, "T2-capped-V1-AboveCap", DbIdentity::Legacy());
    Check(Snapshot(p) == before, "T2-refusals-wrote-nothing");
    capped(DbMode::V16, OpenRefusal::Config, "T2-capped-V16-legacy-Config", DbIdentity::Legacy());
    capped(DbMode::V16, OpenRefusal::IdentityMismatch, "T2-capped-V16-wrong-id", DbIdentity::Exact("other_instance_01"));
    capped(DbMode::V16, OpenRefusal::None, "T2-capped-V16-ok", DbIdentity::Exact(kId));
    {
        // A V16 handle: per-transaction guard works; a store on it can create/save.
        OpenRefusal why;
        std::string d;
        std::unique_ptr<FileDeployLock> l;
        auto db = OpenCappedAcquire(p, CapPolicy{DbMode::V16, DbIdentity::Exact(kId), false}, l, why, d);
        std::string pe;  // schema16 E3: a store on a V16 handle is the Exp16 profile (FromCapped = Legacy refuses v16)
        auto st = db ? SqliteGameStore::OpenProfile(std::move(db), mmo::store::ExperienceProfile::Exp16, 1000, pe) : nullptr;
        auto a = st ? st->CreateAccount("v16user", "password1") : Result<AccountId>(Error::Io);
        auto c = a ? st->CreateCharacter(a.value(), "V16char", 1) : Result<CharacterId>(Error::Io);
        auto rec = c ? st->LoadCharacter(c.value()) : Result<CharacterRecord>(Error::Io);
        bool ok = rec.ok();
        if (ok) { auto r2 = rec.value(); r2.level = 1000; r2.exp = 10000000000LL; ok = st->SaveCharacter(r2).ok(); }
        Check(ok, "T2-V16-store-create-save-level1000");
    }
    {
        const std::string q = MakeFresh("open15", 15);
        OpenRefusal why;
        std::string d;
        std::unique_ptr<FileDeployLock> l;
        auto db = OpenCappedAcquire(q, CapPolicy{DbMode::V16, DbIdentity::Exact(kId), false}, l, why, d);
        Check(!db && why == OpenRefusal::BelowRequired, "T2-capped-V16-on-v15-BelowRequired", ToString(why));
    }
    {
        // Profile table removed out of band (owner): V16 refuses.
        const std::string q = MakeFresh("noprof", 16);
        { Raw r(q); r.Exec("DROP TABLE mmo_exp_profile"); }
        OpenRefusal why;
        std::string d;
        std::unique_ptr<FileDeployLock> l;
        auto db = OpenCappedAcquire(q, CapPolicy{DbMode::V16, DbIdentity::Exact(kId), false}, l, why, d);
        Check(!db && why == OpenRefusal::ProfileMismatch, "T2-capped-V16-no-profile-ProfileMismatch", ToString(why));
    }
}

// ---------------- T3: Migrate cannot reach 16 ----------------
static void TestMigrateCannotReach16()
{
    Check(detail::LatestSchemaVersion() == 16 && kProductionSchemaVersion == 15 && kExp64SchemaVersion == 16, "T3-constants");
    const std::string p = NewPath("oavt16");
    auto r = Database::OpenAtVersionForTest(p, 16);
    Check(!r.ok() && r.error() == Error::InvalidInput && !Exists(p), "T3-OpenAtVersionForTest16-InvalidInput-no-file");
    auto r17 = Database::OpenAtVersionForTest(p, 17);
    Check(!r17.ok() && r17.error() == Error::InvalidInput, "T3-OpenAtVersionForTest17-InvalidInput");
    const std::string q = NewPath("default");
    {
        auto d = Database::Open(q);
        Check(d.ok() && d.value()->SchemaVersion() == 15, "T3-default-fresh-is-15");
    }
    {
        auto d = Database::Open(q);
        Check(d.ok() && d.value()->SchemaVersion() == 15, "T3-default-reopen-stays-15");
    }
    {
        Raw raw(q);
        Check(raw.Text("SELECT count(*) FROM sqlite_schema WHERE name IN ('mmo_exp_profile', 'mmo_exp16_migration')") == "0",
              "T3-no-v16-objects");
    }
    // InitFresh refuses unknown versions.
    const std::string z = NewPath("init17");
    auto x = Excl(z);
    std::unique_ptr<Database> db;
    Check(x && offline::InitFresh(z, *x, 17, DbIdentity::Exact(kId), "t", db) == OfflineStatus::WrongVersion,
          "T3-InitFresh-17-WrongVersion");
    Check(x && offline::InitFresh(z, *x, 16, DbIdentity::Legacy(), "t", db) == OfflineStatus::InvalidId && !Exists(z),
          "T3-InitFresh-16-legacy-InvalidId");
}

// ---------------- T4: bad rows refuse, file unchanged ----------------
static void ExpectRefusedUnchanged(const std::string& name, const std::string& setupSql, OfflineStatus want,
                                   size_t wantPlanErrors = size_t(-1))
{
    const std::string p = MakeFresh(name, 15);
    std::string err;
    if (!SeedV15(p, kSeeds, err)) { Check(false, name + "-seed", err); return; }
    if (!setupSql.empty()) { Raw r(p); err = r.Exec(setupSql); if (!err.empty()) { Check(false, name + "-setup", err); return; } }
    const std::string before = Snapshot(p);
    offline::Exp16UpgradeReport rep;
    bool fkOn = false;
    const OfflineStatus s = Upgrade(p, &rep, &fkOn);
    const std::string after = Snapshot(p);
    Raw r(p);
    bool ok = s == want && before == after && r.Text("PRAGMA user_version") == "15" && fkOn &&
              r.Text("SELECT count(*) FROM sqlite_schema WHERE name = 'mmo_exp_profile'") == "0";
    if (wantPlanErrors != size_t(-1)) ok = ok && rep.planErrors.size() == wantPlanErrors;
    Check(ok, name, std::string(offline::ToString(s)) + " " + rep.detail + " sha " + before.substr(0, 16) + "/" + after.substr(0, 16));
}

static void TestBadRows()
{
    ExpectRefusedUnchanged("T4-level-101", "UPDATE characters SET level = 101 WHERE id = 7", OfflineStatus::Exp16Refused, 1);
    ExpectRefusedUnchanged("T4-exp-above-old-threshold", "UPDATE characters SET exp = 101 WHERE id = 1", OfflineStatus::Exp16Refused, 1);
    ExpectRefusedUnchanged("T4-two-bad-rows-all-reported",
                           "UPDATE characters SET exp = 101 WHERE id = 1; UPDATE characters SET level = 200 WHERE id = 8",
                           OfflineStatus::Exp16Refused, 2);
    ExpectRefusedUnchanged("T4-exp-text", "UPDATE characters SET exp = 'abc' WHERE id = 4", OfflineStatus::Exp16Refused);
    ExpectRefusedUnchanged("T4-level-real", "UPDATE characters SET level = 2.5 WHERE id = 4", OfflineStatus::Exp16Refused);
    ExpectRefusedUnchanged("T4-dv-overflow", "UPDATE characters SET data_version = 9223372036854775807 WHERE id = 2",
                           OfflineStatus::Exp16Refused);
    ExpectRefusedUnchanged("T4-dv-negative", "UPDATE characters SET data_version = -1 WHERE id = 1", OfflineStatus::Exp16Refused);
    // level 1001 already violates the v16 CHECK inside the DDL step -> Io, still rolled back.
    ExpectRefusedUnchanged("T4-level-1001-ddl", "UPDATE characters SET level = 1001 WHERE id = 7", OfflineStatus::Io);
    ExpectRefusedUnchanged("T4-no-identity", "DROP TRIGGER mmo_db_identity_no_delete; DELETE FROM mmo_db_identity",
                           OfflineStatus::IdentityMismatch);
    // Every row is bumped: INT64_MAX on an exp-0 (value-unchanged) row refuses the whole batch too.
    ExpectRefusedUnchanged("T4-dv-max-unchanged-row", "UPDATE characters SET data_version = 9223372036854775807 WHERE id = 1",
                           OfflineStatus::Exp16Refused);
}

// ---------------- T5: duplicate id (the DB PRIMARY KEY prevents it; the pure planner gate is exercised here) -----
static void TestDuplicateId()
{
    std::vector<X::ScannedRow> rows(3);
    rows[0].id = 5; rows[0].level = 1;
    rows[1].id = 6; rows[1].level = 1;
    rows[2].id = 5; rows[2].level = 2;
    auto p = X::PlanUpgrade(rows, Exp16Migration::BuildOldCurve(), Exp16Migration::BuildNewCurve());
    Check(!p.ok && p.plans.empty() && p.detail.find("duplicate") != std::string::npos, "T5-duplicate-id-refused", p.detail);
}

// ---------------- T6: values, data_version bump, audit, preserved rows ----------------
static void TestValuesAndDataVersion()
{
    const std::string p = MakeFresh("values", 15);
    std::string err;
    Check(SeedV15(p, kSeeds, err), "T6-seed", err);
    // AUTOINCREMENT high-water above max(id): create + delete a character so seq (10) > max(id) (9).
    { Raw r(p); r.Exec("INSERT INTO characters(id, account_id, name, class_id) VALUES (10, 1, 'gone', 1); DELETE FROM characters WHERE id = 10"); }
    std::map<int64_t, std::string> otherBefore;
    {
        Raw r(p);
        for (const auto& s : kSeeds)
            otherBefore[s.id] = r.Dump("SELECT account_id, name, class_id, hp, mp, gold, map_id, x, y, str, dex, intel, vit FROM characters WHERE id = " + std::to_string(s.id));
    }
    offline::Exp16UpgradeReport rep;
    bool fkOn = false;
    const OfflineStatus s = Upgrade(p, &rep, &fkOn);
    Check(s == OfflineStatus::Ok && fkOn, "T6-upgrade-ok-fk-restored", std::string(offline::ToString(s)) + " " + rep.detail);
    const auto oldC = Exp16Migration::BuildOldCurve();
    const auto newC = Exp16Migration::BuildNewCurve();
    Raw r(p);
    size_t changed = 0;
    bool allOk = true;
    for (const auto& sd : kSeeds) {
        const auto pr = Exp16Migration::PlanRow({sd.id, sd.level, sd.exp}, oldC, newC);
        const std::string id = std::to_string(sd.id);
        const bool ch = pr && int64_t(pr.plan.newExp) != sd.exp;
        if (ch) ++changed;
        const std::string want = std::to_string(sd.level) + "|" + std::to_string(pr.plan.newExp) + "|" +
                                 std::to_string(sd.dv + 1) + "|16\n";
        const std::string got = r.Dump("SELECT level, exp, data_version, exp_curve_version FROM characters WHERE id = " + id);
        const std::string audit = r.Dump("SELECT level, old_exp, new_exp, old_data_version, new_data_version, at_full FROM mmo_exp16_migration WHERE character_id = " + id);
        const std::string wantAudit = std::to_string(sd.level) + "|" + std::to_string(sd.exp) + "|" + std::to_string(pr.plan.newExp) + "|" +
                                      std::to_string(sd.dv) + "|" + std::to_string(sd.dv + 1) + "|" + (pr.plan.atFull ? "1" : "0") + "\n";
        const bool rowOk = pr && got == want && audit == wantAudit &&
            r.Dump("SELECT account_id, name, class_id, hp, mp, gold, map_id, x, y, str, dex, intel, vit FROM characters WHERE id = " + id) == otherBefore[sd.id];
        if (!rowOk) { allOk = false; std::printf("  row %s: got %s want %s audit %s want %s", id.c_str(), got.c_str(), want.c_str(), audit.c_str(), wantAudit.c_str()); }
    }
    Check(allOk, "T6-every-row-planned-value-and-dv-bump");
    Check(rep.rows == kSeeds.size() && rep.changed == changed && changed == 7, "T6-report-counts",
          std::to_string(rep.rows) + "/" + std::to_string(rep.changed) + "/" + std::to_string(changed));
    Check(r.Text("SELECT level || '/' || exp FROM characters WHERE id = 3") == "1/10" &&
          r.Text("SELECT level || '/' || exp FROM characters WHERE id = 6") == "45/911250", "T6-full-progress-keeps-level");
    Check(r.Text("SELECT count(*) FROM mmo_exp16_migration") == std::to_string(kSeeds.size()), "T6-audit-row-per-character");
    Check(r.Text("SELECT count(*) FROM inventory WHERE character_id = 2") == "1" &&
          r.Text("SELECT count(*) FROM guild_members WHERE character_id = 2") == "1" &&
          r.Text("SELECT leader_id FROM guilds WHERE id = 1") == "2", "T6-child-rows-preserved-no-cascade");
    Check(r.Text("SELECT seq FROM sqlite_sequence WHERE name = 'characters'") == "10", "T6-autoincrement-high-water-kept",
          r.Text("SELECT seq FROM sqlite_sequence WHERE name = 'characters'"));
    Check(r.Dump("SELECT entity_id, legacy_v15, level_after, exp_after, exp_applied, exp_capped, gold_after, data_version_after FROM world_kills ORDER BY entity_id") ==
          "100|1|<null>|<null>|<null>|<null>|<null>|<null>\n101|1|<null>|<null>|<null>|<null>|<null>|<null>\n", "T6-v15-kill-receipts-marked-legacy");
    Check(r.Exec("PRAGMA foreign_keys = ON; DELETE FROM characters WHERE id = 8").empty() &&
          r.Text("SELECT count(*) FROM guilds") == "1", "T6-fk-cascade-and-trigger-still-work");
    Check(r.Exec("DELETE FROM characters WHERE id = 2").empty() && r.Text("SELECT count(*) FROM guilds") == "0" &&
          r.Text("SELECT count(*) FROM inventory") == "0", "T6-guild-leader-trigger-recreated");
    Check(r.Exec("INSERT INTO characters(account_id, name, class_id) VALUES (1, 'newbie', 1)").empty() &&
          r.Text("SELECT id FROM characters WHERE name = 'newbie'") == "11", "T6-new-id-not-reused");
    // Second run on the migrated file.
    Check(Upgrade(p) == OfflineStatus::AlreadyMigrated, "T6-second-run-AlreadyMigrated");
}

// ---------------- T7: stale save / lease refusal after the upgrade ----------------
static void TestStaleAfterUpgrade()
{
    const std::string p = MakeFresh("stale", 15);
    CharacterRecord oldRec, unchangedRec;
    CharacterFence fence;
    CharacterId cid = 0, cid0 = 0;
    {
        OpenRefusal why;
        std::string d;
        std::unique_ptr<FileDeployLock> l;
        auto db = OpenCappedAcquire(p, CapPolicy{DbMode::V15, DbIdentity::Exact(kId), false}, l, why, d);
        auto st = db ? SqliteGameStore::FromCapped(std::move(db), 1000) : nullptr;
        auto a = st ? st->CreateAccount("staleuser", "password1") : Result<AccountId>(Error::Io);
        auto c = a ? st->CreateCharacter(a.value(), "Stale", 1) : Result<CharacterId>(Error::Io);
        auto c0 = a ? st->CreateCharacter(a.value(), "Zero", 1) : Result<CharacterId>(Error::Io);
        if (!c || !c0) { Check(false, "T7-setup"); return; }
        cid = c.value();
        cid0 = c0.value();
        auto rec = st->LoadCharacter(cid);
        auto r2 = rec.value();
        r2.exp = 60;  // level 1: 60/100 -> 6/10 after the upgrade
        Check(st->SaveCharacter(r2).ok(), "T7-v15-save");
        auto lease = st->AcquireCharacterLease(cid, store::NodeIdentity{1, 1}, 600000);
        Check(lease.ok(), "T7-v15-lease", lease.ok() ? "" : ToString(lease.error()));
        if (lease.ok()) fence = CharacterFence{cid, lease.value().owner, lease.value().epoch};
        oldRec = st->LoadCharacter(cid).value();      // snapshot held by a (now stale) v15 writer
        // Codex 029/032: DB row L1 / exp 0 / dv 7; a pending v15 record computed exp 50 under the OLD curve (T1 = 100)
        // with expectedDv 7. The value of the row does not change in the migration (0 -> 0) but its curve does.
        { Raw r(p); r.Exec("UPDATE characters SET data_version = 7 WHERE id = " + std::to_string(cid0)); }
        unchangedRec = st->LoadCharacter(cid0).value();
        unchangedRec.exp = 50;
    }
    // Codex 039: an ACTIVE lease refuses the upgrade, file byte-identical, lease untouched.
    {
        const std::string before = Snapshot(p);
        offline::Exp16UpgradeReport lrep;
        const OfflineStatus ls = Upgrade(p, &lrep);
        Check(ls == OfflineStatus::Exp16Refused && lrep.detail.find("active character lease") != std::string::npos &&
              Snapshot(p) == before, "T7-active-lease-refuses-upgrade-byte-identical", std::string(offline::ToString(ls)) + " " + lrep.detail);
    }
    // The operator lets it expire (out of band here: expiry in the past by the DB clock).
    std::string leaseBefore;
    {
        Raw r(p);
        r.Exec("UPDATE character_leases SET expires_db_ms = 1 WHERE character_id = " + std::to_string(cid));
        leaseBefore = r.Dump("SELECT character_id, owner_node, owner_boot, epoch, expires_db_ms FROM character_leases ORDER BY 1");
    }
    offline::Exp16UpgradeReport rep;
    Check(Upgrade(p, &rep) == OfflineStatus::Ok && rep.changed == 1, "T7-upgrade", rep.detail);
    {
        Raw r(p);
        Check(r.Dump("SELECT character_id, owner_node, owner_boot, epoch, expires_db_ms FROM character_leases ORDER BY 1") == leaseBefore &&
              r.Dump("PRAGMA foreign_key_check").empty(), "T7-lease-row-survives-rebuild-structurally");
    }
    OpenRefusal why;
    std::string d;
    std::unique_ptr<FileDeployLock> l;
    auto db = OpenCappedAcquire(p, CapPolicy{DbMode::V16, DbIdentity::Exact(kId), false}, l, why, d);
    std::string pe;  // schema16 E3: Exp16 store on the V16 handle
    auto st = db ? SqliteGameStore::OpenProfile(std::move(db), mmo::store::ExperienceProfile::Exp16, 1000, pe) : nullptr;
    if (!st) { Check(false, "T7-v16-open", ToString(why)); return; }
    auto fenced = st->SaveCharacter(oldRec, fence);
    Check(!fenced.ok(), "T7-old-fence-stale-save-refused", fenced.ok() ? "ACCEPTED" : ToString(fenced.error()));
    auto plain = st->SaveCharacter(oldRec);
    Check(!plain.ok() && plain.error() == Error::StaleSnapshot, "T7-stale-plain-save-refused", ToString(plain.error()));
    auto now = st->LoadCharacter(cid);
    Check(now.ok() && now.value().exp == 6 && now.value().dataVersion == oldRec.dataVersion + 1, "T7-migrated-value-intact");
    // Old fence: renew and any authority mutation refused (the lease expired before the upgrade).
    auto renew = st->RenewCharacterLease(fence, 600000);
    Check(!renew.ok(), "T7-old-fence-renew-refused", renew.ok() ? "RENEWED" : ToString(renew.error()));
    auto oldFenceFresh = st->SaveCharacter(now.value(), fence);
    Check(!oldFenceFresh.ok() && st->LoadCharacter(cid).value().dataVersion == now.value().dataVersion,
          "T7-old-fence-fresh-snapshot-save-refused", oldFenceFresh.ok() ? "ACCEPTED" : ToString(oldFenceFresh.error()));
    // Pre-existing (v5) semantics: releasing one's OWN expired lease is allowed; it only zeroes expires_db_ms of an
    // already-dead lease and must not touch character state. Asserted as such (not an authority mutation).
    const std::string rowBeforeRel = Row(p, cid);
    auto rel = st->ReleaseCharacterLease(fence);
    {
        Raw r(p);
        Check(Row(p, cid) == rowBeforeRel &&
              r.Text("SELECT expires_db_ms FROM character_leases WHERE character_id = " + std::to_string(cid)) == "0",
              "T7-old-fence-release-of-expired-lease-touches-no-character-state", rel.ok() ? "released" : ToString(rel.error()));
    }
    // Codex 041 (c): Transfer / ticket issue with the old fence refused, no write.
    {
        const std::string r0 = Row(p, cid);
        auto cur = st->LoadCharacter(cid);
        auto tr = cur.ok() ? st->TransferCharacterMap(cur.value(), fence, 7, 1.0f, 1.0f) : Result<Unit>(Error::Io);
        auto is = cur.ok() ? st->IssueTransferTicket(cur.value(), fence, Ticket(0x41)) : Result<Unit>(Error::Io);
        Check(!tr.ok() && !is.ok() && Row(p, cid) == r0, "T7-old-fence-transfer-and-issue-refused",
              std::string(tr.ok() ? "TRANSFERRED" : ToString(tr.error())) + "/" + (is.ok() ? "ISSUED" : ToString(is.error())));
    }
    auto leaseRow = [&]() {
        Raw r(p);
        return r.Dump("SELECT owner_node, owner_boot, epoch, expires_db_ms FROM character_leases WHERE character_id = " + std::to_string(cid));
    };
    // Codex 041 (b): same owner, NEWER epoch: the old fence cannot release it.
    {
        auto same = st->AcquireCharacterLease(cid, fence.owner, 600000);
        Check(same.ok() && same.value().epoch > fence.epoch, "T7-same-owner-newer-epoch-lease", same.ok() ? "" : ToString(same.error()));
        const std::string lr = leaseRow(), r0 = Row(p, cid);
        auto rel2 = st->ReleaseCharacterLease(fence);
        Check(!rel2.ok() && leaseRow() == lr && Row(p, cid) == r0, "T7-old-fence-cannot-release-newer-epoch",
              rel2.ok() ? "RELEASED" : ToString(rel2.error()));
        if (same.ok()) Check(st->ReleaseCharacterLease(CharacterFence{cid, same.value().owner, same.value().epoch}).ok(), "T7-newer-epoch-own-release-ok");
    }
    // Positive: a brand-new lease by a fresh V16 owner, then a save with a fresh snapshot.
    auto nl = st->AcquireCharacterLease(cid, store::NodeIdentity{3, 3}, 600000);
    Check(nl.ok() && nl.value().epoch > fence.epoch, "T7-fresh-v16-owner-new-lease", nl.ok() ? "" : ToString(nl.error()));
    if (nl.ok()) {
        const CharacterFence nf{cid, nl.value().owner, nl.value().epoch};
        auto cur = st->LoadCharacter(cid);
        Check(cur.ok() && st->SaveCharacter(cur.value(), nf).ok(), "T7-fresh-owner-fresh-snapshot-save-ok");
        // Codex 041 (b): NEW owner: the old fence cannot release it, nor renew/save over it.
        const std::string lr = leaseRow(), r0 = Row(p, cid);
        auto rel3 = st->ReleaseCharacterLease(fence);
        auto ren3 = st->RenewCharacterLease(fence, 600000);
        auto sv3 = cur.ok() ? st->SaveCharacter(cur.value(), fence) : Result<Unit>(Error::Io);
        Check(!rel3.ok() && !ren3.ok() && !sv3.ok() && leaseRow() == lr && Row(p, cid) == r0,
              "T7-old-fence-cannot-release-renew-save-new-owner-lease");
    }
    // NEGATIVE (Codex 029/032): the old-curve pending record of the value-unchanged row, re-sent through a FRESH V16
    // handle, must be refused; the row stays L1 / exp 0 / dv 8.
    st.reset();
    l.reset();
    {
        std::unique_ptr<FileDeployLock> l2;
        auto db2 = OpenCappedAcquire(p, CapPolicy{DbMode::V16, DbIdentity::Exact(kId), false}, l2, why, d);
        std::string pe2;  // schema16 E3: Exp16 store on the V16 handle
        auto st2 = db2 ? SqliteGameStore::OpenProfile(std::move(db2), mmo::store::ExperienceProfile::Exp16, 1000, pe2) : nullptr;
        auto saved = st2 ? st2->SaveCharacter(unchangedRec) : Result<Unit>(Error::Io);
        auto after = st2 ? st2->LoadCharacter(cid0) : Result<CharacterRecord>(Error::Io);
        Raw r(p);
        const bool ok = !saved.ok() && saved.error() == Error::StaleSnapshot && after.ok() && after.value().level == 1 &&
                        after.value().exp == 0 && after.value().dataVersion == 8 &&
                        r.Text("SELECT old_exp || '/' || new_exp || '/' || old_data_version || '/' || new_data_version FROM mmo_exp16_migration WHERE character_id = " + std::to_string(cid0)) == "0/0/7/8";
        Check(ok, "T7-unchanged-row-old-curve-record-refused-on-fresh-v16-handle", saved.ok() ? "ACCEPTED" : ToString(saved.error()));
    }
}

// ---------------- T8: fault injection leaves v15 byte-equivalent ----------------
static void TestFaults()
{
    struct F { const char* name; X::Fault f; size_t n; };
    const F faults[] = {{"T8-fault-after-ddl", X::Fault::AfterDdl, 0},
                        {"T8-fault-after-1-row", X::Fault::AfterRows, 1},
                        {"T8-fault-after-3-rows", X::Fault::AfterRows, 3},
                        {"T8-fault-after-all-7-rows", X::Fault::AfterRows, 7},
                        {"T8-fault-before-commit", X::Fault::BeforeCommit, 0}};
    const std::string p = MakeFresh("faults", 15);
    std::string err;
    Check(SeedV15(p, kSeeds, err), "T8-seed", err);
    const std::string before = Snapshot(p);
    std::string logical;
    { Raw r(p); logical = r.Dump(kSchemaDump) + r.Dump("SELECT * FROM characters ORDER BY id") + r.Dump("SELECT * FROM world_kills ORDER BY 1, 2, 3"); }
    for (const auto& f : faults) {
        X::SetFaultForTest(f.f, f.n);
        offline::Exp16UpgradeReport rep;
        bool fkOn = false;
        const OfflineStatus s = Upgrade(p, &rep, &fkOn);
        X::SetFaultForTest(X::Fault::None);
        const std::string after = Snapshot(p);
        std::string logicalAfter;
        { Raw r(p); logicalAfter = r.Dump(kSchemaDump) + r.Dump("SELECT * FROM characters ORDER BY id") + r.Dump("SELECT * FROM world_kills ORDER BY 1, 2, 3"); }
        Check(s == OfflineStatus::Io && rep.detail.find("fault injected") != std::string::npos && after == before &&
              logicalAfter == logical && fkOn, f.name,
              std::string(offline::ToString(s)) + " " + rep.detail + " " + before.substr(0, 16) + "/" + after.substr(0, 16));
    }
    // Post-commit cleanup failure: distinct status, the upgrade IS committed (not a rollback).
    X::SetFaultForTest(X::Fault::AfterCommitCleanup);
    offline::Exp16UpgradeReport crep;
    const OfflineStatus cs = Upgrade(p, &crep);
    X::SetFaultForTest(X::Fault::None);
    {
        Raw r(p);
        Check(cs == OfflineStatus::CommittedCleanupFailed && r.Text("PRAGMA user_version") == "16" &&
              r.Text("SELECT count(*) FROM mmo_exp_profile") == "1" && Snapshot(p) != before,
              "T8-committed-cleanup-failed-is-distinct-and-committed", std::string(offline::ToString(cs)) + " " + crep.detail);
    }
    {
        OpenRefusal why;
        std::string d;
        std::unique_ptr<FileDeployLock> l;
        auto db = OpenCappedAcquire(p, CapPolicy{DbMode::V16, DbIdentity::Exact(kId), false}, l, why, d);
        Check(db != nullptr, "T8-after-cleanup-failure-reopen-V16-ok", ToString(why));
    }
    Check(Upgrade(p) == OfflineStatus::AlreadyMigrated, "T8-after-cleanup-failure-AlreadyMigrated");
    std::printf("  v15 fixture sha256 (main|sidecars): %s\n", before.c_str());
}

// ---------------- T9: lock / handle / version checks ----------------
static void TestGuards()
{
    const std::string p = MakeFresh("guards", 15);
    {
        deploy::LockStatus st;
        std::string e;
        auto sh = FileDeployLock::Acquire(p, deploy::LockMode::Shared, st, e);
        auto x = Excl(NewPath("otherlock"));
        std::unique_ptr<Database> db;
        auto xr = Excl(p);
        Check(sh == nullptr || xr == nullptr, "T9-shared-excludes-exclusive");
        sh.reset();
        xr = Excl(p);
        if (!xr || offline::OpenOffline(p, *xr, db) != OfflineStatus::Ok) { Check(false, "T9-open"); return; }
        Check(offline::MigrateV15ToV16(*db, p, *x, "t", "") == OfflineStatus::WrongLock, "T9-wrong-lock");
        Check(offline::MigrateV15ToV16(*db, p, *xr, "", "") == OfflineStatus::InvalidId, "T9-empty-migrated-by");
        Check(offline::MigrateV15ToV16(*db, p, *xr, "t", "ABC") == OfflineStatus::InvalidId, "T9-bad-backup-digest");
        Check(offline::MigrateV15ToV16(*db, p, *xr, "t", "") == OfflineStatus::InvalidId, "T9-empty-backup-refused");
        Check(offline::MigrateV15ToV16(*db, p, *xr, "t", std::string(63, 'a')) == OfflineStatus::InvalidId, "T9-short-backup-refused");
        Check(offline::MigrateV15ToV16(*db, p, *xr, "t", std::string(64, 'A')) == OfflineStatus::InvalidId, "T9-uppercase-digest-refused");
    }
    {
        const std::string q = NewPath("v14");
        { auto d = Database::OpenAtVersionForTest(q, 14); }
        auto x = Excl(q);
        std::unique_ptr<Database> db;
        Check(x && offline::OpenOffline(q, *x, db) == OfflineStatus::Ok &&
              offline::MigrateV15ToV16(*db, q, *x, "t", std::string(64, '0')) == OfflineStatus::WrongVersion, "T9-v14-WrongVersion");
    }
    {
        const std::string q = MakeFresh("fake16", 15);
        { Raw r(q); r.Exec("PRAGMA user_version = 16"); }  // 16 without a profile
        Check(Upgrade(q) == OfflineStatus::WrongVersion, "T9-16-without-profile-WrongVersion");
        { Raw r(q); r.Exec("PRAGMA user_version = 17"); }
        Check(Upgrade(q) == OfflineStatus::NewerThanBuild, "T9-17-NewerThanBuild");
    }
}

// ---------------- T10: transfer tickets / applied ops recorded before the upgrade ----------------
struct V15Session {
    std::unique_ptr<FileDeployLock> lock;
    std::unique_ptr<SqliteGameStore> st;
};
static V15Session OpenStore(const std::string& p, DbMode m)
{
    V15Session s;
    OpenRefusal why;
    std::string d;
    auto db = OpenCappedAcquire(p, CapPolicy{m, DbIdentity::Exact(kId), false}, s.lock, why, d);
    std::string pe;  // schema16 E3: V16 handle -> Exp16 store; V15 -> Legacy (FromCapped) unchanged
    if (db) s.st = m == DbMode::V16 ? SqliteGameStore::OpenProfile(std::move(db), mmo::store::ExperienceProfile::Exp16, 1000, pe)
                                    : SqliteGameStore::FromCapped(std::move(db), 1000);
    else std::printf("  open %s failed: %s %s\n", p.c_str(), ToString(why), d.c_str());
    return s;
}
struct CharSetup { CharacterId cid = 0; CharacterFence fence; CharacterRecord rec; bool ok = false; };
static CharSetup NewCharWithLease(SqliteGameStore& st, const std::string& name)
{
    CharSetup c;
    auto a = st.CreateAccount(name + "acct", "password1");
    auto id = a ? st.CreateCharacter(a.value(), name, 1) : Result<CharacterId>(Error::Io);
    if (!id) return c;
    c.cid = id.value();
    auto l = st.AcquireCharacterLease(c.cid, store::NodeIdentity{1, 1}, 600000);
    if (!l) return c;
    c.fence = CharacterFence{c.cid, l.value().owner, l.value().epoch};
    auto r = st.LoadCharacter(c.cid);
    if (!r) return c;
    c.rec = r.value();
    c.ok = true;
    return c;
}
static TransferTicketIssue Ticket(uint8_t tag)
{
    TransferTicketIssue t;
    t.transferId.fill(tag);
    t.ticketHash.fill(uint8_t(tag + 1));
    t.destination = {1, 2, 1};
    t.ttlMs = 600000;
    return t;
}
static std::string Row(const std::string& p, CharacterId cid)
{
    Raw r(p);
    return r.Dump("SELECT level, exp, data_version, map_id FROM characters WHERE id = " + std::to_string(cid));
}

static void TestTicketsAndOps()
{
    // (a)+(c) Issued, unexpired ticket: upgrade refused, file unchanged. Expired: upgrade proceeds, and a claim of the
    // pre-upgrade ticket (expiry forced back into the future out of band) is refused on the data_version check.
    {
        const std::string p = MakeFresh("tk_issued", 15);
        CharacterId cid = 0;
        int64_t issuedDv = -1;
        {
            auto s = OpenStore(p, DbMode::V15);
            auto c = s.st ? NewCharWithLease(*s.st, "Tick") : CharSetup{};
            if (!c.ok) { Check(false, "T10a-setup"); return; }
            cid = c.cid;
            c.rec.exp = 50;
            Check(s.st->IssueTransferTicket(c.rec, c.fence, Ticket(0x21)).ok(), "T10a-issue-v15");
            auto rc = s.st->LookupTransferReceipt(Ticket(0x21).transferId);
            issuedDv = rc.ok() && rc.value().found ? rc.value().resultDataVersion : -1;
        }
        const std::string before = Snapshot(p);
        offline::Exp16UpgradeReport rep;
        const OfflineStatus st1 = Upgrade(p, &rep);
        Check(st1 == OfflineStatus::Exp16Refused && rep.detail.find("in flight") != std::string::npos && Snapshot(p) == before,
              "T10c-issued-unexpired-ticket-refuses-upgrade-unchanged", std::string(offline::ToString(st1)) + " " + rep.detail);
        { Raw r(p); r.Exec("UPDATE transfer_tickets SET expires_db_ms = 1"); }  // expired by the DB clock
        // Fault-injected variant first: rolled back, ticket row and character untouched.
        const std::string beforeFault = Snapshot(p);
        X::SetFaultForTest(X::Fault::BeforeCommit);
        const OfflineStatus fs = Upgrade(p);
        X::SetFaultForTest(X::Fault::None);
        Check(fs == OfflineStatus::Io && Snapshot(p) == beforeFault, "T10a-expired-ticket-fault-before-commit-unchanged");
        Check(Upgrade(p) == OfflineStatus::Ok, "T10a-expired-ticket-upgrade-ok");
        Check(Row(p, cid) == "1|5|" + std::to_string(issuedDv + 1) + "|2\n", "T10a-row-migrated-dv-plus-1", Row(p, cid));
        { Raw r(p); r.Exec("UPDATE transfer_tickets SET expires_db_ms = 9000000000000000"); }  // pretend still valid
        auto s = OpenStore(p, DbMode::V16);
        if (!s.st) { Check(false, "T10a-v16-open"); return; }
        // A normal login would invalidate it; here the target claims directly with a fresh node.
        { Raw r(p); r.Exec("DELETE FROM character_leases WHERE character_id = " + std::to_string(cid)); }
        TransferClaim cl;
        cl.ticketHash = Ticket(0x21).ticketHash;
        cl.clientAttempt.fill(0x77);
        cl.destination = Ticket(0x21).destination;
        auto claim = s.st->ClaimTransferTicket(cl, store::NodeIdentity{2, 2}, 600000);
        Check(!claim.ok() && claim.error() == Error::TicketInvalid && Row(p, cid) == "1|5|" + std::to_string(issuedDv + 1) + "|2\n",
              "T10a-pre-upgrade-ticket-claim-refused-row-unchanged", claim.ok() ? "CLAIMED" : ToString(claim.error()));
    }
    // (c) Claimed (unfinalized) ticket: refused; after finalize: upgrade ok; post-upgrade re-finalize is idempotent
    // and writes nothing.
    {
        const std::string p = MakeFresh("tk_claimed", 15);
        CharacterId cid = 0;
        TransferClaimResult claimed;
        TransferClaim cl;
        {
            auto s = OpenStore(p, DbMode::V15);
            auto c = s.st ? NewCharWithLease(*s.st, "Claim") : CharSetup{};
            if (!c.ok) { Check(false, "T10c-setup"); return; }
            cid = c.cid;
            Check(s.st->IssueTransferTicket(c.rec, c.fence, Ticket(0x31)).ok(), "T10c-issue");
            cl.ticketHash = Ticket(0x31).ticketHash;
            cl.clientAttempt.fill(0x55);
            cl.destination = Ticket(0x31).destination;
            auto r = s.st->ClaimTransferTicket(cl, store::NodeIdentity{2, 2}, 600000);
            Check(r.ok(), "T10c-claim-v15", r.ok() ? "" : ToString(r.error()));
            if (r.ok()) claimed = r.value();
        }
        const std::string before = Snapshot(p);
        offline::Exp16UpgradeReport rep;
        Check(Upgrade(p, &rep) == OfflineStatus::Exp16Refused && Snapshot(p) == before, "T10c-claimed-ticket-refuses-upgrade-unchanged", rep.detail);
        const CharacterFence f{cid, claimed.lease.owner, claimed.lease.epoch};
        {
            auto s = OpenStore(p, DbMode::V15);
            Check(s.st && s.st->FinalizeTransferClaim(claimed.transferId, cl.clientAttempt, f).ok(), "T10c-finalize-v15");
        }
        { Raw r(p); r.Exec("UPDATE character_leases SET expires_db_ms = 1"); }  // Codex 039: no active lease
        Check(Upgrade(p) == OfflineStatus::Ok, "T10c-finalized-ticket-upgrade-ok");
        const std::string row = Row(p, cid);
        auto s = OpenStore(p, DbMode::V16);
        auto again = s.st ? s.st->FinalizeTransferClaim(claimed.transferId, cl.clientAttempt, f) : Result<Unit>(Error::Io);
        Check(!again.ok() && Row(p, cid) == row, "T10c-post-upgrade-refinalize-old-fence-refused-no-write", again.ok() ? "ACCEPTED" : ToString(again.error()));
    }
    // (b) Applied op recorded pre-upgrade, replayed post-upgrade with the same op + old record: idempotent
    // (alreadyApplied, recorded pre-upgrade version), nothing written, migrated row not regressed. Fault variant first.
    {
        const std::string p = MakeFresh("ops", 15);
        CharSetup c;
        const CharacterOp op{0x6001000000000001ull, 0xABCDull};
        int64_t appliedDv = -1;
        {
            auto s = OpenStore(p, DbMode::V15);
            c = s.st ? NewCharWithLease(*s.st, "Opper") : CharSetup{};
            if (!c.ok) { Check(false, "T10b-setup"); return; }
            c.rec.exp = 50;
            s.st->ArmNextOp(op);
            auto sv = s.st->SaveCharacter(c.rec, c.fence);
            appliedDv = s.st->LastOpApplied().dataVersion;
            Check(sv.ok() && !s.st->LastOpApplied().alreadyApplied && appliedDv >= 0, "T10b-op-applied-v15");
        }
        { Raw r(p); r.Exec("UPDATE character_leases SET expires_db_ms = 1"); }  // Codex 039: no active lease
        const std::string before = Snapshot(p);
        X::SetFaultForTest(X::Fault::AfterRows, 1);
        const OfflineStatus fs = Upgrade(p);
        X::SetFaultForTest(X::Fault::None);
        Check(fs == OfflineStatus::Io && Snapshot(p) == before, "T10b-fault-after-row-unchanged");
        Check(Upgrade(p) == OfflineStatus::Ok, "T10b-upgrade-ok");
        const std::string migrated = "1|5|" + std::to_string(appliedDv + 1) + "|0\n";
        Check(Row(p, c.cid) == migrated, "T10b-row-migrated", Row(p, c.cid));
        {
            Raw r(p);
            Check(r.Text("SELECT result_data_version FROM character_applied_ops WHERE character_id = " + std::to_string(c.cid)) ==
                  std::to_string(appliedDv), "T10b-applied-op-row-kept-verbatim");
        }
        auto s = OpenStore(p, DbMode::V16);
        if (!s.st) { Check(false, "T10b-v16-open"); return; }
        {
            s.st->ArmNextOp(op);
            auto oldFence = s.st->SaveCharacter(c.rec, c.fence);
            Check(!oldFence.ok() && Row(p, c.cid) == migrated, "T10b-replay-old-fence-refused", oldFence.ok() ? "ACCEPTED" : ToString(oldFence.error()));
        }
        auto nl = s.st->AcquireCharacterLease(c.cid, store::NodeIdentity{4, 4}, 600000);
        if (!nl.ok()) { Check(false, "T10b-new-lease"); return; }
        c.fence = CharacterFence{c.cid, nl.value().owner, nl.value().epoch};
        s.st->ArmNextOp(op);
        auto replay = s.st->SaveCharacter(c.rec, c.fence);  // old-curve record (exp 50), old dv
        const OpApplied la = s.st->LastOpApplied();
        Check(replay.ok() && la.alreadyApplied && la.dataVersion == appliedDv && Row(p, c.cid) == migrated,
              "T10b-replay-idempotent-no-regression", replay.ok() ? Row(p, c.cid) : ToString(replay.error()));
        s.st->ArmNextOp(CharacterOp{op.opId, op.fingerprint + 1});
        auto conflict = s.st->SaveCharacter(c.rec, c.fence);
        Check(!conflict.ok() && conflict.error() == Error::OpConflict && Row(p, c.cid) == migrated, "T10b-same-op-other-fingerprint-OpConflict");
        s.st->ArmNextOp(CharacterOp{op.opId + 1, 1});
        auto fresh = s.st->SaveCharacter(c.rec, c.fence);
        Check(!fresh.ok() && fresh.error() == Error::StaleSnapshot && Row(p, c.cid) == migrated,
              "T10b-new-op-with-old-record-StaleSnapshot", fresh.ok() ? "ACCEPTED" : ToString(fresh.error()));
    }
}

int main(int argc, char** argv)
{
    const std::string base = argc > 1 ? argv[1] : ".";
    g_dir = base + "/exp16_sqlite_" + std::to_string(MMO_GETPID());
    std::error_code ec;
    fs::create_directories(fs::u8path(g_dir), ec);
    try {
    FixtureRequire(!ec, "fixture directory creation failed: " + ec.message());
    TestFixtureCloneIsolation();
    TestSchemaEquivalence();
    TestOpeners();
    TestMigrateCannotReach16();
    TestBadRows();
    TestDuplicateId();
    TestValuesAndDataVersion();
    TestStaleAfterUpgrade();
    TestFaults();
    TestGuards();
    TestTicketsAndOps();
    } catch (const std::exception& error) {
        // FixtureRequire already counted FAIL. Abort dependent cases, retain evidence.
        if (g_fail == 0) Check(false, "fixture-exception", error.what());
        std::printf("fixture setup aborted dependent cases: %s\n", error.what());
    }
    std::printf("exp16_sqlite_upgrade_tests: %d passed, %d failed\n", g_pass, g_fail);
    if (g_fail == 0) fs::remove_all(fs::u8path(g_dir), ec);
    else std::printf("kept fixtures in %s\n", g_dir.c_str());
    return g_fail == 0 ? 0 : 1;
}
