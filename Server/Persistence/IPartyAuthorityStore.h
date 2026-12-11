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
#include "../Core/PartyAuthorityV15Model.h"  // v15 DTO and row types only (the model itself is never linked here)

#include <array>
#include <string>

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
    // v15 phase 3 C1 (appended): the per-transaction cap guard of the store's handle refused (schema version or db
    // identity changed behind it). NOT a domain result and not retryable on this handle: nothing was written.
    OwnershipLost,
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

// ---------------------------------------------------------------------------------------------------------------
// Schema v15: peer-authorized DAL (.claude/proposals/peer-auth-dal-v15-R5.1.md, "R5.1"). The DTOs are the ones of
// the pure reference model (Server/Core/PartyAuthorityV15Model.h); only the types are shared, never the code.
namespace v15 = partyauth::v15;
using v15::ActorBinding;
using v15::BoundGrant;
using v15::BoundGrantDecision;
using v15::BoundGrantParty;
using v15::IElectionEntropy;
using v15::MutationAuth;
using v15::PeerIdentity;
using v15::PresenceClaim;
using v15::PresenceReceipt;
using v15::ReleaseMode;
using v15::SweepReport;
using TransferId16 = std::array<uint8_t, 16>;  // = persist::TransferId / persist::TransferAttempt

// Production election entropy: the OS CSPRNG (Linux getrandom, Windows BCryptGenRandom with the system RNG).
class OsElectionEntropy final : public IElectionEntropy {
public:
    bool Next64(uint64_t& out) override;
};

// Composite (R5.1 s3.4): runs on the party store's own connection, which must be the connection/file that also
// holds characters, character_leases, transfer_tickets and the registry tables (one backend). Fixture/store form.
class IPartyGameComposite {
public:
    virtual ~IPartyGameComposite() = default;
    virtual PaResult<PresenceReceipt> FinalizeLoginWithPresence(const PresenceClaim& c) = 0;                     // s5.2
    virtual PaResult<PresenceReceipt> FinalizeTransferWithPresence(PeerIdentity map, const TransferId16& transferId,
                                                                   const TransferId16& attempt,
                                                                   const v15::TransferFence& fence,
                                                                   uint64_t sessionGeneration) = 0;            // s5.3
    virtual PaResult<partyauth::Outcome> ReleasePresenceAndLease(const MutationAuth& binding, ReleaseMode mode) = 0;  // s9.2
    virtual PaResult<SweepReport> SweepExpiredBindings(PeerIdentity map, uint32_t limit) = 0;                       // s9.6
};

// The v15 API is a separate interface (its MutationAuth overloads would be ambiguous with the v14 RequestIdentity
// ones for braced arguments). The stores implement both; production code uses only IPartyAuthorityV15.
class IPartyAuthorityV15 : public IPartyGameComposite {
public:
    // ---- v15 peer-authorized API (R5.1 s3.3, s5). Every call is one transaction with the lock order of R5.1 s8.
    virtual PaResult<partyauth::Outcome> Create(const MutationAuth& a, uint64_t expectedGeneration) = 0;
    virtual PaResult<partyauth::Outcome> Invite(const MutationAuth& a, uint64_t expectedGeneration, partyauth::CharId target) = 0;
    virtual PaResult<partyauth::Outcome> Accept(const MutationAuth& a, uint64_t expectedGeneration, uint64_t inviteId) = 0;
    virtual PaResult<partyauth::Outcome> Decline(const MutationAuth& a, uint64_t expectedGeneration, uint64_t inviteId) = 0;
    virtual PaResult<partyauth::Outcome> Leave(const MutationAuth& a, uint64_t expectedGeneration) = 0;
    virtual PaResult<partyauth::Outcome> Kick(const MutationAuth& a, uint64_t expectedGeneration, partyauth::CharId target) = 0;
    virtual PaResult<partyauth::Outcome> Delegate(const MutationAuth& a, uint64_t expectedGeneration, partyauth::CharId target) = 0;
    // Store-only form of the login finalize (identical to FinalizeLoginWithPresence: same connection, same tables).
    virtual PaResult<PresenceReceipt> FinalizeLoginPresence(const PresenceClaim& c) = 0;
    virtual PaResult<partyauth::Outcome> RecordLogoutIntent(const MutationAuth& a) = 0;  // s9.2.1
    virtual PaResult<BoundGrantDecision> AuthorizeGrant(PeerIdentity social, partyauth::CharId sender,
                                                        partyauth::CharId recipient) = 0;
    virtual PaResult<partyauth::Result> AuthorizeBoundDelivery(PeerIdentity social, const BoundGrant& g) = 0;

    // v15 configuration (fixture-replaceable): election entropy (nullptr = OS CSPRNG) and the offline grace
    // (partyOfflineGraceMs, clamped to 1..300000, default 300000).
    virtual void SetElectionEntropy(IElectionEntropy* e) = 0;
    virtual void SetGraceMs(int64_t ms) = 0;
    // v15 FIXTURES ONLY: complete stored state in the model's shape (transfer ids must be fixture ids: 8 zero bytes
    // then the big-endian u64 key, else false); a hook run before every FC/FR clock read (it may move the test
    // clock); a hook run after the unlocked plan read of every planner-set attempt (attempt 0..2); the attempts used
    // by the last planner-set op; a trace of every lock statement (level 1..6, key, SQL text).
    virtual bool SnapshotV15ForTest(v15::State& out) = 0;
    virtual void SetPreFinalCheckHookForTests(std::function<void()> h) = 0;
    virtual void SetPlanHookForTests(std::function<void(int)> h) = 0;
    virtual int LastAttemptsForTest() const = 0;
    virtual void SetLockTraceForTests(std::function<void(int level, int64_t key, const std::string& sql)> h) = 0;
    // The shared fixture clock (same hook as IPartyAuthorityStore::SetClockForTests).
    virtual void SetClockForTestsV15(std::function<int64_t()> clock) = 0;
};

class IPartyAuthorityStore {
public:
    virtual ~IPartyAuthorityStore() = default;

    // ---- v14 API: FIXTURE / SNAPSHOT section since v15 (R5.1 s3.3). Production code must not call the v14
    // mutations, FinalizePresence, AuthorizeDelivery or CurrentGrant. On a v15 database they keep the v14 rules with
    // the dedupe key column presence_seq holding the v14 sessionGeneration; FinalizePresence writes an online row
    // with presence_seq = session_gen = sessionGeneration and the placeholder lease_epoch 1 (refuses node or boot 0
    // with InvalidId: an online v15 row needs a binding). Never mix v14 fixture calls and v15 calls on one character.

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
