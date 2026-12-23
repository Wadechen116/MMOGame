// Schema17: offline operator CLI for the explicit v16 -> v17 party upgrade (see Party17UpgradeCli.h).
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "Party17UpgradeCli.h"

#include "CappedOpen.h"
#include "DeployLock.h"
#include "Party17Upgrade.h"
#include "Persistence.h"
#include "sqlite3.h"
#ifdef MMO_P17_CLI_HAVE_PG
#include "PgCappedOpen.h"
#include "PgParty17Upgrade.h"
#endif

#include <filesystem>
#include <map>
#include <memory>
#include <ostream>

namespace fs = std::filesystem;

namespace mmo::tools::party17cli {

using persist::Database;
using persist::offline::OfflineStatus;
namespace offline = persist::offline;
namespace u17 = persist::party17upgrade;

namespace {
std::function<PgView()> g_pgOverride;
bool g_skipPrecheck = false;

const char* kMigratedBy = "mmo_party17_upgrade";
const char* kConfirmFlag = "--i-have-stopped-all-servers";
const char* kInvalidateFlag = "--invalidate-expired-claims";

bool FileExists(const std::string& p) { std::error_code ec; return fs::exists(fs::u8path(p), ec); }
std::uintmax_t FileSizeOr0(const std::string& p) { std::error_code ec; auto s = fs::file_size(fs::u8path(p), ec); return ec ? 0 : s; }
bool HasSidecars(const std::string& db) { return FileSizeOr0(db + "-wal") > 0 || FileExists(db + "-journal"); }

struct Args {
    std::map<std::string, std::string> kv;
    bool confirm = false, dryRun = false, help = false, invalidateClaims = false;
};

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
         "  mmo_party17_upgrade --backend sqlite --db <path> --backup-out <new file> " << kConfirmFlag << "\n"
         "  mmo_party17_upgrade --backend sqlite --db <path> --dry-run\n"
         "  mmo_party17_upgrade --backend pg --pg-target \"host=.. port=.. dbname=.. schema=.. [user=..] [identity=..]\"\n"
         "                      --pg-schema <schema> --pg-backup <pg_dump file> --pg-backup-sha256 <hex> " << kConfirmFlag << "\n"
         "exit codes: 0 ok, 2 usage, 3 lock busy, 4 backup failed (nothing migrated), 10 already at 17,\n"
         "            20 refused (leases/tickets in flight), 30 COMMITTED but connection unusable, 40 outcome unknown,\n"
         "            50 not changed (rolled back / refused / failed)\n"
         "Restore the pre-upgrade backup only BEFORE reopening the servers; afterwards fix forward.\n"
         "--invalidate-expired-claims (optional, every mode): ALSO invalidate (state 1 -> 3, ended = DB now) claimed transfer\n"
         "  tickets whose ticket TTL AND finalize_by have passed and whose matching claim lease is expired or released, in\n"
         "  the SAME transaction as the migration, after the verified backup. Any live lease, live issued ticket or\n"
         "  claimed ticket inside a deadline -> 20; missing/mismatching claim lease, fence or metadata -> 50. Without the\n"
         "  flag every claimed ticket refuses (20). Characters, items, leases and party rows are never changed by it.\n";
}

int Done(std::ostream& o, int code, const std::string& msg)
{
    o << "RESULT " << exp16cli::ExitName(code) << " (exit " << code << "): " << msg << "\n";
    return code;
}

void CountInFlight(sqlite3* h, long long& leases, long long& tickets)
{
    auto one = [h](const char* sql) -> long long {
        sqlite3_stmt* s = nullptr;
        long long v = -1;
        if (sqlite3_prepare_v2(h, sql, -1, &s, nullptr) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW) v = sqlite3_column_int64(s, 0);
        sqlite3_finalize(s);
        return v;
    };
    // Same DB-clock predicates as offline QuiescentInTx (the gate inside MigrateV16ToV17).
    leases = one("SELECT count(*) FROM character_leases WHERE expires_db_ms > CAST(unixepoch('subsec') * 1000 AS INTEGER)");
    tickets = one("SELECT count(*) FROM transfer_tickets WHERE state = 1"
                  " OR (state = 0 AND expires_db_ms > CAST(unixepoch('subsec') * 1000 AS INTEGER))");
}

std::string Counts(long long l, long long t)
{
    return "active leases=" + std::to_string(l) + ", transfer tickets in flight=" + std::to_string(t);
}

std::unique_ptr<deploy::FileDeployLock> LockExclusive(const std::string& p, std::ostream& o, int& code)
{
    deploy::LockStatus ls;
    std::string e;
    auto l = deploy::FileDeployLock::Acquire(p, deploy::LockMode::Exclusive, ls, e);
    if (!l)
        code = Done(o, ls == deploy::LockStatus::Busy ? kExitLockBusy : kExitNotChanged,
                    std::string("exclusive deployment lock not acquired for ") + p + ": " + deploy::ToString(ls) + " " + e);
    return l;
}

// Read-only verdict under the exclusive lock on an immutable handle (nothing is written). Returns an exit code, or -1
// when the file is a genuine, quiescent v16 and the upgrade may proceed.
int Inspect(const std::string& db, std::ostream& o, bool dryRun, bool invalidateClaims)
{
    int code = 0;
    auto lock = LockExclusive(db, o, code);
    if (!lock) return code;
    std::unique_ptr<Database> h;
    OfflineStatus s = offline::OpenOfflineReadOnlyImmutable(db, *lock, h);
    if (s != OfflineStatus::Ok) return Done(o, kExitNotChanged, std::string("read-only open failed: ") + offline::ToString(s));
    offline::DbState state;
    s = offline::ReadState(*h, db, *lock, state);
    if (s != OfflineStatus::Ok && !(s == OfflineStatus::NewerThanBuild && state.version == 17))
        return Done(o, kExitNotChanged, std::string("read state failed: ") + offline::ToString(s));
    if (dryRun)
        o << "DRY RUN (nothing is written) " << db << ": schema " << state.version
          << (state.identityRow ? ", identity " + state.identity : ", no identity row") << "\n";
    if (state.version == 17) {
        const OfflineStatus v = offline::VerifyParty17(*h, db, *lock);
        if (v != OfflineStatus::Ok)
            return Done(o, kExitNotChanged, std::string("schema 17 tag but NOT a genuine v17 (") + offline::ToString(v) +
                                                "); refused, nothing changed");
        return Done(o, kExitAlreadyMigrated, "already at schema 17 (v17 contract + marker verified); nothing changed");
    }
    if (state.version != 16) return Done(o, kExitNotChanged, "schema " + std::to_string(state.version) + " is not 16; nothing changed");
    const OfflineStatus v16 = offline::VerifyExp16(*h, db, *lock);
    if (v16 != OfflineStatus::Ok)
        return Done(o, kExitNotChanged, std::string("schema 16 tag but NOT a genuine v16 (") + offline::ToString(v16) +
                                            "); refused, nothing changed");
    long long leases = -1, tickets = -1;
    CountInFlight(h->Handle(), leases, tickets);
    if (leases < 0 || tickets < 0) return Done(o, kExitNotChanged, "could not count leases / tickets");
    o << "  " << Counts(leases, tickets) << "\n";
    if (dryRun && invalidateClaims && leases == 0 && tickets == 0) o << persist::claims::TicketIdLine("would-invalidate", {});
    if (leases > 0 || tickets > 0) {
        // R-28 listing (same policy and inputs as the in-transaction gate); the verdict depends on the opt-in.
        persist::claims::Input in;
        persist::claims::Plan plan;
        const OfflineStatus cs = offline::InspectExpiredClaims(*h, db, *lock, in, plan);
        if (cs != OfflineStatus::Ok) return Done(o, kExitNotChanged, std::string("claimed-ticket inspection failed: ") + offline::ToString(cs));
        o << "  expired-claim policy" << (invalidateClaims ? "" : std::string(" (NOT enabled; ") + kInvalidateFlag + " not given)")
          << ": " << plan.Summary(in) << "\n";
        if (invalidateClaims) {
            const bool refused = plan.verdict == persist::claims::Verdict::Integrity || plan.verdict == persist::claims::Verdict::Blocked;
            if (refused) o << persist::claims::TicketIdLine("not-invalidated", persist::claims::ClaimedIds(in));
            else if (dryRun) o << persist::claims::TicketIdLine("would-invalidate", persist::claims::ClaimedIds(in));
        }
        if (!invalidateClaims)
            return Done(o, kExitRefusedInFlight, std::string(dryRun ? "the upgrade would be refused now: " : "refused before backup, nothing changed: ") +
                                                     Counts(leases, tickets));
        if (plan.verdict == persist::claims::Verdict::Integrity)
            return Done(o, kExitNotChanged, std::string(dryRun ? "the upgrade would be refused" : "refused before backup, nothing changed") +
                                                " (claimed-ticket integrity, not guessed)");
        if (plan.verdict == persist::claims::Verdict::Blocked)
            return Done(o, kExitRefusedInFlight, std::string(dryRun ? "the upgrade would be refused now" : "refused before backup, nothing changed") +
                                                     " (" + std::to_string(plan.blockers.size()) + " blocker(s) listed above)");
        if (dryRun)
            return Done(o, kExitOk, "dry run: genuine v16; the upgrade would proceed AND invalidate the eligible claimed ticket(s) "
                                    "listed above in the same transaction (NOT EXECUTED, nothing written)");
    }
    return -1;
}

int SqliteDryRun(const std::string& db, std::ostream& o, bool invalidateClaims)
{
    if (!FileExists(db)) return Done(o, kExitNotChanged, "database does not exist: " + db);
    if (HasSidecars(db))
        return Done(o, kExitNotChanged, "a -wal/-journal sidecar is present; a read-only dry run cannot read it. "
                                        "Run the real upgrade (it checkpoints first) or open the DB cleanly once.");
    const int c = Inspect(db, o, true, invalidateClaims);
    if (c >= 0) return c;
    return Done(o, kExitOk, "dry run: genuine quiescent v16; the upgrade would proceed (nothing written)");
}

int SqliteUpgrade(const std::string& db, const std::string& backup, std::ostream& o, bool invalidateClaims)
{
    if (!FileExists(db)) return Done(o, kExitNotChanged, "database does not exist: " + db);
    if (FileExists(backup)) return Done(o, kExitUsage, "--backup-out already exists (never overwritten): " + backup);
    {
        std::error_code e1, e2;
        const auto a = fs::weakly_canonical(fs::u8path(db), e1), b = fs::weakly_canonical(fs::u8path(backup), e2);
        if (e1 || e2 || a == b) return Done(o, kExitUsage, "--backup-out must be a different, resolvable path");
    }
    if (!g_skipPrecheck) {
        if (HasSidecars(db)) {
            o << "pre-check skipped (-wal/-journal present; the immutable read cannot see it); the upgrade's own checks decide\n";
        } else {
            const int c = Inspect(db, o, false, invalidateClaims);  // the lock is released again before the upgrade re-takes it
            if (c >= 0) return c;
        }
    }
    persist::claims::ExpiredClaimOptions claimOptions;
    claimOptions.invalidateExpiredClaims = invalidateClaims;
    const u17::Result r = u17::RunSqliteParty17Upgrade(db, backup, kMigratedBy, claimOptions);
    if (invalidateClaims && r.code == u17::kOk)
        o << persist::claims::TicketIdLine("invalidated", r.invalidatedClaims);
    else if (r.claimsScanned && r.code != u17::kAlreadyMigrated)
        o << persist::claims::TicketIdLine("not-invalidated", r.claimedTickets);
    switch (r.code) {
    case u17::kOk:
        o << "backup verified: " << backup << " sha256 " << r.backupSha256 << " (" << r.backupBytes << " bytes)\n";
    {
        std::string inv;
        for (const auto& id : r.invalidatedClaims) inv += (inv.empty() ? "" : ",") + id;
        return Done(o, kExitOk, "upgraded to schema 17 (additive party tables + marker)" +
                                    (r.invalidatedClaims.empty() ? std::string()
                                                                 : "; expired claimed ticket(s) invalidated in the same transaction: " +
                                                                       std::to_string(r.invalidatedClaims.size()) + " [" + inv + "]") +
                                    "; " + r.detail);
    }
    case u17::kUsage: return Done(o, kExitUsage, r.detail);
    case u17::kLockBusy: return Done(o, kExitLockBusy, r.detail);
    case u17::kBackupFailed: return Done(o, kExitBackupFailed, "nothing migrated: " + r.detail);
    case u17::kAlreadyMigrated: return Done(o, kExitAlreadyMigrated, "already at schema 17; nothing changed: " + r.detail);
    default:
        if (r.refusedInFlight)
            return Done(o, kExitRefusedInFlight, "refused inside the upgrade transaction, database unchanged (rolled back); "
                                                 "the verified backup " + backup + " was kept: " + r.detail);
        return Done(o, kExitNotChanged, "refused / failed, nothing changed: " + r.detail);
    }
}

int PgUpgrade(const Args& a, std::ostream& o)
{
    static const char* need[] = {"--pg-target", "--pg-schema", "--pg-backup", "--pg-backup-sha256"};
    for (const char* k : need)
        if (!a.kv.count(k)) return Done(o, kExitUsage, std::string("missing ") + k);
    for (const char* k : {"--db", "--backup-out"})
        if (a.kv.count(k)) return Done(o, kExitUsage, std::string(k) + " is SQLite only");
    if (a.dryRun) return Done(o, kExitUsage, "--dry-run is SQLite only (NOT implemented for PostgreSQL)");
    std::string e;
#ifdef MMO_P17_CLI_HAVE_PG
    persist::PgTarget t;
    if (!persist::ParsePgTarget(a.kv.at("--pg-target"), t, e)) return Done(o, kExitUsage, "bad --pg-target: " + e);
    if (t.schemas.size() != 1 || t.schemas[0] != a.kv.at("--pg-schema"))
        return Done(o, kExitUsage, "--pg-schema must equal the target's single schema");
#endif
    if (!exp16cli::VerifyPgBackupFile(a.kv.at("--pg-backup"), a.kv.at("--pg-backup-sha256"), e))
        return Done(o, kExitBackupFailed, "PG backup evidence refused: " + e);
    o << "PG backup file verified by SHA-256 (its semantic content - a complete, restorable dump of THIS database - "
         "is NOT proven; that is the operator's statement)\n";
    if (g_pgOverride) return MapPgResult(g_pgOverride(), o);  // TEST SEAM
#ifndef MMO_P17_CLI_HAVE_PG
    return Done(o, kExitNotChanged, "this build has no PostgreSQL support");
#else
    deploy::LockStatus ls;
    auto session = persist::DeploymentSession::Acquire(t, deploy::LockMode::Exclusive, ls, e);
    if (!session)
        return Done(o, ls == deploy::LockStatus::Busy ? kExitLockBusy : kExitNotChanged,
                    std::string("exclusive PG deployment lock not acquired: ") + deploy::ToString(ls) + " " + e);
    store::PgParty17Report rep;
    PgView v;
    persist::claims::ExpiredClaimOptions claimOptions;
    claimOptions.invalidateExpiredClaims = a.invalidateClaims;
    v.ok = store::UpgradePgParty17Explicit(*session, true, rep, e, claimOptions);
    v.outcome = rep.outcome == store::PgExp16Outcome::Committed ? PgView::Committed
              : rep.outcome == store::PgExp16Outcome::Unknown   ? PgView::Unknown
                                                                : PgView::NotCommitted;
    v.connectionPoisoned = rep.connectionPoisoned;
    v.committedByReprobe = rep.committedByReprobe;
    v.alreadyVerified = rep.alreadyVerified;
    v.refusedInFlight = rep.refusedInFlight;
    v.fromVersion = rep.fromVersion;
    v.invalidatedClaims = rep.invalidatedClaims;
    v.claimsScanned = rep.claimsScanned;
    v.claimedTickets = rep.claimedTickets;
    v.detail = std::string(store::ToString(rep.outcome)) + (e.empty() ? "" : ": " + e);
    return MapPgResult(v, o);
#endif
}
}  // namespace

int MapPgResult(const PgView& r, std::ostream& o)
{
    // R-28: the exact ids first, on every outcome. UNKNOWN always prints them (the operator must check these rows).
    if (r.outcome == PgView::Unknown || (r.outcome == PgView::Committed && !r.ok && !r.connectionPoisoned))
        o << persist::claims::TicketIdLine("unknown-expected-invalidated", r.invalidatedClaims);
    else if (r.outcome == PgView::Committed) {
        if (r.claimsScanned || !r.invalidatedClaims.empty()) o << persist::claims::TicketIdLine("invalidated", r.invalidatedClaims);
    } else if (r.claimsScanned) {
        o << persist::claims::TicketIdLine("not-invalidated", r.claimedTickets);
    }
    if (r.outcome == PgView::Committed) {
        if (r.connectionPoisoned) return Done(o, kExitCommittedCleanupFailed, "upgrade COMMITTED, connection unusable: " + r.detail);
        if (r.ok)
            return Done(o, kExitOk, std::string("upgraded to schema 17") +
                                        (!r.invalidatedClaims.empty() ? ", " + std::to_string(r.invalidatedClaims.size()) +
                                                                       " expired claimed ticket(s) invalidated in the same transaction"
                                                                 : std::string()) +
                                        (r.committedByReprobe ? " (commit confirmed by re-probe)" : ""));
        return Done(o, kExitUnknown, "outcome unknown (inconsistent committed report), re-probe / do not retry blindly: " + r.detail);
    }
    if (r.outcome == PgView::Unknown)
        return Done(o, kExitUnknown, "outcome unknown, re-probe / do not retry blindly (inspect <schema>.mmo_schema_version "
                                     "and <schema>.mmo_party17; with --invalidate-expired-claims also the listed transfer_tickets "
                                     "states; never restore automatically): " + r.detail);
    if (r.fromVersion == 17) {
        if (!r.alreadyVerified || r.connectionPoisoned)
            return Done(o, kExitNotChanged, "schema 17 tag but NOT a genuine v17 (or the verifying connection was poisoned); "
                                            "refused, nothing changed: " + r.detail);
        return Done(o, kExitAlreadyMigrated, "already at schema 17 (v17 contract verified); nothing changed");
    }
    if (r.refusedInFlight) return Done(o, kExitRefusedInFlight, "refused, nothing changed: " + r.detail);
    return Done(o, kExitNotChanged, "rolled back / refused, nothing changed: " + r.detail);
}

int RunParty17UpgradeCli(const std::vector<std::string>& args, std::ostream& out, std::ostream& err)
{
    Args a;
    std::string e;
    if (!Parse(args, a, e)) { Usage(err); return Done(out, kExitUsage, e); }
    if (a.help) { Usage(out); return Done(out, kExitUsage, "help"); }
    if (!a.kv.count("--backend")) { Usage(err); return Done(out, kExitUsage, "--backend sqlite|pg is required"); }
    const std::string backend = a.kv.at("--backend");
    if (!a.dryRun && !a.confirm)
        return Done(out, kExitUsage, std::string("refused: confirm with ") + kConfirmFlag + " (every server and tool stopped)");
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
void SetPgResultOverride(std::function<PgView()> f) { g_pgOverride = std::move(f); }
void SetSkipSqlitePrecheck(bool skip) { g_skipPrecheck = skip; }
}  // namespace testing

}  // namespace mmo::tools::party17cli
