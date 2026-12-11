#pragma once
// Shared engine of the party authority stores (owner: Claude lane). Contract: IPartyAuthorityStore.h.
// The engine runs the PartyAuthorityCore rules statement by statement against one open backend transaction
// (detail::PartyTx). A backend implements only the primitive row operations; every primitive returns false on any
// statement error, which the engine turns into StoreStatus::Io (the transaction is then rolled back by the PartyTx
// destructor, never committed).
//
// Values: u64 quantities (generation, epoch, inviteId, sessionGeneration, requestId, boot) are stored bit-cast in
// signed 64-bit columns; all ordering comparisons on them are done here in C++ on the u64 value, never in SQL.
#include "IPartyAuthorityStore.h"

#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace mmo::store::detail {

struct PaCounters {
    partyauth::PartyId nextParty = 1;  // 0 = exhausted
    uint64_t nextInvite = 1;           // 0 = exhausted
    uint64_t nextEpoch = 1;            // 0 = exhausted
};

struct PaDedupeRow {
    partyauth::RequestBody body;
    partyauth::Outcome outcome;
};

// v15 L1 row: registry_nodes (locked FOR SHARE) and its policy (plain read, separate statement, F29).
struct PaNodeRow {
    bool reg = false, pol = false;
    v15::RegistryRow r;
    v15::PolicyRow p;
};
// v15 L4 row: one transfer ticket of a planned character.
struct PaTicket {
    TransferId16 id{};
    v15::TicketRow row;
    TransferId16 attempt{};
    bool hasAttempt = false;
};

// One open transaction. Destruction without a successful Commit() rolls everything back.
class PartyTx {
public:
    virtual ~PartyTx() = default;
    virtual bool Commit() = 0;
    virtual bool NowMs(int64_t& out) = 0;  // DB clock, ms

    virtual bool LoadCounters(PaCounters& c) = 0;
    virtual bool SaveCounters(const PaCounters& c) = 0;

    virtual bool PartyOf(partyauth::CharId id, partyauth::PartyId& out) = 0;  // 0 if none
    virtual bool LoadParty(partyauth::PartyId p, bool& found, partyauth::Party& out) = 0;
    // Party row + its member rows (positions 0..n-1 in vector order).
    virtual bool InsertParty(partyauth::PartyId p, const partyauth::Party& x) = 0;
    // Generation CAS: false unless exactly one row had generation == expectedGen. Rewrites the member rows.
    virtual bool UpdateParty(partyauth::PartyId p, uint64_t expectedGen, const partyauth::Party& x) = 0;
    // Generation CAS: deletes the member rows and the party row.
    virtual bool DeleteParty(partyauth::PartyId p, uint64_t expectedGen) = 0;
    virtual bool CountParties(uint64_t& out) = 0;

    virtual bool InviteFor(partyauth::CharId target, bool& found, partyauth::PendingInvite& out) = 0;
    virtual bool InsertInvite(const partyauth::PendingInvite& v) = 0;
    virtual bool DeleteInvite(partyauth::CharId target) = 0;  // exactly one row, else false
    virtual bool CountInvites(uint64_t& out) = 0;
    virtual bool CountLiveInvites(int64_t now, uint64_t& out) = 0;                           // now < expiresAt
    virtual bool ExpiredInvites(int64_t now, std::vector<partyauth::PendingInvite>& out) = 0;  // ORDER BY target
    // Invites of party p or targeting `joined` that violate the invariant (inviter not the leader of its party,
    // target in a party, target == inviter), ORDER BY target.
    virtual bool BrokenInvites(partyauth::PartyId p, partyauth::CharId joined,
                               std::vector<partyauth::PendingInvite>& out) = 0;

    virtual bool LoadPresence(partyauth::CharId id, bool& found, partyauth::Presence& out) = 0;
    virtual bool SavePresence(partyauth::CharId id, const partyauth::Presence& p) = 0;  // upsert

    virtual bool FindRequest(const partyauth::RequestIdentity& rq, bool& found, PaDedupeRow& out) = 0;
    virtual bool HighWater(partyauth::CharId actor, uint64_t session, uint64_t& out) = 0;  // 0 if no table
    // Upserts the (actor, session) table with high_water = rq.requestId and inserts the request row.
    virtual bool SaveRequest(const partyauth::RequestIdentity& rq, const PaDedupeRow& row) = 0;
    virtual bool RequestIds(partyauth::CharId actor, uint64_t session, std::vector<uint64_t>& out) = 0;
    virtual bool DeleteRequest(partyauth::CharId actor, uint64_t session, uint64_t requestId) = 0;
    // Drops every session table (and its requests) of actor except keepA and keepB.
    virtual bool RetainSessions(partyauth::CharId actor, uint64_t keepA, uint64_t keepB) = 0;
    virtual bool DedupeCounts(partyauth::CharId actor, DedupeStats& out) = 0;

    virtual bool AllParties(std::map<partyauth::PartyId, partyauth::Party>& out) = 0;
    virtual bool AllInvites(std::map<partyauth::CharId, partyauth::PendingInvite>& out) = 0;
    virtual bool AllPresences(std::map<partyauth::CharId, partyauth::Presence>& out) = 0;
    virtual bool SetGeneration(partyauth::PartyId p, uint64_t g) = 0;

    // ---- v15 (schema 15). Lock primitives in the global order of R5.1 s8 (PG: row locks; SQLite: the whole
    // transaction already holds the file write lock from BEGIN IMMEDIATE, the statements are the same reads).
    virtual bool LockCounters(bool exclusive, PaCounters& c) = 0;  // L6: party_auth_counters id = 1
    virtual bool LockNode(uint64_t node, PaNodeRow& out) = 0;     // L1: registry_nodes FOR SHARE, then the policy
    virtual bool LockCharacter(partyauth::CharId c, bool& exists) = 0;  // L2: characters FOR SHARE (rule N-X)
    virtual bool LockLease(partyauth::CharId c, bool exclusive, bool& found, v15::LeaseRow& out) = 0;  // L3
    // L4: the character's tickets in transfer_id order, FOR SHARE; `exclusive` (if given) FOR UPDATE in its place.
    virtual bool LockTickets(partyauth::CharId c, const TransferId16* exclusive, std::vector<PaTicket>& out) = 0;
    virtual bool ReadLease(partyauth::CharId c, bool& found, v15::LeaseRow& out) = 0;  // FC re-read (already locked)
    virtual bool ReadTicket(const TransferId16& id, bool& found, PaTicket& out) = 0;   // FC re-read (already locked)
    virtual bool LoadPresenceV15(partyauth::CharId c, bool& found, v15::PresenceRow& out) = 0;
    virtual bool SavePresenceV15(partyauth::CharId c, const v15::PresenceRow& p) = 0;  // upsert, exactly 1 row
    virtual bool LoadPending(partyauth::PartyId p, bool& pending) = 0;
    // Generation CAS + pending flag + member rewrite (exactly one party row).
    virtual bool UpdatePartyV15(partyauth::PartyId p, uint64_t expectedGen, const partyauth::Party& x, bool pending) = 0;
    // Deletes every invite of party p (ORDER BY target); each delete exactly one row.
    virtual bool DeletePartyInvites(partyauth::PartyId p, std::vector<partyauth::PendingInvite>& out) = 0;
    // W2 (finalize): party_epoch / party_end_db_ms, CAS on the full locked lease row; exactly one row.
    virtual bool WriteLeaseMarker(partyauth::CharId c, const v15::LeaseRow& expect, uint64_t partyEpoch) = 0;
    // Composite release revoke (R5.1 s9.2 step 5): W1 with `now` and expires_db_ms = 0, CAS on owner + epoch.
    virtual bool RevokeLeaseW1(partyauth::CharId c, uint64_t node, uint64_t boot, uint64_t epoch, int64_t now) = 0;
    virtual bool FinalizeTicket(const TransferId16& id, int64_t ended) = 0;  // state 1 -> 2, exactly one row
    // Unlocked bounded scan of ACTIONABLE sweep candidates in character order (R5.1 s9.6), restricted to
    // after < character_id <= upTo. Actionable: Offline / Unbound rows of non-members (tombstone) or of members whose
    // grace deadline passed (offline_since_db_ms <= dueOrigin, i.e. origin + grace <= now without overflow), and
    // Online rows with a logout intent or a binding that no longer matches a live lease. Unexpired Offline rows are
    // NOT returned, so they cannot fill the bounded window and starve higher ids (no owner-node filter: global sweep).
    virtual bool SweepCandidates(int64_t now, int64_t dueOrigin, partyauth::CharId after, partyauth::CharId upTo,
                                 uint32_t limit, std::vector<std::pair<partyauth::CharId, v15::PresenceRow>>& out) = 0;
    virtual bool SnapshotV15(v15::State& out) = 0;  // fixture
    std::function<void(int, int64_t, const std::string&)> trace;  // lock trace (fixtures)
    bool charLockExclusiveForTests = false;  // K2 negative control only; production is FOR SHARE (rule N-X)
};

inline int64_t S64(uint64_t v) { return static_cast<int64_t>(v); }
inline uint64_t U64(int64_t v) { return static_cast<uint64_t>(v); }
// Fixture transfer ids / attempts: 8 zero bytes, then the big-endian u64 key (snapshot decoding only).
inline bool FixtureKey(const TransferId16& v, uint64_t& key)
{
    key = 0;
    for (int i = 0; i < 8; i++) if (v[std::size_t(i)] != 0) return false;
    for (int i = 8; i < 16; i++) key = (key << 8) | v[std::size_t(i)];
    return true;
}
inline TransferId16 FixtureId(uint64_t key)
{
    TransferId16 v{};
    for (int i = 15; i >= 8; i--) { v[std::size_t(i)] = uint8_t(key & 0xff); key >>= 8; }
    return v;
}

// Canonical text of Outcome::droppedInvites ("" or "id,id,..."; decimal u64).
std::string EncodeDropped(const std::vector<uint64_t>& v);
bool DecodeDropped(const std::string& s, std::vector<uint64_t>& out);

// Implements every IPartyAuthorityStore method on top of BeginTx().
class PartyAuthorityStoreBase : public IPartyAuthorityStore, public IPartyAuthorityV15 {
public:
    PaResult<partyauth::Outcome> Create(partyauth::RequestIdentity rq, uint64_t expectedGeneration) override;
    PaResult<partyauth::Outcome> Invite(partyauth::RequestIdentity rq, uint64_t expectedGeneration,
                                        partyauth::CharId target) override;
    PaResult<partyauth::Outcome> Accept(partyauth::RequestIdentity rq, uint64_t expectedGeneration,
                                        uint64_t inviteId) override;
    PaResult<partyauth::Outcome> Decline(partyauth::RequestIdentity rq, uint64_t expectedGeneration,
                                         uint64_t inviteId) override;
    PaResult<partyauth::Outcome> Leave(partyauth::RequestIdentity rq, uint64_t expectedGeneration) override;
    PaResult<partyauth::Outcome> Kick(partyauth::RequestIdentity rq, uint64_t expectedGeneration,
                                      partyauth::CharId target) override;
    PaResult<partyauth::Outcome> Delegate(partyauth::RequestIdentity rq, uint64_t expectedGeneration,
                                          partyauth::CharId target) override;
    PaResult<partyauth::Result> FinalizePresence(partyauth::CharId who, uint32_t node, uint64_t boot,
                                                 uint64_t sessionGeneration) override;

    PaResult<partyauth::Result> AuthorizeDelivery(const partyauth::Grant& g) override;
    PaResult<partyauth::Grant> CurrentGrant(partyauth::CharId sender, partyauth::CharId recipient) override;
    PaResult<partyauth::PartyId> PartyOf(partyauth::CharId id) override;
    PaResult<std::optional<partyauth::Party>> FindParty(partyauth::PartyId p) override;
    PaResult<std::optional<partyauth::Presence>> PresenceOf(partyauth::CharId id) override;
    PaResult<std::optional<partyauth::PendingInvite>> InviteFor(partyauth::CharId target) override;
    PaResult<PartyAuthoritySnapshot> Snapshot() override;
    PaResult<DedupeStats> Dedupe(partyauth::CharId actor) override;

    void SetClockForTests(std::function<int64_t()> clock) override { testClock_ = std::move(clock); }
    bool SetCountersForTest(partyauth::PartyId nextPartyId, uint64_t nextInviteId, uint64_t nextEpoch) override;
    bool SetGenerationForTest(partyauth::PartyId p, uint64_t generation) override;

    // ---- v15 (IPartyAuthorityV15)
    PaResult<partyauth::Outcome> Create(const MutationAuth& a, uint64_t expectedGeneration) override;
    PaResult<partyauth::Outcome> Invite(const MutationAuth& a, uint64_t expectedGeneration, partyauth::CharId target) override;
    PaResult<partyauth::Outcome> Accept(const MutationAuth& a, uint64_t expectedGeneration, uint64_t inviteId) override;
    PaResult<partyauth::Outcome> Decline(const MutationAuth& a, uint64_t expectedGeneration, uint64_t inviteId) override;
    PaResult<partyauth::Outcome> Leave(const MutationAuth& a, uint64_t expectedGeneration) override;
    PaResult<partyauth::Outcome> Kick(const MutationAuth& a, uint64_t expectedGeneration, partyauth::CharId target) override;
    PaResult<partyauth::Outcome> Delegate(const MutationAuth& a, uint64_t expectedGeneration, partyauth::CharId target) override;
    PaResult<PresenceReceipt> FinalizeLoginPresence(const PresenceClaim& c) override;
    PaResult<PresenceReceipt> FinalizeLoginWithPresence(const PresenceClaim& c) override { return FinalizeLoginPresence(c); }
    PaResult<PresenceReceipt> FinalizeTransferWithPresence(PeerIdentity map, const TransferId16& transferId,
                                                           const TransferId16& attempt, const v15::TransferFence& fence,
                                                           uint64_t sessionGeneration) override;
    PaResult<partyauth::Outcome> RecordLogoutIntent(const MutationAuth& a) override;
    PaResult<partyauth::Outcome> ReleasePresenceAndLease(const MutationAuth& a, ReleaseMode mode) override;
    PaResult<SweepReport> SweepExpiredBindings(PeerIdentity map, uint32_t limit) override;
    PaResult<BoundGrantDecision> AuthorizeGrant(PeerIdentity social, partyauth::CharId sender,
                                                partyauth::CharId recipient) override;
    PaResult<partyauth::Result> AuthorizeBoundDelivery(PeerIdentity social, const BoundGrant& g) override;
    void SetElectionEntropy(IElectionEntropy* e) override { entropy_ = e ? e : &osEntropy_; }
    void SetGraceMs(int64_t ms) override
    {
        graceMs_ = ms < v15::kMinGraceMs ? v15::kMinGraceMs : (ms > v15::kMaxGraceMs ? v15::kMaxGraceMs : ms);
    }
    bool SnapshotV15ForTest(v15::State& out) override;
    void SetPreFinalCheckHookForTests(std::function<void()> h) override { preFc_ = std::move(h); }
    void SetPlanHookForTests(std::function<void(int)> h) override { planHook_ = std::move(h); }
    int LastAttemptsForTest() const override { return lastAttempts_; }
    void SetLockTraceForTests(std::function<void(int, int64_t, const std::string&)> h) override { trace_ = std::move(h); }
    void SetClockForTestsV15(std::function<int64_t()> clock) override { testClock_ = std::move(clock); }

protected:
    explicit PartyAuthorityStoreBase(partyauth::Config cfg) : IPartyAuthorityStore(cfg) {}
    // write = true: the authority writer lock is held when this returns (see IPartyAuthorityStore.h).
    // nullptr = could not begin (Io).
    virtual std::unique_ptr<PartyTx> BeginTx(bool write) = 0;
    // v15 phase 3 C1: true when BeginTx returned nullptr because the backend's per-transaction cap guard refused
    // (sticky). The engine then reports StoreStatus::OwnershipLost instead of Io. Default: never (PG until C2).
    virtual bool TxOwnershipLost() const { return false; }
    template <typename T> PaResult<T>& NoTx(PaResult<T>& r) const
    {
        if (TxOwnershipLost()) r.status = StoreStatus::OwnershipLost;
        return r;
    }

public:
    // Internal engine classes (defined in PartyAuthorityStoreCommon.cpp; incomplete everywhere else).
    class Engine;
    class V15;

private:
    template <class F> PaResult<partyauth::Outcome> Mutate(partyauth::RequestIdentity rq,
                                                            const partyauth::RequestBody& body, F&& exec);

public:  // internal state of the engine (used by the .cpp-local helpers; not an API)
    std::function<int64_t()> testClock_;
    // v15 engine (PartyAuthorityStoreCommon.cpp)
    std::unique_ptr<PartyTx> BeginV15();
    OsElectionEntropy osEntropy_;
    IElectionEntropy* entropy_ = &osEntropy_;
    int64_t graceMs_ = v15::kDefaultGraceMs;
    std::function<void()> preFc_;
    std::function<void(int)> planHook_;
    std::function<void(int, int64_t, const std::string&)> trace_;
    int lastAttempts_ = 0;
    bool charX_ = false;
    // SweepExpiredBindings scheduling (DAL extension beyond the accepted model; per-binding semantics unchanged):
    // - candidates: ACTIONABLE rows only (see SweepCandidates); due = scan - graceMs_ with a checked subtraction
    //   (graceMs_ is the configured grace, clamped to [kMinGraceMs, kMaxGraceMs]); no SQL addition, no fixed 300000.
    //   Offline/Unbound non-members are candidates at once (tombstone). An Online binding whose lease is not live is
    //   EXCLUDED (not examined, untouched) while its transfer is in flight: exactly one ticket whose source
    //   node/boot/epoch equals the binding, state 0 (issued, H = expires_db_ms) or 1 (claimed, H = finalize_by_db_ms),
    //   and now < H strictly; at now == H, or for an invalidated/finalized ticket or a ticket of another binding, it
    //   is selected. The per-candidate transaction still re-checks everything (CAS, Origin): a race only skips.
    // - cursor: sweepAfter_ (in memory, per store instance, 0 at construction / process restart). One call scans
    //   ids > cursor (at most `limit`, default and cap kMaxSweepLimit = 64), then, if the window is not full, wraps
    //   to ids <= cursor for the remainder. Every call that examined `limit` rows moves the cursor to the last
    //   EXAMINED id, whatever committed, skipped or failed (Io), so a poisoned row cannot pin the frontier; a pass
    //   that examined fewer than `limit` rows (after + wrap segment: a full circle) resets it to 0 and sets
    //   SweepWrapped(). A failed scan returns Io and leaves the cursor unchanged (the next call retries there).
    // - budget: one scan transaction + at most `limit` single-candidate transactions per call; every actionable
    //   row is examined within ceil(actionable / limit) + 1 calls at a fixed DB clock, even if every candidate
    //   transaction fails or loses its CAS. Progress needs no durable cursor (actionable-only selection).
    // - report: examined = scanned candidates; skipped = examined candidates that committed nothing (still in
    //   grace, live/in-flight binding, CAS lost, or Io); the other counters as in the model.
    partyauth::CharId sweepAfter_ = 0;
    bool sweepWrapped_ = false;  // the last SweepExpiredBindings call reset the cursor to 0 (a full circle seen)
    // Test-only negative control for the K2 edge: makes L2 take characters FOR UPDATE (violates N-X).
    void SetCharacterLockExclusiveForTests(bool on) { charX_ = on; }
    // Sweep progress (DAL-only extension; SweepReport belongs to the accepted model and is unchanged).
    partyauth::CharId SweepCursorAfter() const { return sweepAfter_; }
    bool SweepWrapped() const { return sweepWrapped_; }
};

}  // namespace mmo::store::detail
