#pragma once
// Schema17 (party award) explicit offline SQLite upgrade 16 -> 17 with a verified backup. Library entry point (the
// tests drive it in-process); NOT wired into MMOGameServer or any default open. Mirrors the Exp16 SQLite path
// (Server/Tools/Exp16UpgradeCli.cpp SqliteUpgrade) and reuses its durable backup primitive
// (exp16cli::CreateVerifiedSqliteBackup):
//   1. EXCLUSIVE deployment lock on the source (a running server holds it SHARED -> LockBusy, nothing touched);
//   2. offline open + state: 17 -> read-only genuine-v17 verdict (AlreadyMigrated, no backup, nothing written);
//      anything but a genuine v16 (VerifyExp16) -> NotChanged;
//   3. wal_checkpoint(TRUNCATE) + close; no -wal/-journal may remain;
//   4. create-new backup, fsync, byte-compare, locked immutable reopen at the same schema/identity, SHA-256;
//   5. offline::MigrateV16ToV17 with that digest (one transaction, additive DDL + marker + user_version 17).
// Operational rule (approved defaults): restore only before reopening the servers; after reopen, fix forward.
#include <cstdint>
#include <string>
#include <vector>

#include "ExpiredClaimPolicy.h"

namespace mmo::persist::party17upgrade {

enum ExitCode : int {
    kOk = 0,               // upgraded to 17
    kUsage = 2,            // bad arguments (missing db, backup exists / same path, empty migratedBy)
    kLockBusy = 3,         // exclusive deployment lock held elsewhere
    kBackupFailed = 4,     // backup could not be created / verified: NOT migrated
    kAlreadyMigrated = 10, // genuine v17: nothing changed
    kNotChanged = 50,      // refused / failed before commit: still 16 (or not a genuine v16 / v17)
};

struct Result {
    int code = kNotChanged;
    std::string backupSha256;
    std::uint64_t backupBytes = 0;
    std::string detail;
    // code == kNotChanged because the in-transaction quiescence gate refused (active lease / ticket in flight).
    bool refusedInFlight = false;
    // R-28: code == kNotChanged because the opted-in claim policy found an integrity problem (exit 50, never guessed).
    bool claimIntegrity = false;
    // R-28: transfer ids (lowercase hex) invalidated 1 -> 3 in the committed migration (code == kOk only).
    std::vector<std::string> invalidatedClaims;
    // R-28 opt-in diagnostics: the claimed ids read before the backup (also set on a refusal / backup failure).
    bool claimsScanned = false;
    std::vector<std::string> claimedTickets;
};

// claimOptions default: old behaviour (any claimed ticket refuses). With invalidateExpiredClaims the backup is still
// written and verified FIRST; the eligibility re-check and the only ticket write (1 -> 3, ended = DB now) run inside
// MigrateV16ToV17's transaction (CappedOpen.h, R-28).
Result RunSqliteParty17Upgrade(const std::string& db, const std::string& backupOut, const std::string& migratedBy,
                               const claims::ExpiredClaimOptions& claimOptions = claims::ExpiredClaimOptions{});

}  // namespace mmo::persist::party17upgrade
