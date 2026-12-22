// Schema16 step F: mmo_exp16_upgrade CLI (Server/Tools/Exp16UpgradeCli.*) on real SQLite files + real deployment
// locks (run on Windows or a local Linux FS, not /mnt/c 9p). Usage: exp16_upgrade_cli_tests <work dir>. Fixtures live
// in <work dir>/exp16_cli_<pid>/ and are removed when the run passes. Prints PASS/FAIL lines and a summary.
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "CappedOpen.h"
#include "Crypto.h"
#include "DeployLock.h"
#include "Exp16UpgradeCli.h"
#include "Persistence.h"
#include "Sha256Stream.h"
#include "WorldStore.h"
#include "sqlite3.h"

#include <cctype>
#include <chrono>
#include <cstdlib>
#include <random>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#include <process.h>
#define MMO_GETPID _getpid
#else
#include <sys/resource.h>
#include <unistd.h>
#define MMO_GETPID getpid
#endif

// Process peak resident memory in bytes (Windows PeakWorkingSetSize, POSIX ru_maxrss).
static unsigned long long PeakRssBytes()
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS c{};
    c.cb = sizeof c;
    return K32GetProcessMemoryInfo(GetCurrentProcess(), &c, sizeof c) ? (unsigned long long)c.PeakWorkingSetSize : 0ull;
#else
    rusage u{};
    getrusage(RUSAGE_SELF, &u);
    return (unsigned long long)u.ru_maxrss * 1024ull;
#endif
}

using namespace mmo;
using namespace mmo::persist;
namespace fs = std::filesystem;
namespace cli = mmo::tools::exp16cli;
using offline::OfflineStatus;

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
static std::string Snapshot(const std::string& p)
{
    std::string s = Sha(p);
    for (const char* sfx : {"-wal", "-shm", "-journal"}) s += Exists(p + sfx) ? std::string("|1") + sfx : std::string("|0") + sfx;
    return s;
}
static std::string Listing()
{
    std::set<std::string> names;
    for (const auto& e : fs::directory_iterator(fs::u8path(g_dir))) names.insert(e.path().filename().u8string());
    std::string s;
    for (const auto& n : names) s += n + "\n";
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
};

static const std::string kId = "exp16_cli_test_instance_01";

// Cache only the closed, empty canonical v15 setup; migration, seeding and CLI work stay per case.
struct FixtureFailure {};
static void FixtureRequire(bool ok, const std::string& what)
{
    if (!ok) { Check(false, "fixture/" + what); throw FixtureFailure{}; }
}
static std::unique_ptr<deploy::FileDeployLock> FixtureEx(const std::string& p)
{
    deploy::LockStatus status;
    std::string error;
    auto lock = deploy::FileDeployLock::Acquire(p, deploy::LockMode::Exclusive, status, error);
    FixtureRequire(lock != nullptr, "exclusive-lock " + p + " " + error);
    return lock;
}
static void FixtureNoSidecars(const std::string& p, bool allowEmptyWal = false)
{
    for (const char* suffix : {"-wal", "-shm", "-journal"}) {
        std::error_code error;
        const auto path = fs::u8path(p + suffix);
        const bool exists = fs::exists(path, error);
        FixtureRequire(!error, "sidecar-stat " + p);
        if (exists && allowEmptyWal && std::string(suffix) == "-wal") {
            const auto size = fs::file_size(path, error);
            FixtureRequire(!error && size == 0, "pending-wal " + p);
        } else FixtureRequire(!exists, "unexpected-sidecar " + p + suffix);
    }
}
static std::string FixtureHash(const std::string& p)
{
    std::string hash, error;
    FixtureRequire(cli::Sha256File(p, hash, error), "hash " + p + " " + error);
    return hash;
}
static std::string FixtureSchema(Database& db)
{
    std::string schema;
    auto row = [](void* context, int columns, char** values, char**) -> int {
        auto& out = *static_cast<std::string*>(context);
        for (int i = 0; i < columns; ++i) {
            const std::string value = values[i] ? values[i] : "<null>";
            out += std::to_string(value.size()) + ":" + value;
        }
        out += "\n";
        return 0;
    };
    FixtureRequire(sqlite3_exec(db.Handle(), "SELECT type,name,tbl_name,sql FROM sqlite_schema ORDER BY type,name",
                               row, &schema, nullptr) == SQLITE_OK && !schema.empty(), "schema-read");
    return schema;
}
static std::string FixtureInspect(const std::string& p, const deploy::FileDeployLock& lock)
{
    std::unique_ptr<Database> db;
    FixtureRequire(offline::OpenOfflineReadOnlyImmutable(p, lock, db) == OfflineStatus::Ok && db, "immutable-open");
    offline::DbState state;
    FixtureRequire(offline::ReadState(*db, p, lock, state) == OfflineStatus::Ok && state.version == 15 &&
                       state.identityRow && state.identity == kId, "actual-v15-identity");
    sqlite3_stmt* statement = nullptr;
    const int prepared = sqlite3_prepare_v2(db->Handle(),
        "SELECT (SELECT count(*) FROM accounts)+(SELECT count(*) FROM characters)+"
        "(SELECT count(*) FROM character_leases)+(SELECT count(*) FROM transfer_tickets)", -1, &statement, nullptr);
    const bool empty = prepared == SQLITE_OK && sqlite3_step(statement) == SQLITE_ROW &&
                       sqlite3_column_int64(statement, 0) == 0 && sqlite3_step(statement) == SQLITE_DONE;
    sqlite3_finalize(statement);
    FixtureRequire(empty, "canonical-empty-setup");
    return FixtureSchema(*db);  // db closes before the caller can copy or mutate anything.
}
struct FixtureTemplate { std::string path, hash, schema; };
static FixtureTemplate g_template;  // Paths and sealed evidence only; never retain a DB handle or lock.
// Refuse even dangling symlinks and directories; checking never opens/replays SQLite.
static bool FixtureDestinationAbsent(const std::string& p)
{
    for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
        std::error_code error;
        const auto status = fs::symlink_status(fs::u8path(p + suffix), error);
        if (error && error != std::errc::no_such_file_or_directory) return false;
        if (status.type() != fs::file_type::not_found) return false;
    }
    return true;
}
static bool TryCloneV15(const std::string& p);
static void TestFixtureDestinationControls()
{
    for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
        const std::string p = NewPath("fixture_destination");
        Check(FixtureDestinationAbsent(p), "fixture/new-destination-accepted");
        const std::string target = p + suffix;
        { std::ofstream file(fs::u8path(target), std::ios::binary); file << "collision-evidence"; }
        FixtureRequire(Bytes(target) == "collision-evidence", "negative-control-write");
        Check(!TryCloneV15(p), std::string("fixture/actual-clone-destination-refused") + suffix);
        Check(Bytes(target) == "collision-evidence", "fixture/refused-evidence-unchanged");
        Check(std::string(suffix).empty() || !Exists(p), "fixture/refusal-no-main-created");
        std::error_code error;
        FixtureRequire(fs::remove(fs::u8path(target), error) && !error, "negative-control-cleanup");
    }
    const std::string directory = NewPath("fixture_destination_directory");
    std::error_code error;
    FixtureRequire(fs::create_directory(fs::u8path(directory), error) && !error, "directory-control-create");
    Check(!TryCloneV15(directory), "fixture/actual-clone-directory-refused");
    Check(fs::is_directory(fs::u8path(directory)), "fixture/refused-directory-preserved");
    FixtureRequire(fs::remove(fs::u8path(directory), error) && !error, "directory-control-cleanup");
}
static bool TryCloneV15(const std::string& p)
{
    // Reject known collisions before acquiring a lock on a potentially non-file path.
    // Repeat under EX below so this preflight cannot authorize a raced destination.
    if (!FixtureDestinationAbsent(p)) return false;
    if (g_template.path.empty()) {
        const std::string folder = g_dir + "/templates";
        std::error_code error;
        fs::create_directories(fs::u8path(folder), error);
        FixtureRequire(!error, "template-directory");
        const std::string source = folder + "/canonical15.db";
        auto lock = FixtureEx(source);
        FixtureNoSidecars(source);
        FixtureRequire(!fs::exists(fs::u8path(source), error) && !error, "template-create-new");
        std::unique_ptr<Database> db;
        FixtureRequire(offline::InitFresh(source, *lock, 15, DbIdentity::Exact(kId),
                                         "exp16_upgrade_cli_tests", db) == OfflineStatus::Ok && db,
                       "template-init-fresh");
        FixtureRequire(db->SchemaVersion() == 15 && sqlite3_get_autocommit(db->Handle()), "template-closed-transaction");
        int frames = -1, completed = -1;
        FixtureRequire(sqlite3_wal_checkpoint_v2(db->Handle(), nullptr, SQLITE_CHECKPOINT_TRUNCATE,
                                                &frames, &completed) == SQLITE_OK, "template-checkpoint");
        db.reset();
        FixtureNoSidecars(source, true);
        const std::string schema = FixtureInspect(source, *lock);
        FixtureNoSidecars(source, true);
        g_template = {source, FixtureHash(source), schema};
    }
    auto sourceLock = FixtureEx(g_template.path);
    auto destinationLock = FixtureEx(p);
    FixtureNoSidecars(g_template.path, true);
    if (!FixtureDestinationAbsent(p)) return false;
    FixtureRequire(FixtureHash(g_template.path) == g_template.hash, "template-source-unchanged");
    std::error_code error;
    FixtureRequire(fs::copy_file(fs::u8path(g_template.path), fs::u8path(p), fs::copy_options::none, error) && !error,
                   "clone-create-new");
    FixtureRequire(FixtureHash(p) == g_template.hash, "clone-exact-hash");
    FixtureRequire(FixtureInspect(p, *destinationLock) == g_template.schema, "clone-actual-schema");
    FixtureNoSidecars(p);
    FixtureRequire(FixtureHash(p) == g_template.hash && FixtureHash(g_template.path) == g_template.hash,
                   "clone-and-template-unchanged-after-inspect");
    return true;
}
static std::string CloneV15(const std::string& p)
{
    FixtureRequire(TryCloneV15(p), "destination-and-sidecars-absent");
    return p;
}

static void TestFixtureCloneIsolation()
{
    const std::string first = CloneV15(NewPath("fixture_isolation_a"));
    const std::string second = CloneV15(NewPath("fixture_isolation_b"));
    Check(first != second && FixtureHash(first) == FixtureHash(second), "fixture/distinct-clones-equal-preimage");
    { Raw db(first); FixtureRequire(db.Exec("PRAGMA user_version=14").empty(), "isolation-private-mutation"); }
    Check(FixtureHash(first) != g_template.hash, "fixture/private-clone-mutated");
    Check(FixtureHash(second) == g_template.hash && FixtureHash(g_template.path) == g_template.hash,
          "fixture/other-clone-and-template-isolated");
}

static std::string MakeV(const std::string& tag, int version, bool seed = true)
{
    const std::string p = NewPath(tag);
    if (version == 15) CloneV15(p);
    else {
        deploy::LockStatus st;
        std::string e;
        auto x = deploy::FileDeployLock::Acquire(p, deploy::LockMode::Exclusive, st, e);
        std::unique_ptr<Database> db;
        OfflineStatus s = x ? offline::InitFresh(p, *x, version, DbIdentity::Exact(kId), "exp16_upgrade_cli_tests", db)
                            : OfflineStatus::Io;
        if (s != OfflineStatus::Ok) std::printf("  InitFresh %s v%d failed: %s %s\n", tag.c_str(), version, offline::ToString(s), e.c_str());
    }
    if (seed) {
        Raw r(p);
        const std::string err = r.Exec(
            "BEGIN; INSERT INTO accounts(id, username, password_hash) VALUES (1, 'acct1', 'x');"
            "INSERT INTO characters(id, account_id, name, class_id, level, exp, gold, data_version) VALUES"
            " (1, 1, 'c1', 1, 1, 0, 0, 0), (2, 1, 'c2', 1, 1, 50, 0, 4), (3, 1, 'c3', 1, 1, 100, 0, 0),"
            " (4, 1, 'c4', 1, 45, 4294967295, 0, 1);"
            "COMMIT;");
        if (!err.empty()) std::printf("  seed %s failed: %s\n", tag.c_str(), err.c_str());
    }
    return p;
}

struct Run { int code; std::string out; };
static Run Cli(const std::vector<std::string>& args)
{
    std::ostringstream o, e;
    const int c = cli::RunExp16UpgradeCli(args, o, e);
    return Run{c, o.str() + e.str()};
}
static std::vector<std::string> Up(const std::string& db, const std::string& bak)
{
    return {"--backend", "sqlite", "--db", db, "--backup-out", bak, "--i-have-stopped-all-servers"};
}
static bool Has(const Run& r, const std::string& s) { return r.out.find(s) != std::string::npos; }
static std::string Version(const std::string& p) { Raw r(p); return r.Text("PRAGMA user_version"); }

static std::set<int> g_codes;
static void Seen(int c) { g_codes.insert(c); }

// ---------------- success + already migrated ----------------
static void TestSuccessAndAlready()
{
    const std::string p = MakeV("ok", 15);
    const std::string before = Bytes(p), bak = p + ".bak";
    Check(Version(p) == "15" && Snapshot(p).find("|0-wal|0-shm|0-journal") != std::string::npos, "S-fixture-clean-v15");
    Run r = Cli(Up(p, bak));
    Seen(r.code);
    Check(r.code == cli::kExitOk && Has(r, "RESULT OK"), "S-exit-ok", r.out);
    Check(Version(p) == "16", "S-db-at-16");
    Check(Exists(bak) && Bytes(bak) == before, "S-backup-byte-identical-to-pre-upgrade-file");
    Check(Version(bak) == "15", "S-backup-is-v15");
    {
        Raw db(p);
        Check(db.Text("SELECT backup_sha256 FROM mmo_exp_profile") == Sha(bak), "S-profile-records-verified-backup-digest",
              db.Text("SELECT backup_sha256 FROM mmo_exp_profile") + " vs " + Sha(bak));
        Check(db.Text("SELECT migrated_by FROM mmo_exp_profile") == "mmo_exp16_upgrade", "S-migrated-by");
        Check(db.Text("SELECT count(*) FROM mmo_exp16_migration") == "4", "S-audit-rows");
    }
    Check(Has(r, "backup verified: ") && Has(r, Sha(bak)), "S-prints-verified-digest");
    {
        // Nothing but the db, its own (pre-existing) deployment lock and the backup: no <backup>.deploy.lock left.
        const std::string base = fs::u8path(p).filename().u8string();
        std::set<std::string> related;
        for (const auto& e : fs::directory_iterator(fs::u8path(g_dir))) {
            const std::string n = e.path().filename().u8string();
            if (n.compare(0, base.size(), base) == 0) related.insert(n);
        }
        const std::set<std::string> want = {base, base + ".deploy.lock", base + ".bak"};
        std::string got;
        for (const auto& n : related) got += n + " ";
        Check(related == want, "S-no-extra-files-next-to-backup", got);
    }

    const std::string snap = Snapshot(p);
    Run again = Cli(Up(p, p + ".bak2"));
    Seen(again.code);
    Check(again.code == cli::kExitAlreadyMigrated && Has(again, "ALREADY_MIGRATED"), "A-exit-already-migrated", again.out);
    Check(Snapshot(p) == snap, "A-db-byte-identical");
    Run existing = Cli(Up(p, bak));
    Check(existing.code == cli::kExitUsage && Has(existing, "already exists") && Bytes(bak) == before, "A-backup-never-overwritten", existing.out);
    Seen(existing.code);
}

// ---------------- refusals: active lease, ticket in flight ----------------
static void TestRefusedInFlight()
{
    {
        const std::string p = MakeV("lease", 15);
        { Raw r(p); Check(r.Exec("INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms)"
                                 " VALUES (2, 1, 1, 1, 9000000000000000)").empty(), "R-lease-seed"); }
        const std::string snap = Snapshot(p), ls = Listing();
        Run r = Cli(Up(p, p + ".bak"));
        Seen(r.code);
        Check(r.code == cli::kExitRefusedInFlight && Has(r, "active leases=1, transfer tickets in flight=0"), "R-lease-exit-20-counts", r.out);
        Check(Snapshot(p) == snap && Version(p) == "15", "R-lease-db-byte-identical");
        Check(!Exists(p + ".bak") && Listing() == ls, "R-lease-no-backup-written");
        Run d = Cli({"--backend", "sqlite", "--db", p, "--dry-run"});
        Check(d.code == cli::kExitRefusedInFlight && Has(d, "active leases=1") && Snapshot(p) == snap, "R-lease-dry-run-20", d.out);
        // Expired lease does not refuse.
        { Raw x(p); x.Exec("UPDATE character_leases SET expires_db_ms = 1"); }
        Run ok = Cli(Up(p, p + ".bak"));
        Check(ok.code == cli::kExitOk, "R-expired-lease-does-not-refuse", ok.out);
    }
    {
        const std::string p = MakeV("ticket", 15);
        {
            Raw r(p);
            Check(r.Exec("INSERT INTO transfer_tickets(transfer_id, character_id, account_id, op_id, fingerprint, source_node,"
                         " source_boot, source_epoch, dest_world, dest_map, dest_region, result_data_version, ticket_hash,"
                         " issued_db_ms, expires_db_ms, state, claim_attempt, finalize_by_db_ms) VALUES (randomblob(16), 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0,"
                         " randomblob(32), 1, 2, 1, randomblob(16), 3)").empty(), "R-ticket-seed (claimed, expired issue clock)");
        }
        const std::string snap = Snapshot(p), ls = Listing();
        Run r = Cli(Up(p, p + ".bak"));
        Check(r.code == cli::kExitRefusedInFlight && Has(r, "active leases=0, transfer tickets in flight=1"), "R-ticket-exit-20-counts", r.out);
        Check(Snapshot(p) == snap && Version(p) == "15" && !Exists(p + ".bak") && Listing() == ls, "R-ticket-db-byte-identical-no-backup");
        { Raw x(p); x.Exec("UPDATE transfer_tickets SET state = 0, claim_attempt = NULL, finalize_by_db_ms = 0, expires_db_ms = 9000000000000000"); }
        const std::string snap2 = Snapshot(p);
        Run issued = Cli(Up(p, p + ".bak"));
        Check(issued.code == cli::kExitRefusedInFlight && Has(issued, "transfer tickets in flight=1") && Snapshot(p) == snap2,
              "R-issued-unexpired-ticket-exit-20", issued.out);
        { Raw x(p); x.Exec("UPDATE transfer_tickets SET expires_db_ms = 1"); }
        Run ok = Cli(Up(p, p + ".bak"));
        Check(ok.code == cli::kExitOk, "R-expired-issued-ticket-does-not-refuse", ok.out);
    }
}

// ---------------- backup verification failure (test seam) ----------------
static void TestBackupCorrupt()
{
    const std::string p = MakeV("corrupt", 15);
    const std::string snap = Snapshot(p);
    cli::testing::SetAfterBackupCopyHook([](const std::string& bak) {
        std::fstream f(fs::u8path(bak), std::ios::in | std::ios::out | std::ios::binary);
        f.seekg(200);
        char c = 0;
        f.read(&c, 1);
        c = char(c ^ 0x5a);
        f.seekp(200);
        f.write(&c, 1);
    });
    Run r = Cli(Up(p, p + ".bak"));
    cli::testing::SetAfterBackupCopyHook(nullptr);
    Seen(r.code);
    Check(r.code == cli::kExitBackupFailed && Has(r, "NOT byte-identical"), "B-corrupt-copy-exit-4", r.out);
    Check(Snapshot(p) == snap && Version(p) == "15", "B-db-unmigrated-byte-identical");

    // Truncated copy.
    const std::string q = MakeV("trunc", 15);
    const std::string snapq = Snapshot(q);
    cli::testing::SetAfterBackupCopyHook([](const std::string& bak) { fs::resize_file(fs::u8path(bak), 1024); });
    Run t = Cli(Up(q, q + ".bak"));
    cli::testing::SetAfterBackupCopyHook(nullptr);
    Check(t.code == cli::kExitBackupFailed && Snapshot(q) == snapq && Version(q) == "15", "B-truncated-copy-exit-4", t.out);
}

// ---------------- dry run ----------------
static void TestDryRun()
{
    const std::string p = MakeV("dry", 15);
    const std::string snap = Snapshot(p), ls = Listing();
    Run r = Cli({"--backend", "sqlite", "--db", p, "--dry-run"});
    Check(r.code == cli::kExitOk && Has(r, "DRY RUN") && Has(r, "plan: 4 character(s)") && Has(r, "at 100% progress"),
          "D-dry-run-ok-summary", r.out);
    Check(Snapshot(p) == snap && Listing() == ls && Version(p) == "15", "D-dry-run-writes-nothing", Listing() + "vs\n" + ls);
    const std::string v16 = MakeV("dry16", 16, false);
    Run a = Cli({"--backend", "sqlite", "--db", v16, "--dry-run"});
    Check(a.code == cli::kExitAlreadyMigrated, "D-dry-run-v16-already", a.out);
}

// ---------------- CommittedCleanupFailed (existing fault seam) + rolled back ----------------
static void TestFaults()
{
    const std::string p = MakeV("cleanup", 15);
    offline::exp16::SetFaultForTest(offline::exp16::Fault::AfterCommitCleanup);
    Run r = Cli(Up(p, p + ".bak"));
    offline::exp16::SetFaultForTest(offline::exp16::Fault::None);
    Seen(r.code);
    Check(r.code == cli::kExitCommittedCleanupFailed && Has(r, "upgrade COMMITTED, connection unusable"), "F-committed-cleanup-exit-30", r.out);
    Check(Version(p) == "16", "F-committed-cleanup-db-is-16");

    const std::string q = MakeV("rollback", 15);
    const std::string before = Bytes(q);
    offline::exp16::SetFaultForTest(offline::exp16::Fault::BeforeCommit);
    Run b = Cli(Up(q, q + ".bak"));
    offline::exp16::SetFaultForTest(offline::exp16::Fault::None);
    Seen(b.code);
    Check(b.code == cli::kExitNotChanged && Has(b, "nothing changed"), "F-before-commit-exit-50", b.out);
    Check(Version(q) == "15" && Sha(q) == Sha(q + ".bak") && Bytes(q) == before, "F-before-commit-db-unchanged");
}

// ---------------- refusals before touching anything ----------------
static void TestUsageAndLock()
{
    const std::string p = MakeV("usage", 15);
    const std::string snap = Snapshot(p), ls = Listing();
    auto usage = [&](const std::vector<std::string>& a, const std::string& name) {
        Run r = Cli(a);
        Seen(r.code);
        Check(r.code == cli::kExitUsage && Snapshot(p) == snap && Listing() == ls, name, r.out);
    };
    usage({"--backend", "sqlite", "--db", p, "--backup-out", p + ".bak"}, "U-no-confirmation");
    usage({}, "U-no-args");
    usage({"--db", p, "--backup-out", p + ".bak", "--i-have-stopped-all-servers"}, "U-no-backend");
    usage({"--backend", "sqlite", "--backup-out", p + ".bak", "--i-have-stopped-all-servers"}, "U-no-db");
    usage({"--backend", "sqlite", "--db", p, "--i-have-stopped-all-servers"}, "U-no-backup-out");
    usage({"--backend", "sqlite", "--db", p, "--backup-out", p, "--i-have-stopped-all-servers"}, "U-backup-is-db");
    usage({"--backend", "sqlite", "--db", p, "--backup-out", p + ".bak", "--i-have-stopped-all-servers",
           "--pg-backup-sha256", std::string(64, 'a')}, "U-sqlite-rejects-typed-digest");
    usage({"--backend", "sqlite", "--db", p, "--db", p, "--backup-out", p + ".bak", "--i-have-stopped-all-servers"}, "U-duplicate-arg");
    usage({"--backend", "sqlite", "--db", p, "--backup-out", p + ".bak", "--i-have-stopped-all-servers", "--force"}, "U-unknown-arg");
    usage({"--backend", "mysql", "--i-have-stopped-all-servers"}, "U-bad-backend");
    usage({"--backend", "pg", "--pg-schema", "s", "--pg-backup", p, "--pg-backup-sha256", std::string(64, 'a'),
           "--i-have-stopped-all-servers"}, "U-pg-no-target");
    usage({"--backend", "pg", "--pg-target", "host=127.0.0.1 port=1 dbname=x schema=s", "--pg-schema", "s", "--pg-backup", p,
           "--pg-backup-sha256", std::string(64, 'a'), "--dry-run"}, "U-pg-dry-run-not-supported");

    // Lock busy: a "server" holds the shared deployment lock.
    {
        deploy::LockStatus st;
        std::string e;
        auto shared = deploy::FileDeployLock::Acquire(p, deploy::LockMode::Shared, st, e);
        Check(shared != nullptr, "L-shared-lock-held", e);
        Run r = Cli(Up(p, p + ".bak"));
        Seen(r.code);
        Check(r.code == cli::kExitLockBusy && Snapshot(p) == snap && !Exists(p + ".bak"), "L-lock-busy-exit-3", r.out);
    }
    // Wrong version (14) -> not changed, no backup.
    const std::string v14 = MakeV("v14", 14, false);
    const std::string s14 = Snapshot(v14);
    Run w = Cli(Up(v14, v14 + ".bak"));
    Check(w.code == cli::kExitNotChanged && Snapshot(v14) == s14 && !Exists(v14 + ".bak"), "U-v14-not-changed", w.out);
}

// ---------------- PG backup evidence (no connection is ever made here) ----------------
static void TestPgBackupEvidence()
{
    const std::string f = g_dir + "/dump.sql";
    { std::ofstream o(fs::u8path(f), std::ios::binary); o << "-- pg_dump stand-in\n"; }
    std::string e, sha;
    Check(cli::Sha256File(f, sha, e) && cli::IsLowerHex64(sha), "P-sha-file");
    Check(cli::VerifyPgBackupFile(f, sha, e), "P-verify-ok", e);
    std::string wrong = sha;
    wrong[0] = wrong[0] == '0' ? '1' : '0';
    Check(!cli::VerifyPgBackupFile(f, wrong, e) && e.find("mismatch") != std::string::npos, "P-verify-mismatch", e);
    std::string upper = sha;
    for (auto& c : upper) c = char(std::toupper(static_cast<unsigned char>(c)));
    Check(upper == sha || !cli::VerifyPgBackupFile(f, upper, e), "P-verify-uppercase-refused");
    Check(!cli::VerifyPgBackupFile(g_dir + "/missing.sql", sha, e), "P-verify-missing-refused");
    Check(!cli::VerifyPgBackupFile(g_dir, sha, e), "P-verify-directory-refused");
    const std::string empty = g_dir + "/empty.sql";
    { std::ofstream o(fs::u8path(empty), std::ios::binary); }
    Check(!cli::VerifyPgBackupFile(empty, std::string(64, '0'), e), "P-verify-empty-refused");
    // CLI: a digest mismatch aborts before any connection (target host is unreachable port 1 anyway).
    Run r = Cli({"--backend", "pg", "--pg-target", "host=127.0.0.1 port=1 dbname=x schema=s", "--pg-schema", "s",
                 "--pg-backup", f, "--pg-backup-sha256", wrong, "--i-have-stopped-all-servers"});
    Check(r.code == cli::kExitBackupFailed && Has(r, "mismatch"), "P-cli-mismatch-exit-4", r.out);
}

// ---------------- PG outcome -> exit code mapping (no libpq, no server) ----------------
static void TestPgMapping()
{
    using V = cli::PgResultView;
    auto map = [](V v) { std::ostringstream o; const int c = cli::MapPgResult(v, o); return Run{c, o.str()}; };
    auto mk = [](V::Outcome oc, V::Why w, bool ok, bool poisoned = false, int from = 15, bool verified = false) {
        V v; v.outcome = oc; v.why = w; v.ok = ok; v.connectionPoisoned = poisoned; v.fromVersion = from;
        v.alreadyVerified = verified; v.detail = "d"; return v;
    };
    Check(map(mk(V::Committed, V::None, true)).code == cli::kExitOk, "M-committed-ok-0");
    Run c30 = map(mk(V::Committed, V::CommittedCleanupFailed, true));
    Check(c30.code == cli::kExitCommittedCleanupFailed && Has(c30, "upgrade COMMITTED, connection unusable"), "M-committed-cleanup-failed-30", c30.out);
    Check(map(mk(V::Committed, V::None, true, true)).code == cli::kExitCommittedCleanupFailed, "M-committed-poisoned-30");
    Run u = map(mk(V::Unknown, V::Other, false));
    Check(u.code == cli::kExitUnknown && Has(u, "outcome unknown, re-probe / do not retry blindly"), "M-unknown-40", u.out);
    Check(map(mk(V::Committed, V::Other, false)).code == cli::kExitUnknown, "M-inconsistent-committed-40-not-50");
    Check(map(mk(V::NotCommitted, V::WrongVersion, false, false, 16, true)).code == cli::kExitAlreadyMigrated, "M-genuine-v16-is-10");
    Run tag = map(mk(V::NotCommitted, V::WrongVersion, false, false, 16, false));
    Check(tag.code == cli::kExitNotChanged && Has(tag, "NOT a genuine v16"), "M-v16-unverified-is-50-not-10", tag.out);
    Check(map(mk(V::NotCommitted, V::WrongVersion, false, true, 16, true)).code == cli::kExitNotChanged, "M-poisoned-verification-is-50");
    Check(map(mk(V::NotCommitted, V::WrongVersion, false, false, 14)).code == cli::kExitNotChanged, "M-wrong-version-14-is-50");
    Check(map(mk(V::NotCommitted, V::ActiveLeases, false)).code == cli::kExitRefusedInFlight, "M-active-leases-20");
    Check(map(mk(V::NotCommitted, V::TransfersInFlight, false)).code == cli::kExitRefusedInFlight, "M-transfers-20");
    Check(map(mk(V::NotCommitted, V::Other, false)).code == cli::kExitNotChanged, "M-rolled-back-50");

    // End to end through the CLI with an injected result: arguments + backup-file check run for real, no connection.
    const std::string f = g_dir + "/dump2.sql";
    { std::ofstream o(fs::u8path(f), std::ios::binary); o << "-- dump\n"; }
    std::string sha, e;
    cli::Sha256File(f, sha, e);
    const std::vector<std::string> a = {"--backend", "pg", "--pg-target", "host=127.0.0.1 port=1 dbname=x schema=s",
                                        "--pg-schema", "s", "--pg-backup", f, "--pg-backup-sha256", sha,
                                        "--i-have-stopped-all-servers"};
    struct C { V v; int code; const char* name; };
    const C cases[] = {{mk(V::Committed, V::None, true), cli::kExitOk, "M-cli-ok"},
                       {mk(V::Unknown, V::Other, false), cli::kExitUnknown, "M-cli-unknown-40"},
                       {mk(V::Committed, V::CommittedCleanupFailed, true), cli::kExitCommittedCleanupFailed, "M-cli-cleanup-30"},
                       {mk(V::NotCommitted, V::WrongVersion, false, false, 16, true), cli::kExitAlreadyMigrated, "M-cli-already-10"},
                       {mk(V::NotCommitted, V::WrongVersion, false, false, 16, false), cli::kExitNotChanged, "M-cli-v16-not-genuine-50"},
                       {mk(V::Committed, V::Other, false), cli::kExitUnknown, "M-cli-inconsistent-committed-40"}};
    for (const auto& c : cases) {
        const V v = c.v;
        cli::testing::SetPgResultOverride([v] { return v; });
        Run r = Cli(a);
        Seen(r.code);
        Check(r.code == c.code && Has(r, "semantic content"), c.name, r.out);
    }
    // The override never bypasses the backup check.
    std::vector<std::string> bad = a;
    bad[9] = std::string(64, '0');
    Run b = Cli(bad);
    Check(b.code == cli::kExitBackupFailed, "M-cli-override-still-checks-digest", b.out);
    cli::testing::SetPgResultOverride(nullptr);
}

// ---------------- exit 10 requires a GENUINE v16: dry run, real run AND the direct API ----------------
// Merged from Codex v2 TestAlreadyValidation (five cases, DB bytes + sidecars + directory listing unchanged, direct
// MigrateV15ToV16) and cli2 TestV16Genuine (tampered-profile copy, dropped trigger). Plus: characters off curve 16, and
// the handle is back in autocommit after VerifyExp16 / the direct v16 branch (ROLLBACK verified).
static void TestAlreadyValidation()
{
    struct K { const char* kind; const char* sql; };
    const K kinds[] = {
        {"label", "PRAGMA user_version=16"},  // tag only: a v15 file relabelled
        {"missing", "DROP TABLE mmo_exp_profile"},
        {"tampered", "PRAGMA ignore_check_constraints=ON; DROP TRIGGER mmo_exp_profile_no_update; UPDATE mmo_exp_profile SET max_level=999"},
        {"tampered-copy", "BEGIN; CREATE TABLE p2 AS SELECT * FROM mmo_exp_profile; DROP TABLE mmo_exp_profile;"
                          " ALTER TABLE p2 RENAME TO mmo_exp_profile; UPDATE mmo_exp_profile SET curve_sha256 = 'x'; COMMIT;"},
        {"contract", "DROP TABLE mmo_exp16_migration"},
        {"contract-trigger", "DROP TRIGGER mmo_exp_profile_no_update"},
        {"rows", "PRAGMA ignore_check_constraints=ON; UPDATE characters SET level = 1001 WHERE id = 1"},
        {"real-level", "UPDATE characters SET level = 1.5 WHERE id = 1"},
        {"real-exp", "UPDATE characters SET exp = 0.5 WHERE id = 1"},
        {"valid", ""},
    };
    for (const K& k : kinds) {
        const std::string kind = k.kind;
        const bool valid = kind == "valid";
        const int want = valid ? cli::kExitAlreadyMigrated : cli::kExitNotChanged;
        const std::string p = MakeV("already_" + kind, 15);
        if (kind != "label") {
            const Run up = Cli(Up(p, p + ".bak"));
            Check(up.code == cli::kExitOk, "V-setup-" + kind, up.out);
        }
        if (*k.sql) {
            Raw raw(p);
            const auto ddl = raw.Text("SELECT group_concat(sql, '|') FROM sqlite_schema");
            const auto profile = raw.Text("SELECT group_concat(curve_sha256, '|') FROM mmo_exp_profile");
            const auto identity = raw.Text("SELECT group_concat(db_instance_id, '|') FROM mmo_db_identity");
            Check(raw.Exec(k.sql).empty(), "V-alter-" + kind);
            if (kind == "real-level" || kind == "real-exp") {
                const auto column = kind == "real-level" ? "level" : "exp";
                Check(raw.Text(std::string("SELECT typeof(") + column + ") FROM characters WHERE id=1") == "real",
                      "V-real-storage-observed-" + kind);
                Check(raw.Text("SELECT group_concat(sql, '|') FROM sqlite_schema") == ddl &&
                      raw.Text("SELECT group_concat(curve_sha256, '|') FROM mmo_exp_profile") == profile &&
                      raw.Text("SELECT group_concat(db_instance_id, '|') FROM mmo_db_identity") == identity,
                      "V-real-keeps-contract-profile-identity-" + kind);
            }
        }
        Check(Version(p) == "16", "V-fixture-at-16-" + kind);
        const std::string before = Snapshot(p), listing = Listing();
        const Run dry = Cli({"--backend", "sqlite", "--db", p, "--dry-run"});
        Seen(dry.code);
        Check(dry.code == want, "V-dry-exit-" + kind, dry.out);
        Check(Snapshot(p) == before && Listing() == listing, "V-dry-byte-preserving-" + kind);
        const Run real = Cli(Up(p, p + ".again.bak"));
        Seen(real.code);
        Check(real.code == want, "V-real-exit-" + kind, real.out);
        if (!valid) Check(Has(real, "NOT a genuine v16") && Has(real, "nothing changed"), "V-real-says-refused-" + kind, real.out);
        Check(Snapshot(p) == before && Listing() == listing && !Exists(p + ".again.bak"), "V-real-byte-preserving-no-backup-" + kind);
        {
            deploy::LockStatus lockStatus;
            std::string error;
            auto lock = deploy::FileDeployLock::Acquire(p, deploy::LockMode::Exclusive, lockStatus, error);
            std::unique_ptr<Database> handle;
            const auto opened = lock ? offline::OpenOffline(p, *lock, handle) : OfflineStatus::Io;
            const auto verified = opened == OfflineStatus::Ok ? offline::VerifyExp16(*handle, p, *lock) : opened;
            Check(valid ? verified == OfflineStatus::Ok : verified != OfflineStatus::Ok, "V-verify-api-" + kind, offline::ToString(verified));
            Check(handle && sqlite3_get_autocommit(handle->Handle()) != 0, "V-verify-api-rolled-back-autocommit-" + kind);
            const auto migrated = opened == OfflineStatus::Ok
                ? offline::MigrateV15ToV16(*handle, p, *lock, "verification_test", std::string(64, '0')) : opened;
            Check(valid ? migrated == OfflineStatus::AlreadyMigrated
                        : (migrated != OfflineStatus::AlreadyMigrated && migrated != OfflineStatus::Ok),
                  "V-direct-migration-" + kind, offline::ToString(migrated));
            Check(handle && sqlite3_get_autocommit(handle->Handle()) != 0, "V-direct-migration-rolled-back-autocommit-" + kind);
        }
        Check(Snapshot(p) == before && Listing() == listing, "V-direct-byte-preserving-" + kind);
    }
}

// The common helper must neither commit caller writes nor introduce an idle-handle requirement.
static void TestCharacterDomainSnapshot()
{
    using Status = persist::detail::Exp16CharacterDomainStatus;
    Raw db(":memory:");
    // Raw opens READWRITE only, so use an explicit in-memory connection here.
    sqlite3_close_v2(db.h);
    db.h = nullptr;
    Check(sqlite3_open(":memory:", &db.h) == SQLITE_OK, "D-open");
    Check(db.Exec("CREATE TABLE characters(level INTEGER, exp INTEGER, exp_curve_version INTEGER);"
                  "INSERT INTO characters VALUES(1,9223372036854775807,16)").empty(), "D-integer-fixture");
    Check(persist::detail::ValidateExp16CharacterDomain(db.h) == Status::Ok && sqlite3_get_autocommit(db.h),
          "D-idle-integer-exact-i64");
    Check(db.Exec("BEGIN; UPDATE characters SET exp=0.5").empty(), "D-caller-begin-real");
    Check(persist::detail::ValidateExp16CharacterDomain(db.h) == Status::DomainMismatch && !sqlite3_get_autocommit(db.h),
          "D-real-preserves-caller-transaction");
    Check(db.Exec("ROLLBACK").empty() && db.Text("SELECT exp FROM characters") == "9223372036854775807",
          "D-caller-rollback-restores-exact-value");
    Check(persist::detail::ValidateExp16CharacterDomain(db.h) == Status::Ok, "D-after-rollback-integer");
    Check(db.Exec("DROP TABLE characters").empty() &&
          persist::detail::ValidateExp16CharacterDomain(db.h) == Status::Io, "D-read-failure-distinct-from-domain");
    Check(persist::detail::ValidateExp16CharacterDomain(nullptr) == Status::Io, "D-null-handle-io");
}

// Exercise WorldStore independently: keep the capped handle opened before SQL installs a REAL value.
static void TestRuntimeCharacterDomain()
{
    for (const char* column : {"level", "exp"}) {
        const std::string tag = std::string("world-domain-") + column;
        const std::string p = MakeV(tag, 15);
        Check(Cli(Up(p, p + ".bak")).code == cli::kExitOk, tag + "-upgrade");
        std::unique_ptr<deploy::FileDeployLock> lock;
        OpenRefusal why = OpenRefusal::None;
        std::string error;
        auto db = OpenCappedAcquire(p, CapPolicy{DbMode::V16, DbIdentity::Exact(kId), false}, lock, why, error);
        Check(db != nullptr, tag + "-pre-tamper-capped-handle", error);
        if (!db) continue;
        auto good = store::WorldStore::Open(*db, store::ExperienceProfile::Exp16, error);
        Check(good != nullptr, tag + "-integer-world-opens", error);
        good.reset();
        const std::string sql = std::string("UPDATE characters SET ") + column + "=0.5 WHERE id=1";
        // Level has CHECK(level>=1), so use the smallest nonintegral accepted level.
        const std::string change = std::string(column) == "level" ? "UPDATE characters SET level=1.5 WHERE id=1" : sql;
        Check(sqlite3_exec(db->Handle(), change.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK, tag + "-real-installed");
        sqlite3_stmt* observed = nullptr;
        const std::string query = std::string("SELECT typeof(") + column + ") FROM characters WHERE id=1";
        const bool prepared = sqlite3_prepare_v2(db->Handle(), query.c_str(), -1, &observed, nullptr) == SQLITE_OK;
        const bool real = prepared && sqlite3_step(observed) == SQLITE_ROW &&
            std::string(reinterpret_cast<const char*>(sqlite3_column_text(observed, 0))) == "real";
        sqlite3_finalize(observed);
        Check(real, tag + "-real-storage-observed");
        const int changes = sqlite3_total_changes(db->Handle());
        auto bad = store::WorldStore::Open(*db, store::ExperienceProfile::Exp16, error);
        Check(!bad && error == "Exp16 profile refused: characters outside curve 16", tag + "-world-refuses-domain", error);
        Check(sqlite3_get_autocommit(db->Handle()) && sqlite3_total_changes(db->Handle()) == changes,
              tag + "-world-readonly-rollback");
        const std::string restore = std::string("UPDATE characters SET ") + column + "=1 WHERE id=1";
        Check(sqlite3_exec(db->Handle(), restore.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK, tag + "-restore-integer");
        good = store::WorldStore::Open(*db, store::ExperienceProfile::Exp16, error);
        Check(good != nullptr, tag + "-world-reopens-integer", error);
    }
}

// ---------------- streaming SHA-256 (Sha256Stream) ----------------
static std::string OneShot(const std::string& b)
{
    auto d = crypto::Sha256(reinterpret_cast<const uint8_t*>(b.data()), b.size());
    return crypto::ToHex(d.data(), d.size());
}
static std::string Streamed(const std::string& b, std::mt19937& rng)
{
    cli::Sha256Stream s;
    std::size_t off = 0;
    while (off < b.size()) {  // random split points, including 0-length updates
        const std::size_t n = std::min<std::size_t>(b.size() - off, std::size_t(rng() % 70000));
        s.Update(b.data() + off, n);
        off += n;
    }
    return s.FinalHex();
}
static void TestSha256Stream()
{
    // NIST FIPS 180-4 / CSRC example vectors.
    auto one = [](const std::string& m) { cli::Sha256Stream s; s.Update(m.data(), m.size()); return s.FinalHex(); };
    Check(one("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "H-nist-empty");
    Check(one("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "H-nist-abc");
    Check(one("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1", "H-nist-448-bit");
    {
        cli::Sha256Stream s;  // one million 'a', fed in 1000 x 1000-byte updates
        const std::string k(1000, 'a');
        for (int i = 0; i < 1000; ++i) s.Update(k.data(), k.size());
        Check(s.FinalHex() == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "H-nist-million-a");
    }
    {
        cli::Sha256Stream s;
        s.FinalHex();
        bool threw = false;
        try { s.Update("x", 1); } catch (const crypto::CryptoError&) { threw = true; }
        Check(threw, "H-update-after-final-throws");
    }
    // Cross-check with the one-shot crypto::Sha256 for random sizes and every chunk-boundary size, both in memory
    // (random update splits) and through the CLI's chunked file hash (cli::Sha256File).
    const std::size_t C = cli::kFileChunkBytes;
    std::vector<std::size_t> sizes = {0, 1, 55, 56, 63, 64, 65, 119, 120, 127, 128, 4095, 4096, 4097,
                                      C - 64, C - 1, C, C + 1, C + 63, 2 * C - 1, 2 * C, 2 * C + 1, 3 * C + 12345};
    std::mt19937 rng(20261213u);
    for (int i = 0; i < 12; ++i) sizes.push_back(std::size_t(rng() % (4 * C)));
    int bad = 0, badFile = 0;
    std::string detail;
    for (std::size_t n : sizes) {
        std::string b(n, '\0');
        for (auto& c : b) c = char(rng());
        const std::string ref = OneShot(b);
        if (Streamed(b, rng) != ref) { ++bad; detail += " mem:" + std::to_string(n); }
        const std::string f = g_dir + "/hash_" + std::to_string(n) + ".bin";
        { std::ofstream o(fs::u8path(f), std::ios::binary); o.write(b.data(), std::streamsize(b.size())); }
        std::string got, e;
        if (!cli::Sha256File(f, got, e) || got != ref) { ++badFile; detail += " file:" + std::to_string(n) + e; }
        std::error_code ec;
        fs::remove(fs::u8path(f), ec);
    }
    Check(bad == 0, "H-stream-equals-one-shot-" + std::to_string(sizes.size()) + "-sizes", detail);
    Check(badFile == 0, "H-file-hash-equals-one-shot-incl-chunk-boundaries", detail);
}

// ---------------- large DB: the backup copy + verification stream in bounded memory ----------------
static std::size_t EnvSize(const char* name, std::size_t dflt)
{
    const char* v = std::getenv(name);
    return v && *v ? std::size_t(std::strtoull(v, nullptr, 10)) : dflt;
}
static void TestLargeDb()
{
    const std::size_t mb = EnvSize("MMO_EXP16_CLI_LARGE_MB", 64);          // ctest: 64 MB; manual stress: 1100+
    const std::size_t limitMb = EnvSize("MMO_EXP16_CLI_PEAK_LIMIT_MB", 48); // extra peak allowed for the CLI run
    using Clock = std::chrono::steady_clock;
    auto secs = [](Clock::time_point a) { return std::chrono::duration<double>(Clock::now() - a).count(); };
    const auto t0 = Clock::now();
    const std::string p = MakeV("large", 15);
    {
        Raw r(p);
        const std::string err = r.Exec("BEGIN; CREATE TABLE stress_pad(b BLOB);"
                                       "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < " +
                                       std::to_string(mb) + ") INSERT INTO stress_pad SELECT randomblob(1048576) FROM c;"
                                       "COMMIT;");
        Check(err.empty(), "LG-fixture-built", err);
    }
    std::error_code ec;
    const auto size = fs::file_size(fs::u8path(p), ec);
    Check(!ec && size >= mb * 1048576ull, "LG-fixture-size-" + std::to_string(mb) + "MB", std::to_string(size));
    const double tGen = secs(t0);
    // Pre-upgrade digest via the streaming hasher (bounded), cross-checked below against the one-shot hasher.
    std::string pre, e;
    Check(cli::Sha256File(p, pre, e), "LG-pre-digest", e);
    const unsigned long long before = PeakRssBytes();
    const auto t1 = Clock::now();
    Run r = Cli(Up(p, p + ".bak"));
    const double tCli = secs(t1);
    const unsigned long long after = PeakRssBytes();
    const unsigned long long grow = after > before ? after - before : 0;
    std::printf("  LARGE: db %llu bytes, fixture %.2fs, cli %.2fs (%.1f MB/s incl. copy+2 hashes+compare+migrate), "
                "peak RSS before %.1f MB, after %.1f MB, growth %.1f MB (limit %zu MB)\n",
                (unsigned long long)size, tGen, tCli, size / 1048576.0 / (tCli > 0 ? tCli : 1), before / 1048576.0,
                after / 1048576.0, grow / 1048576.0, limitMb);
    Check(r.code == cli::kExitOk && Version(p) == "16", "LG-upgrade-ok", r.out);
    Check(grow < limitMb * 1048576ull, "LG-peak-memory-bounded", std::to_string(grow));
    std::string bak;
    Check(cli::Sha256File(p + ".bak", bak, e) && bak == pre && Has(r, pre), "LG-backup-digest-equals-pre-upgrade", e);
    { Raw db(p); Check(db.Text("SELECT backup_sha256 FROM mmo_exp_profile") == pre, "LG-profile-records-digest"); }
    if (mb <= 256) Check(Sha(p + ".bak") == pre, "LG-one-shot-cross-check");  // whole-file read only at test sizes
    Check(Version(p + ".bak") == "15", "LG-backup-is-v15");
    fs::remove(fs::u8path(p), ec);
    fs::remove(fs::u8path(p + ".bak"), ec);
}

int main(int argc, char** argv)
{
    const std::string base = argc > 1 ? argv[1] : ".";
    g_dir = base + "/exp16_cli_" + std::to_string(MMO_GETPID());
    fs::create_directories(fs::u8path(g_dir));
    try {
    TestLargeDb();  // first: its peak-memory growth is measured against a process that has not hashed anything big
    if (std::getenv("MMO_EXP16_CLI_LARGE_ONLY")) {  // manual stress mode (not ctest)
        std::printf("SUMMARY: %d passed, %d failed\n", g_pass, g_fail);
        if (g_fail == 0) { std::error_code ec; fs::remove_all(fs::u8path(g_dir), ec); }
        return g_fail == 0 ? 0 : 1;
    }
    TestFixtureDestinationControls();
    TestFixtureCloneIsolation();
    TestSha256Stream();
    TestAlreadyValidation();
    TestCharacterDomainSnapshot();
    TestRuntimeCharacterDomain();
    TestSuccessAndAlready();
    TestRefusedInFlight();
    TestBackupCorrupt();
    TestDryRun();
    TestFaults();
    TestUsageAndLock();
    TestPgBackupEvidence();
    TestPgMapping();
    // Every exit code is distinct (and every one observed here maps to its own name).
    const int all[] = {cli::kExitOk, cli::kExitUsage, cli::kExitLockBusy, cli::kExitBackupFailed, cli::kExitAlreadyMigrated,
                       cli::kExitRefusedInFlight, cli::kExitCommittedCleanupFailed, cli::kExitUnknown, cli::kExitNotChanged};
    std::set<int> codes(std::begin(all), std::end(all));
    std::set<std::string> names;
    for (int c : all) names.insert(cli::ExitName(c));
    Check(codes.size() == 9 && names.size() == 9 && !names.count("?"), "X-exit-codes-and-names-distinct");
    std::string seen;
    for (int c : g_codes) seen += std::to_string(c) + " ";
    Check(g_codes.size() == 9, "X-observed-all-9-distinct-codes", seen);
    } catch (const FixtureFailure&) {
        std::printf("Fixture setup failed; dependent cases were not executed.\n");
    }
    std::printf("SUMMARY: %d passed, %d failed\n", g_pass, g_fail);
    if (g_fail == 0) { std::error_code ec; fs::remove_all(fs::u8path(g_dir), ec); }
    return g_fail == 0 ? 0 : 1;
}
