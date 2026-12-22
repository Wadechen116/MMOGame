// Schema17: mmo_party17_upgrade CLI (Server/Tools/Party17UpgradeCli.*), modeled on exp16_upgrade_cli_tests.
//   party17_upgrade_cli_tests sqlite <work dir>  - real SQLite files + real deployment locks (Windows or a local Linux
//                                                  FS, not /mnt/c 9p). Fixtures in <work dir>/p17_cli_<pid>/, removed
//                                                  when the run passes.
//   party17_upgrade_cli_tests pg                 - real PostgreSQL on private schemas mmo_test_p17cli_<pid>_<n>; needs
//                                                  MMO_PG_CONNINFO (conninfo WITHOUT password), else exit 77 (NOT
//                                                  TESTED). Only its own schemas are created and dropped.
// Mutant check: a build with -DMMO_EXP16_CLI_MUTANT=1 (the shared backup verification skipped) must FAIL the sqlite mode.
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "CappedOpen.h"
#include "Crypto.h"
#include "DeployLock.h"
#include "Exp16UpgradeCli.h"
#include "Party17UpgradeCli.h"
#include "Persistence.h"
#include "sqlite3.h"
#ifdef MMO_P17_CLI_HAVE_PG
#include "PgCappedOpen.h"
#include "PgConn.h"
#include "PgExp16Upgrade.h"
#include "PgWorldStore.h"
#endif

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <vector>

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
namespace cli = mmo::tools::party17cli;
namespace e16 = mmo::tools::exp16cli;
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

static const std::string kId = "p17_cli_test_instance_01";

// Fresh genuine v16 (or other version) with two level-only characters (exp 0 is on every curve).
static std::string MakeV(const std::string& tag, int version, bool seed = true)
{
    const std::string p = NewPath(tag);
    {
        deploy::LockStatus st;
        std::string e;
        auto x = deploy::FileDeployLock::Acquire(p, deploy::LockMode::Exclusive, st, e);
        std::unique_ptr<Database> db;
        OfflineStatus s = x ? offline::InitFresh(p, *x, version, DbIdentity::Exact(kId), "party17_upgrade_cli_tests", db)
                            : OfflineStatus::Io;
        if (s != OfflineStatus::Ok) std::printf("  InitFresh %s v%d failed: %s %s\n", tag.c_str(), version, offline::ToString(s), e.c_str());
    }
    if (seed) {
        Raw r(p);
        const std::string err = r.Exec(
            "BEGIN; INSERT INTO accounts(id, username, password_hash) VALUES (1, 'acct1', 'x');"
            "INSERT INTO characters(account_id, name, class_id, level) VALUES (1, 'c1', 0, 1), (1, 'c2', 0, 7);"
            "COMMIT;");
        if (!err.empty()) std::printf("  seed %s failed: %s\n", tag.c_str(), err.c_str());
    }
    return p;
}

struct Run { int code; std::string out; };
static Run Cli(const std::vector<std::string>& args)
{
    std::ostringstream o, e;
    const int c = cli::RunParty17UpgradeCli(args, o, e);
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

static void TestSuccessAndAlready()
{
    const std::string p = MakeV("ok", 16);
    const std::string before = Bytes(p), bak = p + ".bak";
    Run r = Cli(Up(p, bak));
    Seen(r.code);
    Check(r.code == cli::kExitOk && Has(r, "RESULT OK (exit 0)") && Has(r, "backup verified"), "S-upgrade-exit-0", r.out);
    Check(Version(p) == "17", "S-db-is-17", Version(p));
    Check(Exists(bak) && Bytes(bak) == before && Has(r, "sha256 " + Sha(bak)), "S-backup-is-exact-v16-and-digest-printed");
    { Raw x(p); Check(x.Text("SELECT backup_sha256 FROM mmo_party17") == Sha(bak), "S-marker-holds-backup-digest", x.Text("SELECT backup_sha256 FROM mmo_party17")); }
    // Rerun -> 10, nothing written (fresh backup path must not be created).
    const std::string snap = Snapshot(p), ls = Listing();
    Run again = Cli(Up(p, p + ".bak2"));
    Seen(again.code);
    Check(again.code == cli::kExitAlreadyMigrated && Has(again, "already at schema 17"), "S-rerun-exit-10", again.out);
    Check(Snapshot(p) == snap && Listing() == ls, "S-rerun-writes-nothing");
    Run dry = Cli({"--backend", "sqlite", "--db", p, "--dry-run"});
    Check(dry.code == cli::kExitAlreadyMigrated && Snapshot(p) == snap, "S-dry-run-on-17-exit-10", dry.out);
    // A v16 file relabelled 17 (tag only) is NOT already migrated.
    const std::string t = MakeV("tag17", 16);
    { Raw x(t); x.Exec("PRAGMA user_version = 17"); }
    const std::string st = Snapshot(t);
    Run tag = Cli(Up(t, t + ".bak"));
    Seen(tag.code);
    Check(tag.code == cli::kExitNotChanged && Has(tag, "NOT a genuine v17") && Snapshot(t) == st && !Exists(t + ".bak"),
          "S-tag-only-17-exit-50-unchanged", tag.out);
}

static void TestRefusedInFlight()
{
    const std::string p = MakeV("lease", 16);
    { Raw r(p); Check(r.Exec("INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms)"
                             " VALUES (1, 1, 1, 1, CAST(unixepoch('subsec') * 1000 AS INTEGER) + 600000)").empty(), "R-lease-seed"); }
    const std::string snap = Snapshot(p), ls = Listing();
    Run r = Cli(Up(p, p + ".bak"));
    Seen(r.code);
    Check(r.code == cli::kExitRefusedInFlight && Has(r, "active leases=1, transfer tickets in flight=0"), "R-lease-exit-20-counts", r.out);
    Check(Snapshot(p) == snap && Version(p) == "16", "R-lease-db-byte-identical");
    Check(!Exists(p + ".bak") && Listing() == ls, "R-lease-no-backup-written");
    Run d = Cli({"--backend", "sqlite", "--db", p, "--dry-run"});
    Check(d.code == cli::kExitRefusedInFlight && Snapshot(p) == snap && Listing() == ls, "R-lease-dry-run-20", d.out);
    // The library's in-transaction gate alone (pre-check skipped) also maps to 20 with the DB byte-identical.
    cli::testing::SetSkipSqlitePrecheck(true);
    Run g = Cli(Up(p, p + ".gate.bak"));
    cli::testing::SetSkipSqlitePrecheck(false);
    Check(g.code == cli::kExitRefusedInFlight && Has(g, "ActiveLeases") && Sha(p) == snap.substr(0, 64) && Version(p) == "16",
          "R-in-tx-gate-exit-20-db-byte-identical", g.out);
    // Claimed transfer ticket.
    const std::string q = MakeV("ticket", 16);
    { Raw x(q); const std::string err = x.Exec(
          "INSERT INTO transfer_tickets(transfer_id, character_id, account_id, op_id, fingerprint, source_node,"
          " source_boot, source_epoch, dest_world, dest_map, dest_region, result_data_version, ticket_hash,"
          " issued_db_ms, expires_db_ms, state, claim_attempt, finalize_by_db_ms) VALUES (randomblob(16), 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0,"
          " randomblob(32), 1, 2, 1, randomblob(16), 3)");
      Check(err.empty(), "R-ticket-seed (claimed)", err); }
    const std::string sq = Snapshot(q);
    Run t = Cli(Up(q, q + ".bak"));
    Seen(t.code);
    Check(t.code == cli::kExitRefusedInFlight && Has(t, "transfer tickets in flight=1") && Snapshot(q) == sq && !Exists(q + ".bak"),
          "R-ticket-exit-20-unchanged", t.out);
    // Expired lease does not refuse.
    { Raw x(p); x.Exec("UPDATE character_leases SET expires_db_ms = 1"); }
    Run ok = Cli(Up(p, p + ".bak"));
    Check(ok.code == cli::kExitOk && Version(p) == "17", "R-expired-lease-does-not-refuse", ok.out);
}

static void CorruptAt200(const std::string& bak)
{
    std::fstream f(fs::u8path(bak), std::ios::in | std::ios::out | std::ios::binary);
    f.seekg(200);
    char c = 0;
    f.read(&c, 1);
    c = char(c ^ 0x5a);
    f.seekp(200);
    f.write(&c, 1);
}

static void TestBackup()
{
    // Backup verification: a copy altered after the durable write is refused, nothing migrated.
    const std::string p = MakeV("corrupt", 16);
    const std::string snap = Snapshot(p);
    e16::testing::SetAfterBackupCopyHook(CorruptAt200);
    Run r = Cli(Up(p, p + ".bak"));
    e16::testing::SetAfterBackupCopyHook(nullptr);
    Seen(r.code);
    Check(r.code == cli::kExitBackupFailed && Has(r, "NOT byte-identical"), "B-corrupt-copy-exit-4", r.out);
    Check(Snapshot(p) == snap && Version(p) == "16", "B-db-unmigrated-byte-identical");
    const std::string q = MakeV("trunc", 16);
    const std::string sq = Snapshot(q);
    e16::testing::SetAfterBackupCopyHook([](const std::string& bak) { fs::resize_file(fs::u8path(bak), 1024); });
    Run t = Cli(Up(q, q + ".bak"));
    e16::testing::SetAfterBackupCopyHook(nullptr);
    Check(t.code == cli::kExitBackupFailed && Snapshot(q) == sq && Version(q) == "16", "B-truncated-copy-exit-4", t.out);
    // An existing --backup-out is refused (never overwritten) before anything is touched.
    const std::string e = MakeV("exists", 16);
    { std::ofstream f(fs::u8path(e + ".bak"), std::ios::binary); f << "operator file"; }
    const std::string se = Snapshot(e), ls = Listing();
    Run x = Cli(Up(e, e + ".bak"));
    Seen(x.code);
    Check(x.code == cli::kExitUsage && Has(x, "already exists") && Snapshot(e) == se && Listing() == ls &&
          Bytes(e + ".bak") == "operator file" && Version(e) == "16", "B-existing-backup-refused-exit-2", x.out);
}

static void TestDryRun()
{
    const std::string p = MakeV("dry", 16);
    const std::string snap = Snapshot(p), ls = Listing();
    Run r = Cli({"--backend", "sqlite", "--db", p, "--dry-run"});
    Seen(r.code);
    Check(r.code == cli::kExitOk && Has(r, "DRY RUN") && Has(r, "would proceed"), "D-dry-run-ok", r.out);
    Check(Snapshot(p) == snap && Listing() == ls && Version(p) == "16", "D-dry-run-writes-nothing", Listing() + "vs\n" + ls);
    Run b = Cli({"--backend", "sqlite", "--db", p, "--dry-run", "--backup-out", p + ".bak"});
    Check(b.code == cli::kExitUsage && Listing() == ls, "D-dry-run-takes-no-backup-out", b.out);
    const std::string v15 = MakeV("dry15", 15, false);
    const std::string s15 = Snapshot(v15);
    Run w = Cli({"--backend", "sqlite", "--db", v15, "--dry-run"});
    Check(w.code == cli::kExitNotChanged && Snapshot(v15) == s15, "D-dry-run-v15-exit-50", w.out);
}

static void TestUsageAndLock()
{
    const std::string p = MakeV("usage", 16);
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
    {
        deploy::LockStatus st;
        std::string e;
        auto shared = deploy::FileDeployLock::Acquire(p, deploy::LockMode::Shared, st, e);
        Check(shared != nullptr, "L-shared-lock-held", e);
        Run r = Cli(Up(p, p + ".bak"));
        Seen(r.code);
        Check(r.code == cli::kExitLockBusy && Snapshot(p) == snap && !Exists(p + ".bak"), "L-lock-busy-exit-3", r.out);
        Run d = Cli({"--backend", "sqlite", "--db", p, "--dry-run"});
        Check(d.code == cli::kExitLockBusy && Snapshot(p) == snap, "L-dry-run-lock-busy-exit-3", d.out);
        cli::testing::SetSkipSqlitePrecheck(true);  // the library's own exclusive lock also reports busy
        Run g = Cli(Up(p, p + ".bak"));
        cli::testing::SetSkipSqlitePrecheck(false);
        Check(g.code == cli::kExitLockBusy && Snapshot(p) == snap && !Exists(p + ".bak"), "L-library-lock-busy-exit-3", g.out);
    }
    const std::string v15 = MakeV("v15", 15, false);
    const std::string s15 = Snapshot(v15);
    Run w = Cli(Up(v15, v15 + ".bak"));
    Seen(w.code);
    Check(w.code == cli::kExitNotChanged && Snapshot(v15) == s15 && !Exists(v15 + ".bak"), "U-v15-not-changed", w.out);
    Run m = Cli(Up(g_dir + "/missing.db", g_dir + "/missing.bak"));
    Check(m.code == cli::kExitNotChanged && !Exists(g_dir + "/missing.db"), "U-missing-db-exit-50", m.out);
}

static void TestPgEvidenceAndMapping()
{
    const std::string f = g_dir + "/dump.sql";
    { std::ofstream o(fs::u8path(f), std::ios::binary); o << "-- pg_dump stand-in\n"; }
    std::string sha, e;
    Check(e16::Sha256File(f, sha, e), "P-hash-dump", e);
    auto pg = [&](const std::string& digest) {
        return std::vector<std::string>{"--backend", "pg", "--pg-target", "host=127.0.0.1 port=1 dbname=x schema=s", "--pg-schema", "s",
                                        "--pg-backup", f, "--pg-backup-sha256", digest, "--i-have-stopped-all-servers"};
    };
    Run bad = Cli(pg(std::string(64, sha[0] == '0' ? '1' : '0')));
    Check(bad.code == cli::kExitBackupFailed && Has(bad, "SHA-256 mismatch"), "P-digest-mismatch-exit-4", bad.out);
    Run missing = Cli({"--backend", "pg", "--pg-target", "host=127.0.0.1 port=1 dbname=x schema=s", "--pg-schema", "s",
                       "--pg-backup", g_dir + "/nope.sql", "--pg-backup-sha256", sha, "--i-have-stopped-all-servers"});
    Check(missing.code == cli::kExitBackupFailed, "P-missing-dump-exit-4", missing.out);
    using V = cli::PgView;
    auto with = [&](V v) {
        cli::testing::SetPgResultOverride([v] { return v; });
        Run r = Cli(pg(sha));
        cli::testing::SetPgResultOverride(nullptr);
        Seen(r.code);
        return r.code;
    };
    V ok; ok.outcome = V::Committed; ok.ok = true; ok.fromVersion = 16;
    Check(with(ok) == cli::kExitOk, "M-committed-ok-0");
    V poisoned = ok; poisoned.connectionPoisoned = true;
    Check(with(poisoned) == cli::kExitCommittedCleanupFailed, "M-committed-poisoned-30");
    V odd; odd.outcome = V::Committed; odd.ok = false;
    Check(with(odd) == cli::kExitUnknown, "M-committed-inconsistent-40");
    V unk; unk.outcome = V::Unknown;
    Check(with(unk) == cli::kExitUnknown, "M-unknown-40");
    V already; already.fromVersion = 17; already.alreadyVerified = true;
    Check(with(already) == cli::kExitAlreadyMigrated, "M-verified-17-10");
    V tag17 = already; tag17.alreadyVerified = false;
    Check(with(tag17) == cli::kExitNotChanged, "M-unverified-17-50");
    V pois17 = already; pois17.connectionPoisoned = true;
    Check(with(pois17) == cli::kExitNotChanged, "M-verified-but-poisoned-17-50");
    V flight; flight.fromVersion = 16; flight.refusedInFlight = true;
    Check(with(flight) == cli::kExitRefusedInFlight, "M-in-flight-20");
    V other; other.fromVersion = 15;
    Check(with(other) == cli::kExitNotChanged, "M-other-50");
}

static int MainSqlite(const std::string& base)
{
    g_dir = base + "/p17_cli_" + std::to_string(MMO_GETPID());
    fs::create_directories(fs::u8path(g_dir));
    TestSuccessAndAlready();
    TestRefusedInFlight();
    TestBackup();
    TestDryRun();
    TestUsageAndLock();
    TestPgEvidenceAndMapping();
    std::string seen;
    for (int c : g_codes) seen += std::to_string(c) + " ";
    Check(g_codes.size() == 9, "X-observed-all-9-distinct-codes", seen);
    std::printf("SUMMARY: %d passed, %d failed\n", g_pass, g_fail);
    if (g_fail == 0) { std::error_code ec; fs::remove_all(fs::u8path(g_dir), ec); }
    return g_fail == 0 ? 0 : 1;
}

#ifdef MMO_P17_CLI_HAVE_PG
static std::string Kv(const std::string& ci, const std::string& key)
{
    std::size_t p = 0;
    while (p < ci.size()) {
        while (p < ci.size() && ci[p] == ' ') ++p;
        std::size_t e = ci.find(' ', p);
        if (e == std::string::npos) e = ci.size();
        const std::string tok = ci.substr(p, e - p);
        if (tok.rfind(key + "=", 0) == 0) return tok.substr(key.size() + 1);
        p = e;
    }
    return "";
}
static std::string Q1(pg::Conn& c, const std::string& q)
{
    auto r = c.Exec(q);
    return (r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0)) ? r.Text(0, 0) : "<null/err>";
}

static int MainPg()
{
    const char* env = std::getenv("MMO_PG_CONNINFO");
    if (!env || !*env) {
        std::printf("NOT TESTED: party17_upgrade_cli PG cases (MMO_PG_CONNINFO not set)\n");
        return 77;
    }
    const std::string base = env;
    std::string e;
    auto admin = pg::Conn::Open(base, e);
    if (!admin) { std::printf("FAIL: cannot connect: %s\n", e.c_str()); return 1; }
    g_dir = (fs::temp_directory_path() / ("p17_cli_pg_" + std::to_string(MMO_GETPID()))).u8string();
    fs::create_directories(fs::u8path(g_dir));
    const std::string dump = g_dir + "/dump.sql";
    { std::ofstream o(fs::u8path(dump), std::ios::binary); o << "-- operator pg_dump stand-in\n"; }
    std::string sha;
    e16::Sha256File(dump, sha, e);
    std::vector<std::string> schemas;
    int seq = 0;
    struct Fx { std::string schema, id, spec; };
    auto fixture = [&](const std::string& tag) {
        Fx f;
        ++seq;
        f.schema = "mmo_test_p17cli_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(seq) + "_" + tag;
        f.id = "p17cli_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(seq);
        schemas.push_back(f.schema);
        admin->Run("CREATE SCHEMA " + f.schema);
        std::string err;
        auto c = pg::Conn::Open(base + " options='-csearch_path=" + f.schema + "'", err);
        if (!c || !store::ApplyPgSchemaUpTo(*c, 15, err)) std::printf("  build v15 failed: %s\n", err.c_str());
        admin->Run("CREATE TABLE " + f.schema + ".mmo_db_identity (k INTEGER PRIMARY KEY CHECK (k = 1), db_instance_id TEXT NOT NULL, created_by TEXT NOT NULL)");
        admin->Exec("INSERT INTO " + f.schema + ".mmo_db_identity VALUES (1, $1, 'p17cli')", {pg::Param::T(f.id)});
        f.spec = "host=" + Kv(base, "host") + " port=" + Kv(base, "port") + " dbname=" + Kv(base, "dbname") + " schema=" + f.schema +
                 " identity=" + f.id + (Kv(base, "user").empty() ? "" : " user=" + Kv(base, "user"));
        PgTarget t;
        deploy::LockStatus ls;
        if (ParsePgTarget(f.spec, t, err)) {
            auto s = DeploymentSession::Acquire(t, deploy::LockMode::Exclusive, ls, err);
            store::PgExp16Report rep;
            if (!s || !store::UpgradePgSchemaExplicit(*s, 16, true, rep, err)) std::printf("  upgrade16 failed: %s\n", err.c_str());
        }
        return f;
    };
    auto args = [&](const Fx& f, const std::string& digest, bool confirm = true) {
        std::vector<std::string> a{"--backend", "pg", "--pg-target", f.spec, "--pg-schema", f.schema, "--pg-backup", dump,
                                   "--pg-backup-sha256", digest};
        if (confirm) a.push_back("--i-have-stopped-all-servers");
        return a;
    };
    auto version = [&](const Fx& f) { return Q1(*admin, "SELECT version FROM " + f.schema + ".mmo_schema_version"); };
    auto snap = [&](const Fx& f) {
        return Q1(*admin, "SELECT string_agg(table_name || ':' || column_name || ':' || data_type, ',' ORDER BY table_name, column_name)"
                          " FROM information_schema.columns WHERE table_schema = '" + f.schema + "'") + "#" + version(f) + "#" +
               Q1(*admin, "SELECT coalesce(md5(string_agg(t::text, ';' ORDER BY t::text)), '-') FROM " + f.schema + ".character_leases t");
    };

    Fx a = fixture("main");
    Check(version(a) == "16", "PG-fixture-v16", version(a));
    Run u = Cli(args(a, sha, false));
    Check(u.code == cli::kExitUsage && version(a) == "16", "PG-unconfirmed-exit-2", u.out);
    Run b = Cli(args(a, std::string(64, sha[0] == '0' ? '1' : '0')));
    Check(b.code == cli::kExitBackupFailed && version(a) == "16", "PG-digest-mismatch-exit-4", b.out);
    {
        PgTarget t;
        deploy::LockStatus ls;
        ParsePgTarget(a.spec, t, e);
        auto shared = DeploymentSession::Acquire(t, deploy::LockMode::Shared, ls, e);
        Check(shared != nullptr, "PG-shared-session-held", e);
        Run l = Cli(args(a, sha));
        Check(l.code == cli::kExitLockBusy && version(a) == "16", "PG-lock-busy-exit-3", l.out);
    }
    Run ok = Cli(args(a, sha));
    Check(ok.code == cli::kExitOk && version(a) == "17", "PG-upgrade-exit-0", ok.out);
    const std::string s17 = snap(a);
    Run again = Cli(args(a, sha));
    Check(again.code == cli::kExitAlreadyMigrated && snap(a) == s17, "PG-rerun-exit-10-unchanged", again.out);

    Fx q = fixture("lease");
    admin->Run("INSERT INTO " + q.schema + ".accounts(username, password_hash) VALUES ('a1', 'x')");
    admin->Run("INSERT INTO " + q.schema + ".characters(account_id, name, class_id, level) SELECT id, 'c1', 0, 1 FROM " + q.schema + ".accounts");
    const bool leased = admin->Run("INSERT INTO " + q.schema + ".character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms)"
                                   " SELECT id, 100, 1, 1, (extract(epoch from clock_timestamp()) * 1000)::bigint + 600000 FROM " +
                                   q.schema + ".characters");
    Check(leased, "PG-lease-seed");
    const std::string sq = snap(q);
    Run r = Cli(args(q, sha));
    Check(r.code == cli::kExitRefusedInFlight && snap(q) == sq && version(q) == "16", "PG-active-lease-exit-20-unchanged", r.out);
    admin->Run("UPDATE " + q.schema + ".character_leases SET expires_db_ms = 1");
    Run r2 = Cli(args(q, sha));
    Check(r2.code == cli::kExitOk && version(q) == "17", "PG-expired-lease-exit-0", r2.out);

    Fx t = fixture("tag17");
    admin->Run("UPDATE " + t.schema + ".mmo_schema_version SET version = 17");
    const std::string st = snap(t);
    Run tg = Cli(args(t, sha));
    Check(tg.code == cli::kExitNotChanged && snap(t) == st, "PG-tag-only-17-exit-50", tg.out);

    int dropped = 0;
    for (const auto& s : schemas)
        if (admin->Run("DROP SCHEMA IF EXISTS " + s + " CASCADE")) ++dropped;
    Check(dropped == int(schemas.size()), "PG-cleanup-own-schemas-dropped");
    { std::error_code ec; fs::remove_all(fs::u8path(g_dir), ec); }
    std::printf("SUMMARY: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
#endif

int main(int argc, char** argv)
{
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "sqlite") return MainSqlite(argc > 2 ? argv[2] : ".");
    if (mode == "pg") {
#ifdef MMO_P17_CLI_HAVE_PG
        return MainPg();
#else
        std::printf("NOT TESTED: built without PostgreSQL\n");
        return 77;
#endif
    }
    std::printf("usage: party17_upgrade_cli_tests sqlite <work dir> | pg\n");
    return 2;
}
