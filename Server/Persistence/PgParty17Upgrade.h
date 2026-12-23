#pragma once
// Schema17 (party award): explicit, ADDITIVE PostgreSQL upgrade 16 -> 17. The only path to 17; ApplyPgSchema,
// ApplyPgSchemaUpTo, OpenCappedPg and PgWorldStore::Open never reach it. Same binding / locking discipline as
// UpgradePgSchemaExplicit(session, 16) (PgExp16Upgrade.h): EXCLUSIVE DeploymentSession, VerifyBinding, session-level
// schema serializer S before BEGIN, ONE SERIALIZABLE transaction whose first statement is LOCK TABLE, binding /
// deploy-lock / identity re-checks inside it, version exactly 16 with the genuine v16 contract
// (ValidatePgExp16SchemaInTx), then the party17 DDL (three new tables, nothing existing changes), the marker row
// (backup_evidence = 'pg-operator-confirmed': the operator's statement only, no digest is claimed), version 17, and
// ValidatePgParty17SchemaInTx before COMMIT. Rerun on a genuine 17: refused WrongVersion with alreadyVerified = true.
// Lost COMMIT acknowledgement: read-only re-probe (17 + marker -> Committed; 16 + no marker -> NotCommitted).
// Operational rule (approved defaults): restore the pre-upgrade backup only before reopening; afterwards fix forward.
#include "PgCappedOpen.h"
#include "PgExp16Upgrade.h"

#include <string>
#include <vector>

namespace mmo::store {

struct PgParty17Report {
    PgExp16Outcome outcome = PgExp16Outcome::NotCommitted;
    int fromVersion = -1;
    bool alreadyVerified = false;     // fromVersion 17: the full v17 contract verified read-only
    bool connectionPoisoned = false;  // session S state uncertain; the connection was Poison()ed
    bool committedByReprobe = false;
    bool refusedInFlight = false;     // the quiescence gate refused (active lease / ticket in flight); not committed
    bool claimIntegrity = false;      // R-28 opt-in: integrity refusal (missing/mismatching lease, fence or metadata)
    std::vector<std::string> invalidatedClaims;  // R-28: ids set 1 -> 3 (meaningful when outcome == Committed)
    std::string claimSummary;
    // R-28 opt-in diagnostics: every claimed id the gate read (kept on refusal / rollback, unlike invalidatedClaims).
    bool claimsScanned = false;
    std::vector<std::string> claimedTickets;
};

// claimOptions: R-28 option (b), same contract as UpgradePgSchemaExplicit (PgExp16Upgrade.h); default OFF.
bool UpgradePgParty17Explicit(persist::DeploymentSession& session, bool operatorConfirmedBackup, PgParty17Report& report,
                              std::string& error,
                              const persist::claims::ExpiredClaimOptions& claimOptions = persist::claims::ExpiredClaimOptions{});

}  // namespace mmo::store
