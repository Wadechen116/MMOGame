#pragma once
// Schema16 step C (build-reports/schema16-plan/plan.md, Revision 1): explicit PostgreSQL upgrade v15 -> v16 (EXP16).
//
// UpgradePgSchemaExplicit(session, 16, ...) is the ONLY path to schema 16. Binding and preconditions, all checked,
// every refusal sends no write:
//   - session: a persist::DeploymentSession acquired EXCLUSIVE for the target (its dedicated lock session holds
//     K = PgDeployLockKey(identity) at session level; servers hold K SHARED, so none can be running). The upgrade
//     connection is opened with BuildConninfo(target) and must pass VerifyBinding (same cluster/db/port as the lock
//     session, current_schemas(false) == search_path == [target schema], fixed timeouts). Inside the transaction the
//     schema binding is re-checked, and pg_locks must show K granted ExclusiveLock to the lock session's pid in this
//     database. Every relation the upgrade reads or writes is qualified with the target schema (DDL included).
//   - target identity: mmo_db_identity row == target identity (legacy target: no identity table).
//   - operatorConfirmedBackup: ONLY the operator's own statement that an external PostgreSQL backup exists. No digest
//     is computed, stored or claimed; mmo_exp_profile.backup_evidence = 'pg-operator-confirmed'.
//   - no active character lease (expires_db_ms > DB clock).
// Then: schema serializer S taken at SESSION level before BEGIN, then ONE SERIALIZABLE transaction whose first
// statement is LOCK TABLE (no snapshot) on the four schema-qualified tables, then binding re-check, version re-check (exactly 15), approved
// curves (pinned FNV-1a 64 + shape, independent of the planner), v16 DDL, read all characters, unique ids,
// Exp16Migration::PlanAll, every row updated WHERE id/level/exp/data_version with data_version + 1 (INT64 overflow
// refused), per-character audit, immutable profile row, constraint validation, version 16, COMMIT.
//
// Outcomes (PgExp16Report::outcome):
//   NotCommitted  - refused or failed BEFORE COMMIT was sent, or the server answered COMMIT with ROLLBACK: the
//                   database is unchanged (the transaction never committed).
//   Committed     - the server acknowledged COMMIT, or the acknowledgement was lost and a read-only re-probe on a
//                   fresh, re-bound connection (under the schema serializer lock) found version 16 + the profile row.
//   Unknown       - the COMMIT acknowledgement was lost AND the re-probe could not decide. Do NOT treat this as
//                   "not migrated": re-run the upgrade (it refuses with WrongVersion if v16 committed and is safe
//                   to retry if v15 remains) or inspect <schema>.mmo_schema_version / <schema>.mmo_exp_profile.
// NOT claimed: that SERIALIZABLE by itself catches every phantom / concurrent lease change. Safety rests on the
// exclusive deployment lock, S-before-BEGIN, and LOCK TABLE before the first snapshot; the concurrency behaviour is
// still to be accepted against real PostgreSQL (the PG concurrency tests are NOT TESTED until PG is reachable).
// Restore / rollback scope: restoring the pre-upgrade backup loses ALL later changes (characters, items, trades).
#include "Exp16Migration.h"
#include "Exp16Profile.h"
#include "ExpiredClaimPolicy.h"
#include "PgCappedOpen.h"
#include "PgConn.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace mmo::store {

enum class PgExp16Refusal {
    None, Config, BackupNotConfirmed, Binding, DeployLockNotHeld, IdentityMismatch, WrongVersion, ActiveLeases,
    CurveNotApproved, DuplicateId, BadRow, DataVersionOverflow, RowChanged, Io, UnknownCommit,
    TransfersInFlight,       // a claimed or issued-and-unexpired transfer ticket exists
    CommittedCleanupFailed,  // COMMITTED; the schema serializer release was uncertain -> connection poisoned
    ClaimIntegrity           // R-28 opt-in: claimed ticket with illegal metadata / missing or mismatching lease/fence
};
const char* ToString(PgExp16Refusal r);

enum class PgExp16Outcome { NotCommitted, Committed, Unknown };
const char* ToString(PgExp16Outcome o);

struct PgExp16Report {
    PgExp16Refusal why = PgExp16Refusal::Io;
    PgExp16Outcome outcome = PgExp16Outcome::NotCommitted;
    bool committedByReprobe = false;
    bool connectionPoisoned = false;  // S state became uncertain on the upgrade connection; it was Poison()ed  // Committed decided by the re-probe after a lost COMMIT acknowledgement
    int fromVersion = -1;
    // fromVersion 16 only: the full v16 contract (approved profile row, constraints, triggers, columns) verified
    // read-only in the same transaction / session S / deployment lock, then ROLLBACK + idle, clean serializer release
    // and a healthy deployment session confirmed. false = a v16 tag that is NOT verified genuine (reason in error).
    bool alreadyVerified = false;
    int64_t rows = 0;     // characters migrated
    int64_t atFull = 0;   // rows at 100% progress (kept at the same level)
    std::vector<Exp16Migration::RowError> rowErrors;  // BadRow: every refused row
    // R-28: transfer ids (lowercase hex) set 1 -> 3 in this transaction (meaningful when outcome == Committed) and the
    // claim policy summary (also on a refusal).
    std::vector<std::string> invalidatedClaims;
    std::string claimSummary;
    // R-28 opt-in diagnostics: every claimed id the gate read (kept on refusal / rollback, unlike invalidatedClaims).
    bool claimsScanned = false;
    std::vector<std::string> claimedTickets;
};

// toVersion must be kPgExp16SchemaVersion (16). Returns true iff outcome == Committed (why is None, or
// CommittedCleanupFailed when the post-commit serializer release was uncertain and the connection was poisoned).
// Any uncertain session-S state (acquire reply lost, unlock failed, early exit with a non-idle connection) poisons the
// connection (pg::Conn::Poison: PQfinish frees the session locks; the Conn is unusable for good). Also refused before
// any DDL: active character leases and transfer tickets in flight (claimed, or issued and unexpired).
//
// R-28 option (b): claimOptions default keeps the gate above unchanged. With invalidateExpiredClaims the gate (after the
// LOCK TABLE, in the SAME SERIALIZABLE transaction, one DB-clock reading) applies claims::Evaluate
// (ExpiredClaimPolicy.h): Blocked -> ActiveLeases / TransfersInFlight, Integrity -> ClaimIntegrity, Eligible -> UPDATE
// state 1 -> 3, ended_db_ms = that DB now, affected == 1 each, then the full old gate must pass; everything commits or
// rolls back with the migration. A lost COMMIT acknowledgement is re-probed for BOTH the schema marker AND the
// invalidated tickets (all 3 = committed, all still 1 = not committed, anything else = Unknown). No automatic retry or
// restore. The PG backup remains the operator's hash-only statement (not restore-proven).
bool UpgradePgSchemaExplicit(persist::DeploymentSession& session, int toVersion, bool operatorConfirmedBackup,
                             PgExp16Report& report, std::string& error,
                             const persist::claims::ExpiredClaimOptions& claimOptions = persist::claims::ExpiredClaimOptions{});
// Same, on a caller-supplied connection (tests: binding negatives). `c` must pass VerifyBinding against the session.
bool UpgradePgSchemaExplicitOnConn(pg::Conn& c, persist::DeploymentSession& session, int toVersion,
                                   bool operatorConfirmedBackup, PgExp16Report& report, std::string& error,
                                   const persist::claims::ExpiredClaimOptions& claimOptions = persist::claims::ExpiredClaimOptions{});

// Pure checks: Exp16Profile.h (Exp16CurveFnv64Hex, Exp16CurvesApproved, Exp16UniqueIds, the pinned digests).

namespace exp16_testing {
// TEST SEAMS ONLY; never set in production.
enum class Fault {
    None, AfterDdl, AfterFirstChunk, AfterAudit, AfterProfile, AfterFinalize, AfterVersion,
    CommitAckLost,        // COMMIT really sent and acknowledged, then reported as lost -> re-probe must find v16
    CommitLostNoCommit,   // ROLLBACK sent instead of COMMIT, reported as lost -> re-probe must find v15
    CommitLostNoProbe,    // like CommitAckLost, and the re-probe fails -> Unknown
    SessionSUnlockFails,  // every session-S unlock is treated as failed -> connection poisoned
    SessionSAcquireUncertain, // the session-S acquire reply is treated as lost -> connection poisoned, Io
    AfterClaimInvalidation    // R-28: after the opted-in ticket UPDATEs, before DDL / COMMIT (both 15->16 and 16->17)
};
void SetFault(Fault f);  // also resets FaultHits()
int FaultHits();         // times the armed fault point was reached since the last SetFault
void SetRowsHook(std::function<void(std::vector<Exp16Migration::Row>&)> hook);  // after the DB read
void SetCurveHook(std::function<void(ExperienceProgressionRules::Curve& oldCurve,
                                     ExperienceProgressionRules::Curve& newCurve)> hook);
void SetChunkRows(int n);
void SetBeforeCommitHook(std::function<void()> hook);  // runs after the version update, before COMMIT is sent
PgExp16Outcome RunReprobe(persist::DeploymentSession& session, std::string& detail);
// R-28: the same re-probe, additionally requiring the given transfer ids (lowercase hex) to be all state 3 (Committed)
// or all state 1 (NotCommitted); a mix -> Unknown.
PgExp16Outcome RunReprobeWithTickets(persist::DeploymentSession& session, const std::vector<std::string>& ids, std::string& detail);  // rows per UPDATE/INSERT chunk (default 2000)
}  // namespace exp16_testing


}  // namespace mmo::store
