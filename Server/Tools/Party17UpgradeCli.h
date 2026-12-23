#pragma once
// Schema17 (party award): offline operator CLI for the explicit v16 -> v17 upgrade. Mirrors mmo_exp16_upgrade
// (Exp16UpgradeCli.h): same flags, same exit codes. The executable (mmo_party17_upgrade.cpp) is a thin main over
// RunParty17UpgradeCli so the tests can drive it in-process.
//
// Usage:
//   mmo_party17_upgrade --backend sqlite --db <path> --backup-out <new file> --i-have-stopped-all-servers
//   mmo_party17_upgrade --backend sqlite --db <path> --dry-run
//   mmo_party17_upgrade --backend pg --pg-target "<host=.. port=.. dbname=.. schema=.. [user=..] [identity=..]>"
//                       --pg-schema <schema> --pg-backup <pg_dump file> --pg-backup-sha256 <64 lowercase hex>
//                       --i-have-stopped-all-servers
//
// SQLite: a read-only pre-check under the EXCLUSIVE deployment lock (genuine v17 -> 10; not a genuine v16 -> 50;
// active lease / ticket in flight -> 20, decided BEFORE any checkpoint or backup, so the DB and its directory are
// unchanged), then party17upgrade::RunSqliteParty17Upgrade, which re-takes the exclusive lock, checkpoints + closes,
// writes the create-new backup and verifies it (fsync, re-hash both files, byte compare, locked immutable reopen at the
// same schema/identity: exp16cli::CreateVerifiedSqliteBackup), then MigrateV16ToV17 with that digest. The same
// quiescence gate runs again inside the migration transaction (a lease taken between the pre-check and the migration
// is still refused: 20, DB unchanged, the verified backup stays). Never reports 30 / 40 (single local transaction).
// PostgreSQL: the operator supplies a pg_dump-style file and its SHA-256; the tool verifies the file exists, is
// non-empty and hashes to that digest; the dump's semantic content remains the operator's statement
// (UpgradePgParty17Explicit operatorConfirmedBackup). --dry-run is SQLite only.
// --invalidate-expired-claims (R-28 option (b), default OFF): same contract as mmo_exp16_upgrade (Exp16UpgradeCli.h,
// ExpiredClaimPolicy.h); the eligible claimed tickets are set 1 -> 3 in the 16 -> 17 transaction after the backup.
#include <functional>
#include <iosfwd>
#include <string>
#include <vector>

#include "Exp16UpgradeCli.h"  // ExitCode values + ExitName are shared with mmo_exp16_upgrade

namespace mmo::tools::party17cli {

using exp16cli::kExitOk;
using exp16cli::kExitUsage;
using exp16cli::kExitLockBusy;
using exp16cli::kExitBackupFailed;
using exp16cli::kExitAlreadyMigrated;
using exp16cli::kExitRefusedInFlight;
using exp16cli::kExitCommittedCleanupFailed;
using exp16cli::kExitUnknown;
using exp16cli::kExitNotChanged;

int RunParty17UpgradeCli(const std::vector<std::string>& args, std::ostream& out, std::ostream& err);

// PostgreSQL result, decoupled from PgParty17Upgrade.h so the mapping is testable without libpq. Mapping:
// Committed + poisoned -> 30; Committed + ok -> 0; Committed otherwise -> 40; Unknown -> 40; fromVersion 17 ->
// 10 only when alreadyVerified AND not poisoned (else 50); refusedInFlight -> 20; everything else -> 50.
struct PgView {
    enum Outcome { NotCommitted, Committed, Unknown } outcome = NotCommitted;
    bool ok = false, connectionPoisoned = false, committedByReprobe = false, alreadyVerified = false, refusedInFlight = false;
    int fromVersion = -1;
    // R-28: exact ids, printed on every outcome. invalidated = set 1 -> 3 (committed, or expected when unknown);
    // claimed = every claimed id the opted-in gate read (claimsScanned).
    std::vector<std::string> invalidatedClaims;
    bool claimsScanned = false;
    std::vector<std::string> claimedTickets;
    std::string detail;
};
int MapPgResult(const PgView& r, std::ostream& out);

namespace testing {
// TEST SEAM ONLY: the PG path (after argument + backup-file checks) uses this result instead of connecting.
void SetPgResultOverride(std::function<PgView()> f);
// TEST SEAM ONLY: skip the SQLite read-only pre-check so the library's in-transaction gate is exercised.
void SetSkipSqlitePrecheck(bool skip);
}  // namespace testing

}  // namespace mmo::tools::party17cli
