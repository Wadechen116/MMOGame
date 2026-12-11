#pragma once
// SocialStore decision logic written ONCE (SocialEngine, SocialCore.cpp) against primitive row operations (SocialTx).
// SQLite (SqliteSocialStore) and PostgreSQL (PgSocialStore) only implement the primitives (same pattern as
// RegistryStoreCommon.h). Every primitive returns false / -1 on any DB failure; the engine maps that to RetryLater.
#include "CharacterLeaseRules.h"
#include "SocialStore.h"

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace mmo::store::social {

enum class EntryState : int { Pending = 0, Acked = 1, Cancelled = 2 };

struct NodeSnapshot {
    bool exists = false, policy = false, enabled = false;
    uint64_t activeBoot = 0;
    int64_t role = 0, registrationEpoch = 0, authorizedRole = 0;
};

struct MessageRow {
    bool exists = false;
    int64_t id = 0;
    uint64_t serverHi = 0;
    std::string fingerprint;
    uint32_t recipientCount = 0;
    int64_t dedupUntilMs = 0;
};

struct NewMessage {
    uint64_t world = 0, sender = 0, target = 0;
    ChatId client;
    uint64_t serverHi = 0;
    int scope = 0;
    std::string text, fingerprint;
    uint32_t recipientCount = 0;
    int64_t createdMs = 0, expiresMs = 0, dedupUntilMs = 0;
};

struct MailboxRow {
    int64_t lastSeq = 0, pendingCount = 0, pendingBytes = 0, reclaimed = 0;
};

struct OutboxRow {
    bool exists = false;
    int64_t messageId = 0, seq = 0, bytes = 0, expiresMs = 0, memberGen = 0;
    uint64_t serverHi = 0, guild = 0;
    EntryState state = EntryState::Pending;
    // joined from social_messages
    uint64_t sender = 0, target = 0;
    ChatId client;
    int scope = 0;
    std::string text;
};

struct NewOutbox {
    uint64_t world = 0, recipient = 0, guild = 0;
    int64_t messageId = 0, seq = 0, memberGen = 0, bytes = 0, expiresMs = 0;
};

class SocialTx {
public:
    virtual ~SocialTx() = default;
    virtual bool Begin() = 0;   // top-level only; false when the connection is already inside a transaction
    virtual bool Commit() = 0;  // false = outcome unknown / failed
    virtual void Rollback() = 0;
    virtual bool Now(int64_t& ms) = 0;  // DB clock, fresh reading (after any lock wait)

    // registry_nodes row (PG FOR SHARE), then the policy in a NEW statement.
    virtual bool ReadNode(uint64_t node, NodeSnapshot& out) = 0;
    // 1 exists (locked FOR SHARE), 0 missing, -1 error.
    virtual int LockCharacter(uint64_t id) = 0;
    virtual bool LockLease(uint64_t character, persist::lease::Row& out) = 0;  // FOR SHARE
    virtual int LockGuild(uint64_t guild) = 0;                                   // FOR SHARE; 1/0/-1
    // Members of a locked guild in character order (FOR SHARE), at most maxRows rows.
    virtual bool GuildMembers(uint64_t guild, size_t maxRows, std::vector<std::pair<uint64_t, int64_t>>& out) = 0;
    // Generation of (guild, character): 1 found, 0 none, -1 error. lock: FOR SHARE (else plain read).
    virtual int MemberGeneration(uint64_t guild, uint64_t character, bool lock, int64_t& gen) = 0;

    virtual bool FindMessage(uint64_t world, uint64_t sender, const ChatId& client, MessageRow& out) = 0;
    // Upserts and locks the sender window row; drops older windows of the same sender (bounded growth).
    virtual bool LockSenderLimit(uint64_t world, uint64_t sender, int64_t windowStart, int64_t& publishes, int64_t& bytes) = 0;
    virtual bool SetSenderLimit(uint64_t world, uint64_t sender, int64_t windowStart, int64_t publishes, int64_t bytes) = 0;
    // Locks (FOR UPDATE) the mailbox; create: insert an empty one first. 1 found, 0 missing, -1 error.
    virtual int LockMailbox(uint64_t world, uint64_t recipient, bool create, MailboxRow& out) = 0;
    virtual bool SetMailbox(uint64_t world, uint64_t recipient, const MailboxRow& m) = 0;
    // 1 inserted (id set), 0 a row with the same (world, sender, client) exists (concurrent publish), -1 error.
    virtual int InsertMessage(const NewMessage& m, int64_t& id) = 0;
    virtual bool InsertOutbox(const NewOutbox& o) = 0;
    virtual bool PendingBatch(uint64_t world, uint64_t recipient, size_t limit, std::vector<OutboxRow>& out) = 0;
    virtual bool FindOutbox(uint64_t world, uint64_t recipient, int64_t messageId, OutboxRow& out) = 0;
    virtual bool SetOutboxState(uint64_t world, uint64_t recipient, int64_t messageId, EntryState state) = 0;
    // 1 found (fingerprint set), 0 none, -1 error.
    virtual int FindInbox(uint64_t world, uint64_t recipient, const ChatId& server, std::string& fingerprint) = 0;
    virtual bool InsertInbox(uint64_t world, uint64_t recipient, const ChatId& server, int64_t seq,
                             const std::string& fingerprint, int64_t nowMs) = 0;
    // Distinct (world, recipient) mailboxes of the `limit` oldest pending entries expired at nowMs (bounded walk over
    // idx_social_outbox_expiry), key order. The engine re-sorts with KeyLess before locking.
    virtual bool ExpiredMailboxes(int64_t nowMs, size_t limit, std::vector<std::pair<uint64_t, uint64_t>>& out) = 0;
    // Pending expired entries of one mailbox (seq order, at most limit).
    virtual bool ExpiredIn(uint64_t world, uint64_t recipient, int64_t nowMs, size_t limit, std::vector<OutboxRow>& out) = 0;
    // ---- dedup floor + tombstone purge (lock order: ... social_mailboxes -> social_sender_dedup_floor ->
    //      social_messages -> social_outbox / social_inbox) ----
    // Sender dedup floor (social_sender_dedup_floor, PK (world, sender)): the lexicographic max (hi, lo) client ID
    // ever purged for that sender; {0, 0} when no row. None = plain read (no row created); Share / Update = create the
    // {0, 0} row if missing (insert-on-conflict) and lock it (PG FOR SHARE / FOR UPDATE). false on any DB failure.
    enum class FloorLock { None, Share, Update };
    virtual bool SenderFloor(uint64_t world, uint64_t sender, FloorLock lock, ChatId& floor) = 0;
    virtual bool SetSenderFloor(uint64_t world, uint64_t sender, const ChatId& floor) = 0;  // row must exist (locked)
    // At most `limit` purge candidates (no lock): social_messages rows with dedup_until < nowMs and no Pending
    // outbox entry, oldest horizon first.
    // PurgeCandidates examines at most kPurgeScanFactor * limit oldest-horizon messages (bounded index walk).
    static constexpr int64_t kPurgeScanFactor = 4;
    struct Tombstone { int64_t id = 0; uint64_t world = 0, sender = 0; ChatId client; };
    virtual bool PurgeCandidates(int64_t nowMs, size_t limit, std::vector<Tombstone>& out) = 0;
    // Re-checks and deletes one candidate (PG: FOR UPDATE SKIP LOCKED) with its non-pending outbox rows and the
    // inbox rows of those entries. 1 deleted, 0 skipped (locked elsewhere / no longer purgeable), -1 error.
    virtual int PurgeTombstone(int64_t id, int64_t nowMs) = 0;
    // v15 phase 3 C3c: true when the backend's sticky ownership flag is set (the per-transaction cap guard or the
    // deployment fence refused). Wire statuses stay RetryLater (no protocol change). Default: never.
    virtual bool OwnershipLost() const { return false; }
};

// Lock order of (world, id) keys (mailboxes, guild members, sender floors): lexicographic, unsigned. Every id the
// engine accepts is <= INT64_MAX (InvalidInput otherwise) and DB rows are positive, so this equals the signed BIGINT
// ORDER BY the backends use; the engine still re-sorts backend results with KeyLess before locking.
inline bool KeyLess(const std::pair<uint64_t, uint64_t>& a, const std::pair<uint64_t, uint64_t>& b)
{
    return a.first != b.first ? a.first < b.first : a.second < b.second;
}

// Lexicographic (hi, lo) order of client IDs (unsigned halves).
inline bool ClientIdLessEq(const ChatId& a, const ChatId& b) { return a.hi < b.hi || (a.hi == b.hi && a.lo <= b.lo); }

// Canonical logical bytes (little-endian fixed fields). Publish: world/sender/scope/target/text.
std::string PublishFingerprint(const SocialPublish& p);
// Inbox: world/sender/recipient/client/server/scope/target/sequence/text (no lease epoch / transport identity).
std::string InboxFingerprint(const SocialDelivery& d);

class SocialEngine : public ISocialStore {
public:
    explicit SocialEngine(SocialConfig config) : cfg_(std::move(config)) {}

    SocialReceipt Publish(const AuthenticatedPeer& map, const services::SocialRequestId&, const SocialPublish& p) override;
    SocialAckResult Ack(const AuthenticatedPeer& map, const services::SocialRequestId&, const SocialAck& a) override;
    PollResult PollPending(const AuthenticatedPeer& map, uint64_t world, uint64_t recipient, uint64_t epoch,
                           uint32_t limit, uint32_t byteBudget) override;
    InboxResult InboxAccept(const AuthenticatedPeer& map, const SocialDelivery& d) override;
    CancelResult CancelExpired(uint32_t limit) override;

    // Tests only (fault injection): runs inside every fenced operation after all writes, right before the final
    // fresh-clock fence recheck and COMMIT (lets a test make the transaction outlive the actor's lease).
    void SetPreCommitHookForTest(std::function<void()> hook) { preCommitHook_ = std::move(hook); }

    // v15 phase 3 C3c: sticky; true once this engine's connection lost database ownership (see SocialTx).
    bool OwnershipLost() { return Tx().OwnershipLost(); }

protected:
    virtual SocialTx& Tx() = 0;

private:
    SocialStatus CheckRegistration(SocialTx& t, const AuthenticatedPeer* map);
    SocialStatus CheckActor(SocialTx& t, uint64_t character, const AuthenticatedPeer& map, uint64_t epoch, int64_t& now);
    SocialStatus PublishOnce(SocialTx& t, const AuthenticatedPeer& map, const SocialPublish& p, SocialReceipt& out);
    bool CancelEntry(SocialTx& t, uint64_t world, uint64_t recipient, const OutboxRow& r, MailboxRow& m);

    SocialStatus FinalRecheck(SocialTx& t, uint64_t character, const AuthenticatedPeer& map, uint64_t epoch);

    SocialConfig cfg_;
    std::function<void()> preCommitHook_;
};

} // namespace mmo::store::social
