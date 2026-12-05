#pragma once
// SaveCoordinator: owns every character snapshot that is not yet durable (owner: Claude lane).
//
// State it owns (and nobody else touches):
//   - pending: characterDbId -> latest snapshot + version, kept until the persistence worker ACKs exactly
//     that version. An older ACK never clears a newer snapshot.
//   - fences:  characterDbId -> version at the start of a paid transaction. While fenced, snapshots of that
//     character are held (not posted) so they cannot race the transaction.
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
    size_t FenceCount() const { return fences_.size(); }
    bool Idle() const { return pending_.empty() && fences_.empty(); }

    // Last resort at shutdown: writes all pending snapshots to `path` (text, format v1). Returns success.
    bool WriteQuarantine(const std::string& path) const;

    // Characters whose snapshot was refused as stale since the last call (the owner must reload them).
    std::vector<int64_t> TakeStale() { std::vector<int64_t> v; v.swap(stale_); return v; }

private:
    struct Pending {
        persist::CharacterRecord rec;
        uint64_t version = 0;
        bool needsPost = false;  // held, refused or failed: not currently queued in the worker
        int failures = 0;
        uint64_t nextRetry = 0;
    };
    void Post(Pending& p);

    persist::PersistenceService& svc_;
    std::unordered_map<int64_t, Pending> pending_;
    std::unordered_map<int64_t, uint64_t> fences_;
    uint64_t version_ = 0;
    std::vector<int64_t> stale_;
};

} // namespace mmo::core
