// Schema16 step F: offline operator CLI (see Exp16UpgradeCli.h).
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "Exp16UpgradeCli.h"
#include "Sha256Stream.h"

#include "CappedOpen.h"
#include "Crypto.h"
#include "DeployLock.h"
#include "Exp16Migration.h"
#include "Persistence.h"
#include "sqlite3.h"
#ifdef MMO_EXP16_CLI_HAVE_PG
#include "PgCappedOpen.h"
#include "PgExp16Upgrade.h"
#endif

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <ostream>
#include <sstream>
#include <vector>

// Mutation controls (tests must FAIL when built with one of these; never set in production):
//   1 = backup byte comparison skipped     2 = AlreadyMigrated reported as Ok
//   3 = confirmation flag not required     4 = CommittedCleanupFailed reported as NotChanged
//   5 = in-flight refusal reported as NotChanged   6 = dry run performs the real migration
//   7 = PG Committed-but-inconsistent report mapped to 50 (not 40)   8 = streamed hash drops the final partial chunk
//   9 = PG v16 tag mapped to 10 without the verified contract   10 = SQLite v16 contract check skipped (real + dry run)
//  14 = real run skips the pre-backup v16 verdict (checkpoint + backup happen)   15 = PG verified-but-poisoned -> 10
//  (11-13, 16: persistence-side mutants in CappedOpen.cpp, same MMO_EXP16_CLI_MUTANT knob)
#ifndef MMO_EXP16_CLI_MUTANT
#define MMO_EXP16_CLI_MUTANT 0
#endif

namespace fs = std::filesystem;

namespace mmo::tools::exp16cli {

using persist::Database;
using persist::offline::OfflineStatus;
namespace offline = persist::offline;

namespace {
std::function<void(const std::string&)> g_afterCopyHook;
std::function<PgResultView()> g_pgOverride;

const char* kMigratedBy = "mmo_exp16_upgrade";
const char* kConfirmFlag = "--i-have-stopped-all-servers";

// Streaming file primitives: every loop below holds ONE kFileChunkBytes buffer (two for the compare), never a file.
bool ReadChunk(std::ifstream& in, std::vector<char>& buf, std::size_t& got, const std::string& path, std::string& error)
{
    in.read(buf.data(), std::streamsize(buf.size()));
    got = std::size_t(in.gcount());
    if (in.bad()) { error = "read error on " + path; return false; }
    return true;
}

// SHA-256 + size of a file, read in chunks.
bool HashFile(const std::string& path, std::string& hexOut, std::uint64_t& sizeOut, std::string& error)
{
    std::ifstream in(fs::u8path(path), std::ios::binary);
    if (!in) { error = "cannot open " + path + " for reading"; return false; }
    std::vector<char> buf(kFileChunkBytes);
    Sha256Stream sha;
    std::uint64_t total = 0;
    for (;;) {
        std::size_t got = 0;
        if (!ReadChunk(in, buf, got, path, error)) return false;
        if (got == 0) break;
#if MMO_EXP16_CLI_MUTANT == 8
        if (got < buf.size()) break;  // mutant: the final partial chunk is never hashed
#endif
        sha.Update(buf.data(), got);
        total += got;
        if (got < buf.size()) break;
    }
    hexOut = sha.FinalHex();
    sizeOut = total;
    return true;
}

// True if both files have identical bytes (chunked compare, stops at the first difference).
bool SameBytes(const std::string& a, const std::string& b, bool& same, std::string& error)
{
    std::ifstream ia(fs::u8path(a), std::ios::binary), ib(fs::u8path(b), std::ios::binary);
    if (!ia) { error = "cannot open " + a + " for reading"; return false; }
    if (!ib) { error = "cannot open " + b + " for reading"; return false; }
    std::vector<char> ba(kFileChunkBytes), bb(kFileChunkBytes);
    for (;;) {
        std::size_t ga = 0, gb = 0;
        if (!ReadChunk(ia, ba, ga, a, error) || !ReadChunk(ib, bb, gb, b, error)) return false;
        if (ga != gb || std::memcmp(ba.data(), bb.data(), ga) != 0) { same = false; return true; }
        if (ga < ba.size()) { same = true; return true; }
    }
}

// Copy src to dst: create-new (never overwrite), chunked read -> hash -> write, then flush to stable storage
// (+ the directory entry on POSIX). hexOut/sizeOut describe exactly the bytes written.
bool CopyNewDurable(const std::string& src, const std::string& dst, std::string& hexOut, std::uint64_t& sizeOut,
                    std::string& error)
{
    std::ifstream in(fs::u8path(src), std::ios::binary);
    if (!in) { error = "cannot open " + src + " for reading"; return false; }
#ifdef _WIN32
    const std::wstring w = fs::u8path(dst).wstring();
    HANDLE h = CreateFileW(w.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { error = "cannot create backup (exists or no access): " + dst; return false; }
    auto writeAll = [h](const char* p, std::size_t n) {
        while (n > 0) {
            const DWORD chunk = DWORD(std::min<std::size_t>(n, kFileChunkBytes));
            DWORD wrote = 0;
            if (!WriteFile(h, p, chunk, &wrote, nullptr) || wrote != chunk) return false;
            p += wrote;
            n -= wrote;
        }
        return true;
    };
#else
    const int fd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) { error = "cannot create backup (exists or no access): " + dst; return false; }
    auto writeAll = [fd](const char* p, std::size_t n) {
        while (n > 0) {
            const ssize_t k = ::write(fd, p, n);
            if (k <= 0) return false;
            p += k;
            n -= std::size_t(k);
        }
        return true;
    };
#endif
    std::vector<char> buf(kFileChunkBytes);
    Sha256Stream sha;
    std::uint64_t total = 0;
    bool ok = true;
    std::string re;
    for (;;) {
        std::size_t got = 0;
        if (!ReadChunk(in, buf, got, src, re)) { ok = false; break; }
        if (got == 0) break;
        sha.Update(buf.data(), got);
        if (!writeAll(buf.data(), got)) { ok = false; break; }
        total += got;
        if (got < buf.size()) break;
    }
#ifdef _WIN32
    ok = ok && FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok) { error = re.empty() ? "write/flush of the backup failed: " + dst : re; return false; }
#else
    ok = ok && ::fsync(fd) == 0;
    ok = (::close(fd) == 0) && ok;
    if (ok) {  // make the directory entry durable too
        const std::string dir = fs::path(dst).parent_path().empty() ? "." : fs::path(dst).parent_path().string();
        const int dfd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
        ok = dfd >= 0 && ::fsync(dfd) == 0;
        if (dfd >= 0) ::close(dfd);
    }
    if (!ok) { error = re.empty() ? "write/fsync of the backup failed: " + dst : re; return false; }
#endif
    hexOut = sha.FinalHex();
    sizeOut = total;
    return true;
}

bool FileExists(const std::string& p) { std::error_code ec; return fs::exists(fs::u8path(p), ec); }
std::uintmax_t FileSizeOr0(const std::string& p) { std::error_code ec; auto s = fs::file_size(fs::u8path(p), ec); return ec ? 0 : s; }

struct Args {
    std::map<std::string, std::string> kv;
    bool confirm = false, dryRun = false, help = false, invalidateClaims = false;
};
const char* kInvalidateFlag = "--invalidate-expired-claims";

bool Parse(const std::vector<std::string>& a, Args& out, std::string& error)
{
    static const char* kValued[] = {"--backend", "--db", "--backup-out", "--pg-target", "--pg-schema", "--pg-backup",
                                    "--pg-backup-sha256"};
    for (std::size_t i = 0; i < a.size(); ++i) {
        const std::string& s = a[i];
        if (s == kConfirmFlag) { if (out.confirm) { error = "duplicate " + s; return false; } out.confirm = true; continue; }
        if (s == "--dry-run") { if (out.dryRun) { error = "duplicate " + s; return false; } out.dryRun = true; continue; }
        if (s == kInvalidateFlag) {
            if (out.invalidateClaims) { error = "duplicate " + s; return false; }
            out.invalidateClaims = true;
            continue;
        }
        if (s == "--help" || s == "-h") { out.help = true; continue; }
        bool valued = false;
        for (const char* k : kValued) valued = valued || s == k;
        if (!valued) { error = "unknown argument: " + s; return false; }
        if (i + 1 >= a.size() || a[i + 1].empty()) { error = "missing value for " + s; return false; }
        if (out.kv.count(s)) { error = "duplicate " + s; return false; }
        out.kv[s] = a[++i];
    }
    return true;
}

void Usage(std::ostream& o)
{
    o << "usage:\n"
         "  mmo_exp16_upgrade --backend sqlite --db <path> --backup-out <new file> " << kConfirmFlag << "\n"
         "  mmo_exp16_upgrade --backend sqlite --db <path> --dry-run\n"
         "  mmo_exp16_upgrade --backend pg --pg-target \"host=.. port=.. dbname=.. schema=.. [user=..] [identity=..]\"\n"
         "                    --pg-schema <schema> --pg-backup <pg_dump file> --pg-backup-sha256 <hex> " << kConfirmFlag << "\n"
         "exit codes: 0 ok, 2 usage, 3 lock busy, 4 backup failed (nothing migrated), 10 already migrated,\n"
         "            20 refused (leases/tickets in flight), 30 COMMITTED but connection unusable, 40 outcome unknown,\n"
         "            50 not changed (rolled back / refused / failed)\n"
         "Restoring the pre-upgrade backup later loses ALL progress made after it (characters, items, trades).\n"
         "--invalidate-expired-claims (optional, every mode): ALSO invalidate (state 1 -> 3, ended = DB now) claimed transfer\n"
         "  tickets whose ticket TTL AND finalize_by have passed and whose matching claim lease is expired or released, in\n"
         "  the SAME transaction as the migration, after the verified backup. Any live lease, live issued ticket or\n"
         "  claimed ticket inside a deadline -> 20; missing/mismatching claim lease, fence or metadata -> 50. Without the\n"
         "  flag every claimed ticket refuses (20). Characters, items, leases and party rows are never changed by it.\n";
}

int Done(std::ostream& o, int code, const std::string& msg)
{
    o << "RESULT " << ExitName(code) << " (exit " << code << "): " << msg << "\n";
    return code;
}

// Counts with the same DB-clock predicates as MigrateV15ToV16 step (0). -1 on error.
void CountInFlight(sqlite3* h, long long& leases, long long& tickets)
{
    auto one = [h](const char* sql) -> long long {
        sqlite3_stmt* s = nullptr;
        long long v = -1;
        if (sqlite3_prepare_v2(h, sql, -1, &s, nullptr) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW) v = sqlite3_column_int64(s, 0);
        sqlite3_finalize(s);
        return v;
    };
    leases = one("SELECT count(*) FROM character_leases WHERE expires_db_ms > CAST(unixepoch('subsec') * 1000 AS INTEGER)");
    tickets = one("SELECT count(*) FROM transfer_tickets WHERE state = 1"
                  " OR (state = 0 AND expires_db_ms > CAST(unixepoch('subsec') * 1000 AS INTEGER))");
}

std::string Counts(long long l, long long t)
{
    return "active leases=" + std::to_string(l) + ", transfer tickets in flight=" + std::to_string(t);
}

int MapOffline(std::ostream& o, OfflineStatus s, const offline::Exp16UpgradeReport& rep, long long leases, long long tickets)
{
    const std::string st = offline::ToString(s);
    (void)leases;  // unused only in mutation-control build 5
    (void)tickets;
    switch (s) {
    case OfflineStatus::Ok:
    {
        std::string inv;
        for (const auto& id : rep.invalidatedClaims) inv += (inv.empty() ? "" : ",") + id;
        return Done(o, kExitOk, "upgraded to schema 16: " + std::to_string(rep.rows) + " character(s), " +
                                    std::to_string(rep.changed) + " exp value(s) rescaled, every data_version bumped" +
                                    (rep.invalidatedClaims.empty() ? std::string()
                                                                   : "; expired claimed ticket(s) invalidated in the same transaction: " +
                                                                         std::to_string(rep.invalidatedClaims.size()) + " [" + inv + "]"));
    }
    case OfflineStatus::AlreadyMigrated:
#if MMO_EXP16_CLI_MUTANT == 2
        return Done(o, kExitOk, "already");
#else
        return Done(o, kExitAlreadyMigrated, "already at schema 16 with its profile; nothing changed");
#endif
    case OfflineStatus::CommittedCleanupFailed:
#if MMO_EXP16_CLI_MUTANT == 4
        return Done(o, kExitNotChanged, rep.detail);
#else
        return Done(o, kExitCommittedCleanupFailed,
                    "upgrade COMMITTED, connection unusable (the file IS at schema 16; do not re-run blindly; "
                    "reopen normally): " + rep.detail);
#endif
    case OfflineStatus::ClaimIntegrity:
        return Done(o, kExitNotChanged, "refused, nothing changed (rolled back): claimed-ticket integrity problem, not guessed: " + rep.detail);
    case OfflineStatus::Exp16Refused:
#if MMO_EXP16_CLI_MUTANT != 5
        if (leases > 0 || tickets > 0)
            return Done(o, kExitRefusedInFlight, "refused, nothing changed: " + Counts(leases, tickets) + " (" + rep.detail + ")");
#endif
        return Done(o, kExitNotChanged, "refused, nothing changed (rolled back): " + rep.detail);
    default:
        return Done(o, kExitNotChanged, "failed, nothing changed (rolled back): " + st + (rep.detail.empty() ? "" : ": " + rep.detail));
    }
}

// Exit 10 only for a GENUINE v16: offline::VerifyExp16 (approved profile row + canonical v16 contract + every character
// on curve 16), read-only on the held handle under the exclusive deployment lock, in one transaction whose ROLLBACK and
// return to autocommit are verified. The SAME VerifyExp16InTx guards MigrateV15ToV16's version-16 branch (direct API).
int V16Verdict(Database& h, const std::string& db, const deploy::FileDeployLock& lock, std::ostream& o)
{
#if MMO_EXP16_CLI_MUTANT == 10
    (void)h; (void)db; (void)lock;
    const OfflineStatus s = OfflineStatus::Ok;
#else
    const OfflineStatus s = offline::VerifyExp16(h, db, lock);
#endif
    if (s != OfflineStatus::Ok)
        return Done(o, kExitNotChanged, std::string("schema 16 tag but NOT a genuine v16 (validation refused: ") +
                                            offline::ToString(s) + "); refused, nothing changed");
#if MMO_EXP16_CLI_MUTANT == 2
    return Done(o, kExitOk, "already");
#else
    return Done(o, kExitAlreadyMigrated, "already at schema 16 with its approved profile and contract (verified); nothing changed");
#endif
}

std::unique_ptr<deploy::FileDeployLock> LockExclusive(const std::string& p, std::ostream& o, int& code)
{
    deploy::LockStatus ls;
    std::string e;
    auto l = deploy::FileDeployLock::Acquire(p, deploy::LockMode::Exclusive, ls, e);
    if (!l) {
        code = Done(o, ls == deploy::LockStatus::Busy ? kExitLockBusy : kExitNotChanged,
                    std::string("exclusive deployment lock not acquired for ") + p + ": " + deploy::ToString(ls) + " " + e);
    }
    return l;
}

// ---------------------------------------------------------------- SQLite dry run
// R-28: read-only claim policy listing on the held handle. Returns -1 to continue (Eligible or Clean), else an exit
// code (20 Blocked / 50 Integrity / 50 Io). Prints the eligible ids and every blocker either way.
int ClaimVerdict(Database& h, const std::string& db, const deploy::FileDeployLock& lock, std::ostream& o, bool dryRun,
                 std::vector<std::string>* claimed = nullptr)
{
    persist::claims::Input in;
    persist::claims::Plan plan;
    const OfflineStatus s = offline::InspectExpiredClaims(h, db, lock, in, plan);
    if (s != OfflineStatus::Ok) return Done(o, kExitNotChanged, std::string("claimed-ticket inspection failed: ") + offline::ToString(s));
    o << "  expired-claim policy: " << plan.Summary(in) << "\n";
    const std::vector<std::string> ids = persist::claims::ClaimedIds(in);
    if (claimed) *claimed = ids;
    if (plan.verdict == persist::claims::Verdict::Integrity || plan.verdict == persist::claims::Verdict::Blocked)
        o << persist::claims::TicketIdLine("not-invalidated", ids);
    else if (dryRun)
        o << persist::claims::TicketIdLine("would-invalidate", ids);
    switch (plan.verdict) {
    case persist::claims::Verdict::Integrity:
        return Done(o, kExitNotChanged, std::string(dryRun ? "the upgrade would be refused (claimed-ticket integrity, not guessed)"
                                                           : "refused before backup, nothing changed (claimed-ticket integrity, not guessed)"));
    case persist::claims::Verdict::Blocked:
        return Done(o, kExitRefusedInFlight, std::string(dryRun ? "the upgrade would be refused now" : "refused before backup, nothing changed") +
                                                 " (" + std::to_string(plan.blockers.size()) + " blocker(s) listed above)");
    default: return -1;
    }
}

int SqliteDryRun(const std::string& db, std::ostream& o, bool invalidateClaims)
{
    if (!FileExists(db)) return Done(o, kExitNotChanged, "database does not exist: " + db);
    if (FileSizeOr0(db + "-wal") > 0 || FileExists(db + "-journal"))
        return Done(o, kExitNotChanged, "a -wal/-journal sidecar is present; a read-only dry run cannot read it. "
                                        "Run the real upgrade (it checkpoints first) or open the DB cleanly once.");
    int code = 0;
    auto lock = LockExclusive(db, o, code);
    if (!lock) return code;
#if MMO_EXP16_CLI_MUTANT == 6
    std::unique_ptr<Database> h;
    offline::OpenOffline(db, *lock, h);
    if (h) offline::MigrateV15ToV16(*h, db, *lock, kMigratedBy, std::string(64, '0'));
    return Done(o, kExitOk, "mutant");
#else
    std::unique_ptr<Database> h;
    OfflineStatus s = offline::OpenOfflineReadOnlyImmutable(db, *lock, h);
    if (s != OfflineStatus::Ok) return Done(o, kExitNotChanged, std::string("read-only open failed: ") + offline::ToString(s));
    offline::DbState state;
    s = offline::ReadState(*h, db, *lock, state);
    if (s != OfflineStatus::Ok) return Done(o, kExitNotChanged, std::string("read state failed: ") + offline::ToString(s));
    o << "DRY RUN (nothing is written) " << db << ": schema " << state.version
      << (state.identityRow ? ", identity " + state.identity : ", no identity row") << "\n";
    if (state.version == 16) return V16Verdict(*h, db, *lock, o);
    if (state.version != 15) return Done(o, kExitNotChanged, "schema " + std::to_string(state.version) + " is not 15");
    long long leases = -1, tickets = -1;
    CountInFlight(h->Handle(), leases, tickets);
    o << "  " << Counts(leases, tickets) << "\n";
    std::vector<offline::exp16::ScannedRow> rows;
    {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(h->Handle(),
                               "SELECT id, level, exp, data_version, typeof(id) = 'integer' AND typeof(level) = 'integer'"
                               " AND typeof(exp) = 'integer' AND typeof(data_version) = 'integer' FROM characters ORDER BY id",
                               -1, &st, nullptr) != SQLITE_OK) {
            sqlite3_finalize(st);
            return Done(o, kExitNotChanged, "character scan failed");
        }
        int rc;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW)
            rows.push_back(offline::exp16::ScannedRow{sqlite3_column_int64(st, 0), sqlite3_column_int64(st, 1),
                                                      sqlite3_column_int64(st, 2), sqlite3_column_int64(st, 3),
                                                      sqlite3_column_int(st, 4) == 1});
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) return Done(o, kExitNotChanged, "character scan failed");
    }
    const auto plan = offline::exp16::PlanUpgrade(rows, Exp16Migration::BuildOldCurve(), Exp16Migration::BuildNewCurve());
    if (!plan.ok) {
        persist::claims::Input in;
        persist::claims::Plan cplan;
        if (invalidateClaims && offline::InspectExpiredClaims(*h, db, *lock, in, cplan) == OfflineStatus::Ok)
            o << persist::claims::TicketIdLine("not-invalidated", persist::claims::ClaimedIds(in));
        return Done(o, kExitNotChanged, "the upgrade would be refused: " + plan.detail);
    }
    std::size_t atFull = 0;
    for (const auto& p : plan.plans) atFull += p.atFull ? 1 : 0;
    o << "  plan: " << rows.size() << " character(s), " << plan.changed << " exp value(s) rescaled, " << atFull
      << " at 100% progress (level kept), every data_version + 1\n";
    if (leases != 0 || tickets != 0) {
        if (!invalidateClaims || leases < 0 || tickets < 0) {
            persist::claims::Input in;  // listing only (same policy as the opt-in); the verdict stays 20 without the flag
            persist::claims::Plan cplan;
            if (offline::InspectExpiredClaims(*h, db, *lock, in, cplan) == OfflineStatus::Ok) {
                o << "  expired-claim policy (NOT enabled; " << kInvalidateFlag << " not given): " << cplan.Summary(in) << "\n";
                if (invalidateClaims) o << persist::claims::TicketIdLine("not-invalidated", persist::claims::ClaimedIds(in));
            }
            return Done(o, kExitRefusedInFlight, "the upgrade would be refused now: " + Counts(leases, tickets));
        }
        const int c = ClaimVerdict(*h, db, *lock, o, true);
        if (c >= 0) return c;
        return Done(o, kExitOk, "dry run: the upgrade would proceed AND invalidate the eligible claimed ticket(s) listed above "
                                "in the same transaction (NOT EXECUTED, nothing written)");
    }
    if (invalidateClaims) o << persist::claims::TicketIdLine("would-invalidate", {});
    return Done(o, kExitOk, "dry run: the upgrade would proceed (nothing written)");
#endif
}

// Shared implementation; existing Exp16 mutation controls and backup-copy seam intentionally stay here.
bool VerifiedSqliteBackupImpl(const std::string& db, const std::string& backup, const offline::DbState& state,
                              SqliteBackupEvidence& evidence, std::string& error, std::ostream* diagnostics = nullptr)
{
    evidence = SqliteBackupEvidence{};
    error.clear();
    std::string e, h0, h1, hb;
    std::uint64_t n0 = 0, n1 = 0, nb = 0;
    bool same = false;
    try {
        if (!CopyNewDurable(db, backup, h0, n0, e)) { error = e; return false; }
        if (g_afterCopyHook) g_afterCopyHook(backup);
        if (!HashFile(db, h1, n1, e) || !HashFile(backup, hb, nb, e) || !SameBytes(db, backup, same, e))
            { error = e; return false; }
    } catch (const persist::crypto::CryptoError& x) {
        { error = std::string("SHA-256 backend failed: ") + x.what(); return false; }
    }
#if MMO_EXP16_CLI_MUTANT != 1
    if (h0 != h1 || n0 != n1)
        { error = "database changed while backing up (" + h0 + " -> " + h1 + "); nothing migrated"; return false; }
    if (hb != h1 || nb != n1 || !same)
        { error = "backup is NOT byte-identical (db " + h1 + ", backup " + hb + "); nothing migrated"; return false; }
#else
    (void)same;
    (void)state;  // mutant 1: the backup reopen check below is skipped too
#endif
    // 2b. The backup must open read-only at the same schema + identity.
    {
        // The backup's own lock file is created here and removed again below (only if it did not exist before).
        std::string bakLockPath, le;
        if (deploy::CanonicalLockPath(backup, bakLockPath, le) != deploy::LockStatus::Acquired)
            { error = "backup lock path: " + le; return false; }
        const bool lockPreExisted = FileExists(bakLockPath);
        struct RemoveLock {
            std::string p; bool keep;
            ~RemoveLock() { if (!keep) { std::error_code ec; fs::remove(fs::u8path(p), ec); } }
        } removeLock{bakLockPath, lockPreExisted};  // declared before the lock: runs after it is released
        int c2 = 0;
        std::ostringstream ignored;
        auto bl = LockExclusive(backup, diagnostics ? *diagnostics : ignored, c2);
        if (!bl) { error = "cannot lock the backup for verification"; return false; }
        std::unique_ptr<Database> bh;
        offline::DbState bs;
        OfflineStatus s = offline::OpenOfflineReadOnlyImmutable(backup, *bl, bh);
        if (s == OfflineStatus::Ok) s = offline::ReadState(*bh, backup, *bl, bs);
#if MMO_EXP16_CLI_MUTANT != 1
        if (s != OfflineStatus::Ok || bs.version != state.version || bs.identityRow != state.identityRow || bs.identity != state.identity)
            { error = std::string("backup does not open as the same database: ") + offline::ToString(s); return false; }
#endif
    }
    evidence.sha256 = h1;
    evidence.bytes = n1;
    return true;
}

// ---------------------------------------------------------------- SQLite upgrade
int SqliteUpgrade(const std::string& db, const std::string& backup, std::ostream& o, bool invalidateClaims)
{
    if (!FileExists(db)) return Done(o, kExitNotChanged, "database does not exist: " + db);
    if (FileExists(backup)) return Done(o, kExitUsage, "--backup-out already exists (never overwritten): " + backup);
    {
        std::error_code e1, e2;
        const auto a = fs::weakly_canonical(fs::u8path(db), e1), b = fs::weakly_canonical(fs::u8path(backup), e2);
        if (e1 || e2 || a == b) return Done(o, kExitUsage, "--backup-out must be a different, resolvable path");
    }
    int code = 0;
    auto lock = LockExclusive(db, o, code);
    if (!lock) return code;

    // 1. Open offline, read the state, pre-check in-flight work, checkpoint, CLOSE.
    offline::DbState state;
    std::vector<std::string> claimed;  // R-28: claimed ids seen by the pre-check (stable under the exclusive lock)
    bool claimsScanned = false;
    // A non-committed exit after the pre-check names exactly the tickets that stay claimed.
    auto unchanged = [&](int exitCode, const std::string& msg) {
        if (claimsScanned) o << persist::claims::TicketIdLine("not-invalidated", claimed);
        return Done(o, exitCode, msg);
    };
    {
        std::unique_ptr<Database> h;
        OfflineStatus s = offline::OpenOffline(db, *lock, h);
        if (s != OfflineStatus::Ok) return Done(o, kExitNotChanged, std::string("offline open failed: ") + offline::ToString(s));
        s = offline::ReadState(*h, db, *lock, state);
        if (s != OfflineStatus::Ok) return Done(o, kExitNotChanged, std::string("read state failed: ") + offline::ToString(s));
        if (state.version != 15 && state.version != 16)
            return Done(o, kExitNotChanged, "schema " + std::to_string(state.version) + " is not 15; nothing changed");
#if MMO_EXP16_CLI_MUTANT != 14
        // Version 16: decide 10 / 50 here, BEFORE checkpoint or backup, so neither the DB nor its directory changes.
        if (state.version == 16) return V16Verdict(*h, db, *lock, o);
#endif
        if (state.version == 15) {
            long long l = -1, t = -1;
            CountInFlight(h->Handle(), l, t);
            if (l < 0 || t < 0) return Done(o, kExitNotChanged, "could not count leases / tickets");
#if MMO_EXP16_CLI_MUTANT != 5
            if ((l > 0 || t > 0) && !invalidateClaims)
                return Done(o, kExitRefusedInFlight, "refused before backup, nothing changed: " + Counts(l, t));
#endif
            if ((l > 0 || t > 0) && invalidateClaims) {
                o << "  " << Counts(l, t) << "\n";
                const int c = ClaimVerdict(*h, db, *lock, o, false, &claimed);
                if (c >= 0) return c;  // the final decision is re-made inside the migration transaction
            }
            claimsScanned = invalidateClaims;
        }
        char* err = nullptr;
        if (sqlite3_exec(h->Handle(), "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, &err) != SQLITE_OK) {
            const std::string m = err ? err : "?";
            sqlite3_free(err);
            return unchanged(kExitBackupFailed, "checkpoint before backup failed: " + m);
        }
    }  // closed: the main file is complete and quiescent; the exclusive lock is still held
    if (FileSizeOr0(db + "-wal") > 0 || FileExists(db + "-journal"))
        return unchanged(kExitBackupFailed, "a -wal/-journal sidecar remained after checkpoint+close; not backing up");

    // 2. Same durable backup implementation, shared with explicit identity provisioning.
    SqliteBackupEvidence verified;
    std::string backupError;
    if (!VerifiedSqliteBackupImpl(db, backup, state, verified, backupError, &o)) return unchanged(kExitBackupFailed, backupError);
    const std::string& h1 = verified.sha256;
    o << "backup verified: " << backup << " sha256 " << h1 << " (" << verified.bytes << " bytes)\n";

    // 3. Migrate with the verified digest.
    std::unique_ptr<Database> h;
    OfflineStatus s = offline::OpenOffline(db, *lock, h);
    if (s != OfflineStatus::Ok) return unchanged(kExitNotChanged, std::string("offline reopen failed: ") + offline::ToString(s));
    offline::Exp16UpgradeReport rep;
    persist::claims::ExpiredClaimOptions claimOptions;
    claimOptions.invalidateExpiredClaims = invalidateClaims;
    s = offline::MigrateV15ToV16(*h, db, *lock, kMigratedBy, h1, &rep, claimOptions);
    long long l = 0, t = 0;
    if (s == OfflineStatus::Exp16Refused) CountInFlight(h->Handle(), l, t);
    if (s == OfflineStatus::CommittedCleanupFailed) h.reset();  // discard the handle (header contract)
    // (AlreadyMigrated here is impossible under the held exclusive lock after the version-15 read above; if it happens
    //  MigrateV15ToV16 has itself run the full VerifyExp16InTx before reporting it.)
    if (invalidateClaims && (s == OfflineStatus::Ok || s == OfflineStatus::CommittedCleanupFailed))
        o << persist::claims::TicketIdLine("invalidated", rep.invalidatedClaims);
    else if (claimsScanned && s != OfflineStatus::AlreadyMigrated)
        o << persist::claims::TicketIdLine("not-invalidated", claimed);
    return MapOffline(o, s, rep, l, t);
}

// ---------------------------------------------------------------- PostgreSQL
int PgUpgrade(const Args& a, std::ostream& o)
{
    static const char* need[] = {"--pg-target", "--pg-schema", "--pg-backup", "--pg-backup-sha256"};
    for (const char* k : need)
        if (!a.kv.count(k)) return Done(o, kExitUsage, std::string("missing ") + k);
    for (const char* k : {"--db", "--backup-out"})
        if (a.kv.count(k)) return Done(o, kExitUsage, std::string(k) + " is SQLite only");
    if (a.dryRun) return Done(o, kExitUsage, "--dry-run is SQLite only (NOT implemented for PostgreSQL)");
    std::string e;
#ifdef MMO_EXP16_CLI_HAVE_PG
    persist::PgTarget t;
    if (!persist::ParsePgTarget(a.kv.at("--pg-target"), t, e)) return Done(o, kExitUsage, "bad --pg-target: " + e);
    if (t.schemas.size() != 1 || t.schemas[0] != a.kv.at("--pg-schema"))
        return Done(o, kExitUsage, "--pg-schema must equal the target's single schema");
#endif
    if (!VerifyPgBackupFile(a.kv.at("--pg-backup"), a.kv.at("--pg-backup-sha256"), e))
        return Done(o, kExitBackupFailed, "PG backup evidence refused: " + e);
    o << "PG backup file verified by SHA-256 (its semantic content - a complete, restorable dump of THIS database - "
         "is NOT proven; that is the operator's statement)\n";
    if (g_pgOverride) return MapPgResult(g_pgOverride(), o);  // TEST SEAM: injected result, no server
#ifndef MMO_EXP16_CLI_HAVE_PG
    return Done(o, kExitNotChanged, "this build has no PostgreSQL support");
#else
    deploy::LockStatus ls;
    auto session = persist::DeploymentSession::Acquire(t, deploy::LockMode::Exclusive, ls, e);
    if (!session)
        return Done(o, ls == deploy::LockStatus::Busy ? kExitLockBusy : kExitNotChanged,
                    std::string("exclusive PG deployment lock not acquired: ") + deploy::ToString(ls) + " " + e);
    store::PgExp16Report rep;
    PgResultView v;
    persist::claims::ExpiredClaimOptions claimOptions;
    claimOptions.invalidateExpiredClaims = a.invalidateClaims;
    v.ok = store::UpgradePgSchemaExplicit(*session, 16, true, rep, e, claimOptions);
    v.outcome = rep.outcome == store::PgExp16Outcome::Committed ? PgResultView::Committed
              : rep.outcome == store::PgExp16Outcome::Unknown   ? PgResultView::Unknown
                                                                : PgResultView::NotCommitted;
    switch (rep.why) {
    case store::PgExp16Refusal::None: v.why = PgResultView::None; break;
    case store::PgExp16Refusal::WrongVersion: v.why = PgResultView::WrongVersion; break;
    case store::PgExp16Refusal::ActiveLeases: v.why = PgResultView::ActiveLeases; break;
    case store::PgExp16Refusal::TransfersInFlight: v.why = PgResultView::TransfersInFlight; break;
    case store::PgExp16Refusal::CommittedCleanupFailed: v.why = PgResultView::CommittedCleanupFailed; break;
    case store::PgExp16Refusal::ClaimIntegrity: v.why = PgResultView::ClaimIntegrity; break;
    default: v.why = PgResultView::Other; break;
    }
    v.connectionPoisoned = rep.connectionPoisoned;
    v.committedByReprobe = rep.committedByReprobe;
    v.fromVersion = rep.fromVersion;
    v.alreadyVerified = rep.alreadyVerified;
    v.rows = rep.rows;
    v.invalidatedClaims = rep.invalidatedClaims;
    v.claimsScanned = rep.claimsScanned;
    v.claimedTickets = rep.claimedTickets;
    v.detail = std::string(store::ToString(rep.why)) + " / " + store::ToString(rep.outcome) + (e.empty() ? "" : ": " + e);
    return MapPgResult(v, o);
#endif
}
}  // namespace

bool CreateVerifiedSqliteBackup(const std::string& source, const std::string& backup,
                               const deploy::FileDeployLock& sourceLock, const offline::DbState& expected,
                               SqliteBackupEvidence& evidence, std::string& error)
{
    evidence = SqliteBackupEvidence{};
    error.clear();
    if (FileExists(backup)) { error = "backup already exists (never overwritten)"; return false; }
    if (FileSizeOr0(source + "-wal") > 0 || FileExists(source + "-journal")) {
        error = "source is not checkpointed/closed; WAL or journal remains"; return false;
    }
    std::unique_ptr<Database> h;
    auto status = offline::OpenOfflineReadOnlyImmutable(source, sourceLock, h);
    offline::DbState state;
    if (status == OfflineStatus::Ok) status = offline::ReadState(*h, source, sourceLock, state);
    if (status != OfflineStatus::Ok || state.version != expected.version || state.identityTable != expected.identityTable ||
        state.identityRow != expected.identityRow || state.identity != expected.identity || state.createdBy != expected.createdBy) {
        error = std::string("locked source differs from expected pre-backup state: ") + offline::ToString(status);
        return false;
    }
    h.reset();
    return VerifiedSqliteBackupImpl(source, backup, state, evidence, error);
}

int MapPgResult(const PgResultView& r, std::ostream& o)
{
    // R-28: the exact ids first, on every outcome. UNKNOWN always prints them (the operator must check these rows).
    const bool inconsistent = r.outcome == PgResultView::Committed && !r.connectionPoisoned &&
                              r.why != PgResultView::CommittedCleanupFailed && !(r.ok && r.why == PgResultView::None);
    if (r.outcome == PgResultView::Unknown || inconsistent)
        o << persist::claims::TicketIdLine("unknown-expected-invalidated", r.invalidatedClaims);
    else if (r.outcome == PgResultView::Committed) {
        if (r.claimsScanned || !r.invalidatedClaims.empty()) o << persist::claims::TicketIdLine("invalidated", r.invalidatedClaims);
    } else if (r.claimsScanned) {
        o << persist::claims::TicketIdLine("not-invalidated", r.claimedTickets);
    }
    if (r.outcome == PgResultView::Committed) {
        if (r.why == PgResultView::CommittedCleanupFailed || r.connectionPoisoned)
            return Done(o, kExitCommittedCleanupFailed, "upgrade COMMITTED, connection unusable: " + r.detail);
        if (r.ok && r.why == PgResultView::None)
            return Done(o, kExitOk, "upgraded to schema 16: " + std::to_string(r.rows) + " character(s)" +
                                        (!r.invalidatedClaims.empty() ? ", " + std::to_string(r.invalidatedClaims.size()) +
                                                                       " expired claimed ticket(s) invalidated in the same transaction"
                                                                 : std::string()) +
                                        (r.committedByReprobe ? " (commit confirmed by re-probe)" : ""));
        // Committed but neither clean nor cleanup-failed: inconsistent report -> never claim nothing changed.
#if MMO_EXP16_CLI_MUTANT == 7
        return Done(o, kExitNotChanged, "mutant: inconsistent committed report treated as nothing changed");
#else
        return Done(o, kExitUnknown, "outcome unknown (inconsistent committed report), re-probe / do not retry blindly: " + r.detail);
#endif
    }
    if (r.outcome == PgResultView::Unknown)
        return Done(o, kExitUnknown, "outcome unknown, re-probe / do not retry blindly (inspect <schema>.mmo_schema_version "
                                     "and <schema>.mmo_exp_profile; with --invalidate-expired-claims also the listed transfer_tickets states; "
                                     "never restore automatically): " + r.detail);
    if (r.why == PgResultView::WrongVersion && r.fromVersion == 16) {
#if MMO_EXP16_CLI_MUTANT != 9
#if MMO_EXP16_CLI_MUTANT == 15
        const bool refuse = !r.alreadyVerified;  // mutant: connectionPoisoned ignored
#else
        const bool refuse = !r.alreadyVerified || r.connectionPoisoned;
#endif
        if (refuse)
            return Done(o, kExitNotChanged, "schema 16 tag but NOT a genuine v16 (profile / contract missing or tampered, or the verifying "
                                            "connection was poisoned); "
                                            "refused, nothing changed: " + r.detail);
#endif
        return Done(o, kExitAlreadyMigrated, "already at schema 16 (v16 contract verified); nothing changed");
    }
    if (r.why == PgResultView::ActiveLeases || r.why == PgResultView::TransfersInFlight)
        return Done(o, kExitRefusedInFlight, "refused, nothing changed (counts are not reported by the PostgreSQL path): " + r.detail);
    return Done(o, kExitNotChanged, "rolled back / refused, nothing changed: " + r.detail);
}

const char* ExitName(int code)
{
    switch (code) {
    case kExitOk: return "OK";
    case kExitUsage: return "USAGE";
    case kExitLockBusy: return "LOCK_BUSY";
    case kExitBackupFailed: return "BACKUP_FAILED";
    case kExitAlreadyMigrated: return "ALREADY_MIGRATED";
    case kExitRefusedInFlight: return "REFUSED_IN_FLIGHT";
    case kExitCommittedCleanupFailed: return "COMMITTED_CLEANUP_FAILED";
    case kExitUnknown: return "UNKNOWN";
    case kExitNotChanged: return "NOT_CHANGED";
    default: return "?";
    }
}

bool IsLowerHex64(const std::string& s)
{
    if (s.size() != 64) return false;
    for (char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

bool Sha256File(const std::string& path, std::string& hexOut, std::string& error)
{
    std::uint64_t n = 0;
    try {
        return HashFile(path, hexOut, n, error);
    } catch (const persist::crypto::CryptoError& x) {
        error = std::string("SHA-256 backend failed: ") + x.what();
        return false;
    }
}

bool VerifyPgBackupFile(const std::string& path, const std::string& expectedHex, std::string& error)
{
    if (!IsLowerHex64(expectedHex)) { error = "--pg-backup-sha256 must be 64 lowercase hex characters"; return false; }
    std::error_code ec;
    if (!fs::is_regular_file(fs::u8path(path), ec)) { error = "backup file does not exist or is not a regular file: " + path; return false; }
    if (FileSizeOr0(path) == 0) { error = "backup file is empty: " + path; return false; }
    std::string got;
    if (!Sha256File(path, got, error)) return false;
    if (got != expectedHex) { error = "backup SHA-256 mismatch: file " + got + ", given " + expectedHex; return false; }
    return true;
}

int RunExp16UpgradeCli(const std::vector<std::string>& args, std::ostream& out, std::ostream& err)
{
    Args a;
    std::string e;
    if (!Parse(args, a, e)) { Usage(err); return Done(out, kExitUsage, e); }
    if (a.help) { Usage(out); return Done(out, kExitUsage, "help"); }
    if (!a.kv.count("--backend")) { Usage(err); return Done(out, kExitUsage, "--backend sqlite|pg is required"); }
    const std::string backend = a.kv.at("--backend");
#if MMO_EXP16_CLI_MUTANT != 3
    if (!a.dryRun && !a.confirm)
        return Done(out, kExitUsage, std::string("refused: confirm with ") + kConfirmFlag + " (every server and tool stopped)");
#endif
    if (backend == "sqlite") {
        for (const char* k : {"--pg-target", "--pg-schema", "--pg-backup", "--pg-backup-sha256"})
            if (a.kv.count(k)) return Done(out, kExitUsage, std::string(k) + " is PostgreSQL only (SQLite computes its own digest)");
        if (!a.kv.count("--db")) return Done(out, kExitUsage, "--db <path> is required");
        if (a.dryRun) {
            if (a.kv.count("--backup-out")) return Done(out, kExitUsage, "--dry-run takes no --backup-out");
            return SqliteDryRun(a.kv.at("--db"), out, a.invalidateClaims);
        }
        if (!a.kv.count("--backup-out")) return Done(out, kExitUsage, "--backup-out <new file> is required");
        return SqliteUpgrade(a.kv.at("--db"), a.kv.at("--backup-out"), out, a.invalidateClaims);
    }
    if (backend == "pg") return PgUpgrade(a, out);
    return Done(out, kExitUsage, "--backend must be sqlite or pg");
}

namespace testing {
void SetAfterBackupCopyHook(std::function<void(const std::string&)> hook) { g_afterCopyHook = std::move(hook); }
void SetPgResultOverride(std::function<PgResultView()> f) { g_pgOverride = std::move(f); }
}  // namespace testing

}  // namespace mmo::tools::exp16cli
