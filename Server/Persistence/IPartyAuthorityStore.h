#pragma once
// Backend-neutral persistence of the cross-map party authority (owner: Claude lane). Schema v14.
// Design: docs/design/cross-map-party-design.md. Rules: Server/Core/PartyAuthorityCore.h (namespace
// mmo::core::partyauth) -- every mutation here runs EXACTLY those rules (result codes, check order, dedupe keyed by
// actor + sessionGeneration + requestId with the current and previous session tables, presence monotonicity,
// AuthorizeDelivery exact match) inside ONE database transaction, and returns the same Result and Outcome fields.
// Shared engine: PartyAuthorityStoreCommon.h. Backends: PartyAuthorityStore (SQLite), PgPartyAuthorityStore (PG).
//
// Transactions
//   Every mutation (the seven ops and FinalizePresence) is one write transaction that first takes the single
//   authority writer lock: SQLite BEGIN IMMEDIATE (file write lock); PG SELECT ... FROM party_auth_counters
//   WHERE id = 1 FOR UPDATE (one row lock, always taken first, so no lock cycle and no serialization retry exists).
//   Every party row write is additionally a generation CAS (UPDATE/DELETE ... WHERE generation = old, exactly one
//   row or the transaction aborts with Io). The dedupe row and the high-water are written in the same transaction
//   as the state change, so an exact replay returns the stored Outcome (replayed = true) and changes nothing, also
//   after the store or the process is reopened.
//   Any failed statement, constraint violation, lock timeout, unexpected affected-row count of a mandatory write
//   (every mandatory INSERT/UPDATE/DELETE/upsert must affect exactly the expected rows; a silently skipped row is a
//   failure) or a COMMIT that is definitely refused returns StoreStatus::Io and the whole transaction is rolled back:
//   no membership, invite, presence, dedupe row or id counter changes.
//   An UNKNOWN commit outcome (e.g. the connection drops after COMMIT was sent; see PgConn Tx) also returns Io, but
//   then Io means "not confirmed": the transaction may or may not have been applied. The caller MUST retry with the
//   SAME RequestIdentity, never a new one; the durable receipt then converges it (a replay returns the stored
//   Outcome with replayed = true, otherwise the request executes once). FinalizePresence has no receipt: after an
//   unconfirmed Io, PresenceOf() tells whether the presence was applied (a same-argument retry of an applied one
//   answers StaleSession). Io is never reported as a business Result, and a business Result is only returned after its
//   transaction committed.
//   Reads (AuthorizeDelivery, PartyOf, ...) run in one read transaction (SQLite deferred BEGIN, PG REPEATABLE READ
//   READ ONLY), so a multi-row answer is one consistent snapshot of committed state.
//
// Time: Invite/Accept/Decline take no caller time. `now` is the DATABASE clock read inside the operation's
//   transaction (SQLite unixepoch('subsec'), PG clock_timestamp(), in ms). Config::inviteTtlMs is clamped to
//   [kMinInviteTtlMs, kMaxInviteTtlMs]; Invite refuses now < 0 or now + ttl > INT64_MAX with InvalidTime; expiry is
//   now >= expiresAt -- the pure module's bounds. SetClockForTests is a FIXTURE hook only (never set in production):
//   it replaces the DB clock reading of these three ops so tests can hit exact millisecond boundaries.
//
// Session fencing: an old session's request that is already recorded is answered from its dedupe row (read-only,
//   nothing changes); any request of an old session that was never recorded is StaleSession and never runs.
//   FinalizePresence keeps the dedupe tables of exactly the new and the immediately previous session.
#include "../Core/PartyAuthorityCore.h"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <vector>

namespace mmo::store {

namespace partyauth = mmo::core::partyauth;

enum class StoreStatus : uint8_t {
    Ok,  // the value is the committed answer
    Io,  // not confirmed: rolled back on a statement/row-count error or refused COMMIT; possibly applied if the COMMIT
         // outcome is unknown. Always retry with the SAME RequestIdentity (the durable receipt converges it).
};

template <typename T> struct PaResult {
    StoreStatus status = StoreStatus::Io;
    T value{};
    bool ok() const { return status == StoreStatus::Ok; }
};

// Full observable state (tests, differential comparison, operator tools). Not for the hot path.
struct PartyAuthoritySnapshot {
    std::map<partyauth::PartyId, partyauth::Party> parties;
    std::map<partyauth::CharId, partyauth::PendingInvite> invites;  // keyed by target
    std::map<partyauth::CharId, partyauth::Presence> presences;
    partyauth::PartyId nextPartyId = 0;  // 0 = exhausted
    uint64_t nextInviteId = 0;           // 0 = exhausted
    uint64_t nextEpoch = 0;              // 0 = exhausted
    bool operator==(const PartyAuthoritySnapshot& o) const
    {
        return parties == o.parties && invites == o.invites && presences == o.presences &&
               nextPartyId == o.nextPartyId && nextInviteId == o.nextInviteId && nextEpoch == o.nextEpoch;
    }
};

struct DedupeStats {
    std::size_t entries = 0;   // = PartyAuthorityCore::DedupeSize
    std::size_t sessions = 0;  // = PartyAuthorityCore::DedupeSessions
};

class IPartyAuthorityStore {
public:
    virtual ~IPartyAuthorityStore() = default;

    // Mutations: same arguments as PartyAuthorityCore minus nowMs (DB clock, see above).
    virtual PaResult<partyauth::Outcome> Create(partyauth::RequestIdentity rq, uint64_t expectedGeneration) = 0;
    virtual PaResult<partyauth::Outcome> Invite(partyauth::RequestIdentity rq, uint64_t expectedGeneration,
                                                partyauth::CharId target) = 0;
    virtual PaResult<partyauth::Outcome> Accept(partyauth::RequestIdentity rq, uint64_t expectedGeneration,
                                                uint64_t inviteId) = 0;
    virtual PaResult<partyauth::Outcome> Decline(partyauth::RequestIdentity rq, uint64_t expectedGeneration,
                                                 uint64_t inviteId) = 0;
    virtual PaResult<partyauth::Outcome> Leave(partyauth::RequestIdentity rq, uint64_t expectedGeneration) = 0;
    virtual PaResult<partyauth::Outcome> Kick(partyauth::RequestIdentity rq, uint64_t expectedGeneration,
                                              partyauth::CharId target) = 0;
    virtual PaResult<partyauth::Outcome> Delegate(partyauth::RequestIdentity rq, uint64_t expectedGeneration,
                                                  partyauth::CharId target) = 0;
    virtual PaResult<partyauth::Result> FinalizePresence(partyauth::CharId who, uint32_t node, uint64_t boot,
                                                         uint64_t sessionGeneration) = 0;

    // Consistent reads of committed state.
    virtual PaResult<partyauth::Result> AuthorizeDelivery(const partyauth::Grant& g) = 0;
    virtual PaResult<partyauth::Grant> CurrentGrant(partyauth::CharId sender, partyauth::CharId recipient) = 0;
    virtual PaResult<partyauth::PartyId> PartyOf(partyauth::CharId id) = 0;                        // 0 if none
    virtual PaResult<std::optional<partyauth::Party>> FindParty(partyauth::PartyId p) = 0;
    virtual PaResult<std::optional<partyauth::Presence>> PresenceOf(partyauth::CharId id) = 0;
    virtual PaResult<std::optional<partyauth::PendingInvite>> InviteFor(partyauth::CharId target) = 0;
    virtual PaResult<PartyAuthoritySnapshot> Snapshot() = 0;
    virtual PaResult<DedupeStats> Dedupe(partyauth::CharId actor) = 0;

    // FIXTURES ONLY (never used by production code).
    virtual void SetClockForTests(std::function<int64_t()> clock) = 0;  // empty = DB clock (default)
    virtual bool SetCountersForTest(partyauth::PartyId nextPartyId, uint64_t nextInviteId, uint64_t nextEpoch) = 0;
    virtual bool SetGenerationForTest(partyauth::PartyId p, uint64_t generation) = 0;

    const partyauth::Config& GetConfig() const { return cfg_; }

protected:
    explicit IPartyAuthorityStore(partyauth::Config cfg) : cfg_(Sanitize(cfg)) {}
    // Same clamp as PartyAuthorityCore::Sanitize.
    static partyauth::Config Sanitize(partyauth::Config c)
    {
        if (c.inviteTtlMs < partyauth::kMinInviteTtlMs) c.inviteTtlMs = partyauth::kMinInviteTtlMs;
        if (c.inviteTtlMs > partyauth::kMaxInviteTtlMs) c.inviteTtlMs = partyauth::kMaxInviteTtlMs;
        return c;
    }
    partyauth::Config cfg_;
};

}  // namespace mmo::store
