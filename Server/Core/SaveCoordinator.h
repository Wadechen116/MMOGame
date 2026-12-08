#pragma once
// SaveCoordinator: owns every character snapshot that is not yet durable (owner: Claude lane).
//
// State it owns (and nobody else touches):
//   - pending: characterDbId -> latest snapshot + version, kept until the persistence worker ACKs exactly
//     that version. An older ACK never clears a newer snapshot.
//   - fences:  characterDbId -> version at the start of a paid transaction. While fenced, snapshots of that
//     character are held (not posted) so they cannot race the transaction.
//   - holds:   characterDbId -> accountId of characters whose snapshot was refused as StaleSnapshot. Held from
//     the stale reply until the owner finished reconciling (EndReload); snapshots taken meanwhile carry the old
//     dataVersion, are never posted and are dropped by EndReload.
//   - lost:    characterDbId -> accountId of characters whose character lease was lost (NotOwner / LeaseExpired on
//     a save, or Reply::Kind::LeaseLost from renewal). Their pending snapshots are dropped, later snapshots are
//     never posted, and they are listed (not replayed) in the quarantine file. Cleared by OnLeaseAcquired.
//   - releasing: characterDbId -> accountId of characters that went offline and whose lease is released once
//     every snapshot is durable (PostRelease after the last ACK). Counts as an unsafe save for re-login.
// Game-thread only. No network or game-entity dependencies: it sees CharacterRecords and Replies.
#include "PersistenceService.h"

#include <cstdint>
#include <string>
#include <vector>
#include <unordered_map>

namespace mmo::core {

class SaveCoordinator {
public:
    explicit SaveCoordinator(persist::PersistenceService& svc) : svc_(svc) {}

    // Records a new snapshot (new version) and posts it unless fenced or the worker budget is full
    // (then it is retried by Retry()).
    void Save(persist::CharacterRecord rec);
    // Handles a Reply::Kind::Save. `now` is NowMs() for retry backoff.
    void OnSaveReply(const persist::Reply& rep, uint64_t now);
    // Posts snapshots that need it. ignoreBackoff is used during shutdown.
    void Retry(uint64_t now, bool ignoreBackoff);

    // A snapshot of this account that is held, refused or failed: loading the account now could read stale data.
    bool AccountHasUnsafeSave(int64_t accountId) const;

    // Paid transactions (e.g. guild create): call BeginFence after the request was accepted by the service.
    void BeginFence(int64_t characterDbId);
    // committed: snapshots older than the fence are superseded by the transaction's record and dropped.
    // failed:    snapshots taken after paying get `cost` added back. Held snapshots are then posted.
    // The caller refunds an online player's in-memory gold itself.
    void EndFence(int64_t characterDbId, bool committed, int64_t cost);
    bool IsFenced(int64_t characterDbId) const { return fences_.count(characterDbId) != 0; }

    size_t PendingCount() const { return pending_.size(); }
    // An un-ACKed (posted, held or failed) snapshot of this character exists.
    bool HasPending(int64_t characterDbId) const { return pending_.count(characterDbId) != 0; }
    size_t FenceCount() const { return fences_.size(); }
    // Unresolved stale reconciliations count as not idle: shutdown must report them.
    bool Idle() const { return pending_.empty() && fences_.empty() && holds_.empty() && releasing_.empty(); }

    // Last resort at shutdown: writes all pending snapshots to `path` (text, format v1). Returns success.
    // Held (stale) characters are listed only as "# unresolved-stale character=<id>" comment lines: their in-memory
    // snapshots are stale and must never be replayed as if authoritative; the DB row stands.
    bool WriteQuarantine(const std::string& path) const;

    // Characters whose snapshot was refused as stale since the last call (the owner must reload them).
    std::vector<int64_t> TakeStale() { std::vector<int64_t> v; v.swap(stale_); return v; }
    // Stale reconciliation. A StaleSnapshot reply puts the character on hold automatically; it stays held (no
    // save is posted, AccountHasUnsafeSave is true) until EndReload. Reload failures simply keep the hold.
    // Puts a character on hold for an authoritative reload without a stale save (e.g. an economic mutation whose
    // outcome is unknown after Io). Reported through TakeStale() like a StaleSnapshot.
    void HoldForReload(int64_t characterDbId, int64_t accountId);
    bool IsHeld(int64_t characterDbId) const { return holds_.count(characterDbId) != 0; }
    size_t HoldCount() const { return holds_.size(); }
    // Ends the hold and drops every pending snapshot of the character: they were taken from the stale in-memory
    // state. Online character: call after applying the DB row, then post a fresh snapshot (it carries the DB
    // dataVersion). Character went offline: just call it; the DB row stays as is and no stale data is saved.
    void EndReload(int64_t characterDbId);

    // ---- character leases ----
    // The character lease is lost: drop its snapshots, refuse further saves, report it through TakeLeaseLost().
    void OnLeaseLost(int64_t characterDbId, int64_t accountId);
    std::vector<int64_t> TakeLeaseLost() { std::vector<int64_t> v; v.swap(lostQueue_); return v; }
    bool IsLeaseLost(int64_t characterDbId) const { return lost_.count(characterDbId) != 0; }
    size_t LeaseLostCount() const { return lost_.size(); }
    // A new lease was acquired for the character (select succeeded): it may be saved again.
    void OnLeaseAcquired(int64_t characterDbId) { lost_.erase(characterDbId); }
    // The character went offline: release its lease after its last snapshot is durable (immediately if none is
    // pending). Never released while held (stale) or fenced; a lost lease is not released.
    void ReleaseWhenSaved(int64_t characterDbId, int64_t accountId);
    size_t ReleasingCount() const { return releasing_.size(); }

private:
    struct Pending {
        persist::CharacterRecord rec;
        uint64_t version = 0;
        bool needsPost = false;  // held, refused or failed: not currently queued in the worker
        int failures = 0;
        uint64_t nextRetry = 0;
    };
    void Post(Pending& p);
    void TryRelease(int64_t characterDbId);

    persist::PersistenceService& svc_;
    std::unordered_map<int64_t, Pending> pending_;
    std::unordered_map<int64_t, uint64_t> fences_;
    std::unordered_map<int64_t, int64_t> holds_;  // characterDbId -> accountId
    uint64_t version_ = 0;
    std::vector<int64_t> stale_;
    std::unordered_map<int64_t, int64_t> lost_;       // characterDbId -> accountId
    std::vector<int64_t> lostQueue_;
    std::unordered_map<int64_t, int64_t> releasing_;  // characterDbId -> accountId
};

} // namespace mmo::core
