#pragma once
// Schema16 step F: offline operator CLI for the explicit v15 -> v16 (EXP64) upgrade (build-reports/schema16-plan/plan.md).
// The executable (mmo_exp16_upgrade.cpp) is a thin main over RunExp16UpgradeCli so the tests can drive it in-process.
//
// Usage:
//   mmo_exp16_upgrade --backend sqlite --db <path> --backup-out <new file> --i-have-stopped-all-servers
//   mmo_exp16_upgrade --backend sqlite --db <path> --dry-run
//   mmo_exp16_upgrade --backend pg --pg-target "<host=.. port=.. dbname=.. schema=.. [user=..] [identity=..]>"
//                     --pg-schema <schema> --pg-backup <pg_dump file> --pg-backup-sha256 <64 lowercase hex>
//                     --i-have-stopped-all-servers
//   Any mode also accepts --invalidate-expired-claims (R-28 option (b), default OFF; see ExpiredClaimPolicy.h): after
//   the verified backup and in the SAME migration transaction, claimed tickets whose ticket TTL and finalize_by both
//   passed and whose matching claim lease is expired / released are set 1 -> 3 (ended = DB now). Live lease / live
//   issued ticket / claimed ticket inside a deadline -> 20; missing or mismatching lease/fence/metadata -> 50. An
//   opted-in migration therefore ALSO invalidates those tickets (not only the schema change). PG: an unknown commit
//   is re-probed for BOTH the schema marker and the expected ticket states; no automatic retry and no restore.
//
// SQLite: under an EXCLUSIVE deployment lock the tool checkpoints and CLOSES the database, copies it to --backup-out
// (create-new, never overwrite), fsyncs the copy, re-reads and re-hashes BOTH files, requires them byte-identical and
// the backup to open read-only at the same schema/identity, and only then passes that verified SHA-256 to
// offline::MigrateV15ToV16. A digest is never accepted from the command line for SQLite.
// PostgreSQL: the operator supplies a pg_dump-style file and its SHA-256; the tool verifies the file exists, is
// non-empty and hashes to that digest. It CANNOT prove the dump's semantic content (that it is a complete, restorable
// dump of THIS database); that remains the operator's statement (UpgradePgSchemaExplicit operatorConfirmedBackup).
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <string>
#include <vector>

namespace mmo::deploy { class FileDeployLock; }
namespace mmo::persist::offline { struct DbState; }

namespace mmo::tools::exp16cli {

// Every outcome has its own exit code.
enum ExitCode : int {
    kExitOk = 0,                      // upgraded to 16 (or dry run: the plan succeeds)
    kExitUsage = 2,                   // refused before touching anything: bad / missing / unconfirmed arguments
    kExitLockBusy = 3,                // the exclusive deployment lock is held (a server or tool is running)
    kExitBackupFailed = 4,            // backup could not be created / verified: aborted BEFORE migrating
    kExitAlreadyMigrated = 10,        // schema 16 with its profile: nothing changed
    kExitRefusedInFlight = 20,        // active leases or transfer tickets in flight: nothing changed
    kExitCommittedCleanupFailed = 30, // upgrade COMMITTED, connection unusable
    kExitUnknown = 40,                // outcome unknown (PG lost COMMIT ack + re-probe failed)
    kExitNotChanged = 50,             // rolled back / refused / failed: nothing changed
};
const char* ExitName(int code);

int RunExp16UpgradeCli(const std::vector<std::string>& args, std::ostream& out, std::ostream& err);

// Shared durable backup primitive for explicit offline operator tools. Requires the actual source's held
// EXCLUSIVE deployment lock, an already checkpointed/closed main file and matching expected state. Does not
// checkpoint or write the source. Uses the same streamed create-new/fsync/hash/byte-compare and locked immutable
// backup reopen as the Exp16 upgrader; a failure never authorizes a following identity/migration write.
struct SqliteBackupEvidence { std::string sha256; std::uint64_t bytes = 0; };
bool CreateVerifiedSqliteBackup(const std::string& source, const std::string& backup,
                               const deploy::FileDeployLock& sourceLock, const persist::offline::DbState& expected,
                               SqliteBackupEvidence& evidence, std::string& error);

// Pure helpers (exposed for tests).
bool Sha256File(const std::string& path, std::string& hexOut, std::string& error);
bool IsLowerHex64(const std::string& s);
// PG backup evidence: regular, non-empty file whose SHA-256 equals `expectedHex` (64 lowercase hex).
bool VerifyPgBackupFile(const std::string& path, const std::string& expectedHex, std::string& error);

// PostgreSQL upgrade result, decoupled from PgExp16Upgrade.h so the outcome -> exit code mapping is testable without
// libpq or a server. Mapping: Committed + (CommittedCleanupFailed or poisoned) -> 30; Committed + ok + None -> 0;
// any other Committed -> 40 (never "nothing changed"); Unknown -> 40; WrongVersion with fromVersion 16 -> 10;
// ActiveLeases / TransfersInFlight -> 20; everything else -> 50. WrongVersion with fromVersion 16 -> 10 ONLY when
// alreadyVerified AND not connectionPoisoned (the full v16 contract was verified read-only under the same lock/session,
// then ROLLBACK + serializer release + session health confirmed); a v16 tag with a missing or tampered
// profile/contract -> 50. The same rule holds for SQLite (real run, dry run and the direct MigrateV15ToV16 API).
struct PgResultView {
    enum Outcome { NotCommitted, Committed, Unknown } outcome = NotCommitted;
    enum Why { None, WrongVersion, ActiveLeases, TransfersInFlight, CommittedCleanupFailed, Other, ClaimIntegrity } why = Other;
    bool ok = false, connectionPoisoned = false, committedByReprobe = false, alreadyVerified = false;
    int fromVersion = -1;
    long long rows = 0;
    // R-28: exact ids, printed on every outcome. invalidated = set 1 -> 3 (committed, or expected when unknown);
    // claimed = every claimed id the opted-in gate read (claimsScanned).
    std::vector<std::string> invalidatedClaims;
    bool claimsScanned = false;
    std::vector<std::string> claimedTickets;
    std::string detail;
};
int MapPgResult(const PgResultView& r, std::ostream& out);

namespace testing {
// TEST SEAM ONLY: when set, the PG path (after argument + backup-file checks) uses this result instead of connecting.
void SetPgResultOverride(std::function<PgResultView()> f);
// TEST SEAM ONLY: runs after the SQLite backup copy was written + fsynced and before both files are re-hashed.
void SetAfterBackupCopyHook(std::function<void(const std::string& backupPath)> hook);
}  // namespace testing

}  // namespace mmo::tools::exp16cli
