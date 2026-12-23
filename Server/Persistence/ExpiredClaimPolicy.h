#pragma once
// R-28 option (b): explicit opt-in invalidation of stranded claimed transfer tickets inside the offline schema
// upgrades (SQLite + PostgreSQL, 15 -> 16 and 16 -> 17). Contract: build-reports/r28-quiescence-design-20261223/
// DECISION-ADDENDUM.md (agreed with Codex). Pure, DB-agnostic evaluation; every backend gathers the same inputs inside
// its final locked migration transaction with ONE DB-clock reading (`nowDbMs`) and asks Evaluate() for the verdict.
//
// Default: ExpiredClaimOptions::invalidateExpiredClaims == false and the upgrades keep their old gate unchanged (any
// claimed ticket -> refused in flight, exit 20). Only with the operator flag --invalidate-expired-claims:
//   Global blockers (whole operation refused, verdict Blocked -> exit 20, nothing written):
//     - any live character lease anywhere (expires_db_ms > now);
//     - any live issued ticket (state 0, expires_db_ms > now).
//   Per claimed (state 1) ticket:
//     - Integrity (verdict Integrity -> exit 50, nothing written; no guessing): illegal claim metadata (claim_attempt
//       missing / not 16 bytes, claim_epoch < 1, claimed_db_ms <= 0, finalize_by_db_ms <= 0 or < claimed_db_ms,
//       expires_db_ms <= 0), or no lease row for the character, or a lease row whose owner_node / owner_boot / epoch
//       differ from the claim's fence (claim_node / claim_boot / claim_epoch).
//     - Blocker (verdict Blocked -> exit 20): original ticket TTL not passed (expires_db_ms > now), finalize_by not
//       passed (finalize_by_db_ms > now), or the matching claim lease still live (expires_db_ms > now). Expired or
//       released (expires_db_ms == 0) matching leases are fine.
//   Integrity outranks Blocked; a single bad ticket refuses the whole set (mixed eligible + ineligible: no write).
//   Eligible: every claimed ticket passes and no global blocker -> the ONLY write is
//     UPDATE transfer_tickets SET state = 3, ended_db_ms = now WHERE transfer_id = ? AND state = 1   (affected == 1)
//   in the SAME transaction as the schema migration; leases, characters, receipts, party/presence rows and every other
//   ticket column stay as they are. Both the GameStore FinalizeTransferClaim (needs a live claim fence, no finalize_by
//   check) and PartyAuthority FinalizeTransferWithPresence (finalize_by + presence) are already impossible for an
//   eligible ticket: its matching lease is not live AND finalize_by has passed.
#include <cstdint>
#include <string>
#include <vector>

namespace mmo::persist::claims {

struct ExpiredClaimOptions {
    bool invalidateExpiredClaims = false;  // operator flag --invalidate-expired-claims; default keeps the old gate
};

struct ClaimedTicket {
    std::string transferIdHex;  // lowercase hex of the 16-byte transfer_id (report / UPDATE key)
    int64_t characterId = 0;
    int64_t expiresDbMs = 0, finalizeByDbMs = 0, claimedDbMs = 0;
    bool attemptOk = false;  // claim_attempt IS NOT NULL AND length 16
    int64_t claimNode = 0, claimBoot = 0, claimEpoch = 0;
    bool leaseExists = false;
    int64_t leaseNode = 0, leaseBoot = 0, leaseEpoch = 0, leaseExpiresDbMs = 0;
};

struct Input {
    int64_t nowDbMs = 0;         // ONE DB-clock reading inside the final locked transaction
    int64_t liveLeases = 0;      // count(character_leases WHERE expires_db_ms > now)
    int64_t liveIssued = 0;      // count(transfer_tickets WHERE state = 0 AND expires_db_ms > now)
    std::vector<ClaimedTicket> claimed;  // every state 1 row (LEFT JOIN its character's lease row)
};

enum class Verdict {
    Clean,      // no claimed ticket and no global blocker: the normal gate passes, nothing to invalidate
    Eligible,   // >= 1 claimed ticket, all eligible, no blocker: invalidate exactly `eligible`
    Blocked,    // a live lease / live issued ticket / a claimed ticket inside a deadline or with a live claim lease: 20
    Integrity,  // illegal metadata or a missing / mismatching claim lease or fence: 50 (never guessed)
};
const char* ToString(Verdict v);

struct Plan {
    Verdict verdict = Verdict::Integrity;
    std::vector<std::size_t> eligible;    // indexes into Input::claimed
    std::vector<std::string> blockers;    // human-readable, one per reason
    std::vector<std::string> integrity;   // human-readable, one per reason
    std::string Summary(const Input& in) const;  // counts + every eligible id + every blocker / integrity reason
};

Plan Evaluate(const Input& in);

// Operator diagnostics shared by both upgrade CLIs: every claimed id of one gathered input, and the exact-ID console line
// "  expired-claim ticket ids <label>: <n> [id,id]" (sorted; "0 []" when the set is empty).
std::vector<std::string> ClaimedIds(const Input& in);
std::string TicketIdLine(const char* label, std::vector<std::string> ids);

}  // namespace mmo::persist::claims
