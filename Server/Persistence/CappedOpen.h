#pragma once
// v15 phase 3, commit C1 (plan .claude/proposals/v15-phase3-opencapped-plan-R2.md + R1): SQLite capped opener,
// database identity and the OFFLINE migrator / init seam. SQLite ONLY: the PostgreSQL route (C2) is not here.
// NOT wired into any server, factory or tool yet (C3/C4/C5). The default schema target is unchanged.
//
// Production rule (enforced by the source-inventory test capped_open_tests T-inv): a server opens a persist::Database
// only through Database-returning OpenCapped / OpenCappedAcquire below. Offline tools (mmoctl migrate-v15 / local-init)
// use only the offline:: seam, which REQUIRES an already-held EXCLUSIVE FileDeployLock on the same canonical DB.
// Neither path ever needs Database::OpenAtVersionForTest or the default-latest Database::Open.
#include "DeployLock.h"
#include "Persistence.h"
#include "Exp16Migration.h"
#include "ExpiredClaimPolicy.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mmo::persist {

constexpr int kV1SchemaCap = 14;  // V1 server: schema <= 14 (migrates older DBs up to 14, never to 15)
constexpr int kV15Schema = 15;    // V15 server: schema exactly 15, never migrates
constexpr int kV16Schema = kExp64SchemaVersion;  // schema16 step B: V16 (EXP64) opener: exactly 16, never migrates

// V16 (schema16 step B, appended): SQLite only. Exact identity like V15, schema exactly 16 and the approved
// mmo_exp_profile row; never migrates. NOT wired into any server or CLI (steps E/F). The PostgreSQL opener refuses it.
// V17 (schema17 party award, appended): SQLite only. Everything V16 checks (identity, approved profile, canonical v16
// contract, characters on curve 16) PLUS schema exactly 17 and the canonical party17 contract (mmo_party17 marker row,
// world_kill_party, world_kill_awards). Version-gated both ways: V16 refuses a v17 file (NewerThanBuild: 17 is above
// the migration list), V17 refuses a v16 file (BelowRequired). Never migrates; only offline::MigrateV16ToV17 writes 17.
constexpr int kV17Schema = kV16Schema + 1;
// Legacy15 (R-07 L2 option A, appended): the default (no --exp-profile) production database: schema EXACTLY 15 and NO
// mmo_db_identity row (expected must be DbIdentity::Legacy()). allowCreate creates a fresh (absent / 0-byte) file at
// 15 with the same migration DDL as Database::Open. Before any sqlite3_open it runs the same no-write header/WAL probe
// as Database::Open (refusal: BelowRequired = schema < 15, AboveCap = schema 16, NewerThanBuild, Io = corrupt / hot
// journal / unversioned non-fresh file). The per-transaction guard requires user_version == 15 and still no identity
// row. Never migrates an existing file, never writes a marker.
enum class DbMode : uint8_t { V1, V15, V16, V17, Legacy15 };

// Expected identity, from TRUSTED CONFIG only (never learned from the DB). legacy == "expect NO identity row"
// (plan R2 §7, Q-I1): valid only in V1 mode; an identified DB needs the exact id.
struct DbIdentity {
    bool legacy = true;
    std::string id;
    static DbIdentity Legacy() { return DbIdentity{}; }
    static DbIdentity Exact(std::string v) { return DbIdentity{false, std::move(v)}; }
};
// 8..64 chars of [A-Za-z0-9_-] (same rule as the table CHECK).
bool ValidDbInstanceId(const std::string& id);

struct CapPolicy {
    DbMode mode = DbMode::V1;
    DbIdentity expected;       // default: legacy (V1 option omitted == legacy)
    bool allowCreate = false;  // V1 / Legacy15 + legacy only: create a missing file (V1: migrate to 14; Legacy15: 15)
};

enum class OpenRefusal : uint8_t {
    None,
    AboveCap,          // V1: schema > 14 (and <= build latest); V15: schema > 15
    BelowRequired,     // V15: schema < 15 (never auto-migrated)
    NewerThanBuild,    // schema > the latest this build knows
    IdentityMissing,   // an exact id is configured but the DB has no identity table/row; or a missing file
    IdentityMismatch,  // identity row differs / malformed, or `legacy` configured on an identified DB
    LockBusy,          // OpenCappedAcquire: the deployment lock is held in a conflicting mode
    LockUnsupported,   // OpenCappedAcquire: lock path unsupported (hardlink, 9p/network FS, ...)
    LockLost,          // PG only (C2); never returned by the SQLite opener
    OwnershipLost,     // per-transaction guard mismatch after open (see Error::OwnershipLost)
    Io,
    Config,            // bad policy (V15+legacy, malformed id, allowCreate outside V1+legacy), lock for another DB
    // schema16 step B (appended): V16 open of a schema-16 DB whose mmo_exp_profile is missing / not the approved row.
    ProfileMismatch,
};
const char* ToString(OpenRefusal r);

// What the per-transaction guard compares against. Deliberately no version snapshot: V1 accepts <= 14, V15 == 15.
struct CapToken {
    DbMode mode = DbMode::V1;
    DbIdentity identity;
};

// Capped open on the ACTUALLY opened handle (plan R1 §3 SQLite algorithm, R2 §5/§7):
//  - `lock` must be a held FileDeployLock (Shared or Exclusive) whose LockPath() == CanonicalLockPath(path), else
//    Config. The caller keeps it alive until the returned Database (and every repo/store on it) is destroyed.
//  - never creates a missing file unless policy.allowCreate (V1 + legacy only); missing -> IdentityMissing.
//  - in ONE BEGIN IMMEDIATE transaction reads PRAGMA user_version and mmo_db_identity, refuses with rollback (no
//    mutation: journal mode / WAL are not touched before the check), V1 migrates up to 14 inside that transaction.
//  - installs the CapToken: every later top-level transaction re-checks (detail::CapGuardCheck).
// On refusal returns nullptr and sets `why` (!= None). `detail` gets a human-readable reason (no secrets).
std::unique_ptr<Database> OpenCapped(const std::string& path, const CapPolicy& policy,
                                     const deploy::FileDeployLock& lock, OpenRefusal& why, std::string& detail);

// Convenience for a server process: AcquireShared(path) (Busy -> LockBusy, Unsupported -> LockUnsupported,
// Error -> Io) then OpenCapped. On success `lockOut` holds the lifetime lock; on refusal it is released.
std::unique_ptr<Database> OpenCappedAcquire(const std::string& path, const CapPolicy& policy,
                                            std::unique_ptr<deploy::FileDeployLock>& lockOut, OpenRefusal& why,
                                            std::string& detail);

namespace detail {
// Schema16 step D (WorldStore::Open(Exp16)): cap mode of a handle (false = uncapped or poisoned), and the read-only
// approved-profile check (false = read failed; ok = exactly one approved mmo_exp_profile row). Caller holds a txn.
bool CapModeOf(sqlite3* h, DbMode& mode);
bool Exp16ProfileRowOk(sqlite3* h, bool& ok);
// One read-only SELECT. The caller owns its snapshot/transaction; this helper never starts or ends one,
// changes journal mode, or requires an idle handle. INTEGER affinity alone does not exclude REAL values.
enum class Exp16CharacterDomainStatus { Ok, DomainMismatch, Io };
Exp16CharacterDomainStatus ValidateExp16CharacterDomain(sqlite3* h);
// Normalized definitions of every object (tables, indexes, triggers) on mmo_exp_profile / mmo_exp16_migration /
// world_kills / characters: of handle h (in the caller's txn), and of the canonical v16 schema (private :memory:).
bool Exp16ContractDump(sqlite3* h, std::string& out);
bool Exp16CanonicalContractDump(std::string& out);
// Schema17: the same normalized dump of every object on mmo_party17 / world_kill_party / world_kill_awards, of a
// handle and of the canonical v17 DDL (private :memory:); the marker row check; the v17 DDL text.
bool Party17ContractDump(sqlite3* h, std::string& out);
bool Party17CanonicalContractDump(std::string& out);
bool Party17MarkerOk(sqlite3* h, bool& ok);
const char* Party17Ddl();
}  // namespace detail

namespace offline {

// OFFLINE seam for mmoctl migrate-v15 / local-init (reviewer-owned tools/, C5). Every function REQUIRES `lock` to be
// a held EXCLUSIVE FileDeployLock on the same canonical DB (LockPath() == CanonicalLockPath(path)); otherwise it
// refuses with NotExclusive / WrongLock and touches nothing. Handles returned here are uncapped (no per-tx guard):
// they exist only while the exclusive lock excludes every server.
enum class OfflineStatus : uint8_t {
    Ok,
    NotExclusive,      // lock is Shared
    WrongLock,         // lock is for another canonical DB path (or the path cannot be canonicalized)
    Missing,           // OpenOffline: file does not exist (never created here)
    Exists,            // InitFresh: file already exists
    WrongVersion,      // MigrateV14ToV15: schema is not 14 (15 with the same id -> AlreadyMigrated)
    AlreadyMigrated,   // MigrateV14ToV15: schema 15 and identity == id; nothing changed
    IdentityPresent,   // WriteIdentity: a row already exists (equal or not); nothing changed
    IdentityMismatch,  // MigrateV14ToV15: an identity row exists and differs from id
    InvalidId,         // id fails ValidDbInstanceId, or legacy where an id is required
    NewerThanBuild,    // schema > build latest
    Io,
    // C1.1 (appended): ReadState / WriteIdentity / MigrateV14ToV15 were given a Database whose ACTUAL main file
    // (sqlite3_db_filename "main", canonicalized like the deploy lock) is not the supplied path's resource AND the
    // held lock's resource, or is in-memory / unnamed. Checked before any statement: nothing was read or changed.
    HandleMismatch,
    // schema16 step B (appended). MigrateV15ToV16: the approved curves/profile failed their independent check, a row
    // failed the scan/plan (non-integer column, duplicate id, Exp16Migration refusal, data_version overflow), or a
    // planned UPDATE did not change exactly one row. Everything was rolled back: the file is still v15.
    Exp16Refused,
    // MigrateV15ToV16: the upgrade COMMITTED (the file is at 16 with its profile) but restoring foreign_keys = ON on
    // this connection failed. Do NOT reuse this handle; close it and reopen through OpenCapped(V16).
    CommittedCleanupFailed,
    // Explicit identity15 provisioning only; existing migration/default WriteIdentity paths are unchanged.
    IdentityTargetMismatch,
    ActiveLeases,
    TransfersInFlight,
    // R-28 (appended): --invalidate-expired-claims opt-in found a claimed ticket with illegal metadata or a missing /
    // mismatching claim lease or fence (ExpiredClaimPolicy.h). Nothing written; never guessed. CLI exit 50.
    ClaimIntegrity,
};
const char* ToString(OfflineStatus s);

struct DbState {
    int version = -1;
    bool identityTable = false;
    bool identityRow = false;
    std::string identity;   // valid when identityRow
    std::string createdBy;  // valid when identityRow
};

// Narrow explicit provisioning contract. Validates ONLY the schema15 identity/lease/ticket schema objects,
// raw identity row and DB-clock authority counts, not every application table or unrelated extension.
struct IdentityV15Report {
    DbState state;
    int64_t activeLeases = -1, transfersInFlight = -1;
};
// Caller owns an existing transaction/snapshot; no BEGIN/COMMIT/ROLLBACK or journal-mode change here.
// Requires the actual handle/path's held EXCLUSIVE lock. Ok = empty identity, AlreadyMigrated = exact id;
// all other results refuse. Same implementation is called inside strict WriteIdentity's BEGIN IMMEDIATE.
OfflineStatus ValidateIdentityV15InTx(Database& db, const std::string& path, const deploy::FileDeployLock& lock,
                                    const std::string& expectedId, IdentityV15Report* report = nullptr);

// 1. Raw open: no create, no migration, no journal-mode change. On Ok `out` is set.
OfflineStatus OpenOffline(const std::string& path, const deploy::FileDeployLock& lock, std::unique_ptr<Database>& out);
// Adaptive WAL-aware read-only maintenance handle under the held EXCLUSIVE lock and stop-all-writers assumption:
// clean/zero WAL uses immutable main-file reads (no SQLite-created empty WAL); nonempty WAL is actually read.
// Journal presence/stat errors/nonregular sidecars refuse. SHM coordination is permitted for nonempty WAL.
// Canonical sidecar state is recorded; caller must verify it AFTER its actual snapshot, not only after lazy open.
OfflineStatus OpenOfflineReadOnly(const std::string& path, const deploy::FileDeployLock& lock,
                                 std::unique_ptr<Database>& out);
// Checks recorded canonical WAL presence/size/mtime and journal absence after the caller's snapshot.
// Observed change -> Io. This is not atomic protection against uncooperative writers. A handle not created by
// adaptive OpenOfflineReadOnly has no token and returns Ok as a documented SKIP of this check, not read proof.
OfflineStatus VerifyOfflineReadOnlySnapshot(Database& db, const std::string& path,
                                          const deploy::FileDeployLock& lock);
// 1b. C3f: TRUE read-only open (SQLITE_OPEN_READONLY, URI mode=ro&immutable=1: no lock, no -wal/-shm, no write) of
//     a file nobody else writes, e.g. a just-written backup verified under its own exclusive lock. On Ok `out` is set.
OfflineStatus OpenOfflineReadOnlyImmutable(const std::string& path, const deploy::FileDeployLock& lock,
                                           std::unique_ptr<Database>& out);
// 2. Read schema version + identity in one read transaction.
OfflineStatus ReadState(Database& db, const std::string& path, const deploy::FileDeployLock& lock, DbState& out);
// Read-only approved profile + canonical v16 contract validation on the held maintenance handle/lock.
OfflineStatus VerifyExp16(Database& db, const std::string& path, const deploy::FileDeployLock& lock);
// 3. Atomic 14 -> 15: ONE BEGIN IMMEDIATE transaction runs the 14->15 migration (creates mmo_db_identity), inserts
//    the identity row (unless an equal row already exists from local-init), sets user_version = 15, commits, then
//    wal_checkpoint(TRUNCATE). Any failure rolls back completely (schema stays 14, no identity row).
OfflineStatus MigrateV14ToV15(Database& db, const std::string& path, const deploy::FileDeployLock& lock,
                              const std::string& id, const std::string& createdBy);
// 3b. Schema16 step B: atomic 15 -> 16 (EXP64). Same lock + handle checks as MigrateV14ToV15. Requires an approved
//     identity row at 15. With foreign_keys OFF on this connection (set before BEGIN, restored after), ONE BEGIN
//     IMMEDIATE transaction runs: (0) refuse (Exp16Refused) if any character lease is active (expires_db_ms > DB
//     now; never modified here) or any transfer ticket is in flight (claimed, or issued and unexpired by the DB
//     clock); (1) the v16 DDL; (2) a fresh scan of characters planned by Exp16Migration::PlanAll
//     with the independently re-checked approved curves (any error, non-integer column, duplicate id, negative
//     data_version -> refuse all); (3) per changed row UPDATE .. WHERE id AND level AND exp AND data_version, with
//     data_version + 1 on EVERY character (curve 15 -> 16 is itself a canonical state change, so every pre-upgrade
//     snapshot becomes stale; data_version = INT64_MAX on any row refuses the batch), changes() == 1 asserted;
//     (4) one audit row per character and the profile row; foreign_key_check must be empty; (5) user_version = 16.
//     Then COMMIT, restore foreign_keys = ON, wal_checkpoint(TRUNCATE).
//     Outcomes: any status other than Ok / CommittedCleanupFailed / AlreadyMigrated means nothing was committed (the
//     file stays at 15). CommittedCleanupFailed: the upgrade IS committed (file at 16) but the connection could not be
//     restored; discard the handle. Version 16 with a profile -> AlreadyMigrated.
//     backupSha256 CONTRACT: REQUIRED, exactly 64 lowercase hex = the SHA-256 of a backup of THIS v15 file that the
//     CALLER has already written and verified (e.g. re-hashed after a read-only reopen). This function records it in
//     mmo_exp_profile.backup_sha256 but cannot verify it; empty / malformed -> InvalidId. Only InitFresh(16) (no prior
//     data) stores NULL.
struct Exp16UpgradeReport {
    std::size_t rows = 0;     // characters scanned
    std::size_t changed = 0;  // rows whose exp value changed (every row's data_version is bumped)
    std::vector<Exp16Migration::RowError> planErrors;  // Exp16Migration refusals (input order = id order)
    std::string detail;       // human-readable reason of a refusal
    // R-28: with ExpiredClaimOptions::invalidateExpiredClaims, the transfer ids (lowercase hex) set 1 -> 3 in the
    // migration transaction (meaningful only when the call returned Ok / CommittedCleanupFailed) and the policy summary.
    std::vector<std::string> invalidatedClaims;
    std::string claimSummary;
};
OfflineStatus MigrateV15ToV16(Database& db, const std::string& path, const deploy::FileDeployLock& lock,
                              const std::string& migratedBy, const std::string& backupSha256,
                              Exp16UpgradeReport* report = nullptr,
                              const claims::ExpiredClaimOptions& claimOptions = claims::ExpiredClaimOptions{});
// 4. Fresh init: the file must NOT exist. Creates it, migrates 0 -> version (14, 15 or 16) in ONE transaction, sets WAL.
//    version 16: the 0 -> 15 steps, then the same v16 DDL + profile row as MigrateV15ToV16 (foreign_keys OFF).
//    version 15: identity must be Exact (row written in the same transaction). version 14: Exact writes the table +
//    row in the same transaction; Legacy leaves no identity table (a legacy dev DB). On Ok `out` is set.
OfflineStatus InitFresh(const std::string& path, const deploy::FileDeployLock& lock, int version,
                        const DbIdentity& identity, const std::string& createdBy, std::unique_ptr<Database>& out);
// Internal: write the identity row (creating the table + triggers if absent) on an existing DB at schema 14 or 15
// that has NO row yet, in one BEGIN IMMEDIATE transaction. Used by InitFresh / MigrateV14ToV15 and for an operator
// assigning an id to a legacy 14 DB.
enum class IdentityWritePolicy { LegacyDefault, QuiescentExistingV15 };
OfflineStatus WriteIdentity(Database& db, const std::string& path, const deploy::FileDeployLock& lock,
                            const std::string& id, const std::string& createdBy,
                            IdentityWritePolicy policy = IdentityWritePolicy::LegacyDefault);

// 3c. Schema17 (party award): atomic, ADDITIVE 16 -> 17. Same lock + handle checks as MigrateV15ToV16. Requires a
//     genuine v16 (VerifyExp16 rules: identity row, approved profile, canonical v16 contract, characters on curve 16).
//     ONE BEGIN IMMEDIATE transaction: v17 DDL (three new tables + immutability triggers; no existing table, column or
//     row is changed), the mmo_party17 marker row with backupSha256, user_version = 17, then COMMIT and
//     wal_checkpoint(TRUNCATE). backupSha256: REQUIRED 64 lowercase hex of a verified backup of THIS v16 file (the
//     caller writes and verifies it; see Party17Upgrade.h). Rerun on a genuine v17 -> AlreadyMigrated (read-only);
//     a v17 tag whose contract/marker differs -> WrongVersion. Any other status: nothing committed (file stays 16).
OfflineStatus MigrateV16ToV17(Database& db, const std::string& path, const deploy::FileDeployLock& lock,
                              const std::string& migratedBy, const std::string& backupSha256, std::string* detail = nullptr,
                              const claims::ExpiredClaimOptions& claimOptions = claims::ExpiredClaimOptions{},
                              std::vector<std::string>* invalidatedClaims = nullptr);

// R-28 option (b), shared by both offline upgrades (default OFF: without the opt-in both keep the old gate, where any
// claimed ticket refuses). With claimOptions.invalidateExpiredClaims, the gate inside the SAME IMMEDIATE migration
// transaction reads the DB clock once, gathers every claimed ticket with its character's lease row, live lease and
// live issued counts, and applies claims::Evaluate: Integrity -> ClaimIntegrity, Blocked -> ActiveLeases /
// TransfersInFlight (MigrateV15ToV16 reports these as Exp16Refused, like before), Eligible -> UPDATE state 1 -> 3,
// ended_db_ms = that DB now, affected == 1 per ticket, then the full old gate must pass. Only then the schema DDL runs;
// ticket writes and the migration commit or roll back together. A rerun at the target schema returns AlreadyMigrated
// before the gate (no ticket write).
// Read-only twin for the CLI pre-check / dry run: the same gathering + Evaluate in one read transaction (ROLLBACK).
OfflineStatus InspectExpiredClaims(Database& db, const std::string& path, const deploy::FileDeployLock& lock,
                                   claims::Input& in, claims::Plan& plan);
// Read-only genuine-v17 check on the held maintenance handle/lock: Ok, WrongVersion, or a lock/handle/Io status.
OfflineStatus VerifyParty17(Database& db, const std::string& path, const deploy::FileDeployLock& lock);

namespace exp16 {
// Pure parts of MigrateV15ToV16 (no DB), exposed for tests.
struct ScannedRow {
    int64_t id = 0, level = 0, exp = 0, dataVersion = 0;
    bool allInteger = true;  // typeof(id/level/exp/data_version) were all 'integer'
};
struct UpgradePlan {
    std::vector<Exp16Migration::RowPlan> plans;  // input order; empty when !ok
    std::vector<int64_t> oldDataVersion;         // parallel to plans
    std::vector<Exp16Migration::RowError> planErrors;
    std::size_t changed = 0;  // rows whose exp value changes (data_version is bumped on every row)
    bool ok = false;
    std::string detail;
};
// Independent check of the two curves against the approved profile: max levels 100 / 1000, legacy capped flag, and
// the SHA-256 of their big-endian thresholds equal to the constants pinned in the v16 DDL. Also re-derives every
// cubic threshold as 10*L^3. false + why on any difference.
bool ApprovedCurves(const ExperienceProgressionRules::Curve& oldCurve, const ExperienceProgressionRules::Curve& newCurve,
                    std::string& why);
// Validates the scan (integer types, unique ids, data_version in 0..INT64_MAX-1 on every row) and runs PlanAll.
UpgradePlan PlanUpgrade(const std::vector<ScannedRow>& rows, const ExperienceProgressionRules::Curve& oldCurve,
                        const ExperienceProgressionRules::Curve& newCurve);
// TEST ONLY fault injection for MigrateV15ToV16 (process-global, reset to None after it fires once).
// AfterClaimInvalidation (R-28, appended): after the opted-in ticket UPDATEs, before the schema DDL / COMMIT; fires in
// BOTH MigrateV15ToV16 and MigrateV16ToV17 (shared gate).
enum class Fault : uint8_t { None, AfterDdl, AfterRows, BeforeCommit, AfterCommitCleanup, AfterClaimInvalidation };
void SetFaultForTest(Fault f, std::size_t afterRows = 0);
}  // namespace exp16

}  // namespace offline

}  // namespace mmo::persist
