#pragma once
// Character lease decisions shared by every IGameStore backend (owner: Claude lane). Both engines read the lease
// row (locked) and the DB clock, then ask these functions, so they give the same answer for the same history.
#include "GameStore.h"

#include <cstdint>
#include <climits>

namespace mmo::persist::lease {

// Epochs are stored bit-cast in signed 64-bit columns with CHECK (epoch >= 0).
constexpr uint64_t kMaxEpoch = 0x7fffffffffffffffULL;

struct Row {
    bool exists = false;
    uint64_t node = 0, boot = 0, epoch = 0;
    int64_t expiresDbMs = 0;
};

// Checked expiry: now + ttl without signed overflow (refused, never wrapped; callers return Io before any write).
inline bool AddMs(int64_t now, int64_t ttl, int64_t& out)
{
    if (ttl < 0 || now < 0 || now > INT64_MAX - ttl) return false;
    out = now + ttl;
    return true;
}

inline bool ValidTtl(uint32_t ttlMs) { return ttlMs >= 1 && ttlMs <= kMaxCharacterLeaseTtlMs; }
inline bool ValidOwner(const store::NodeIdentity& o) { return o.node != 0 && o.boot != 0; }

enum class Acquire { Insert, Keep, Takeover, Held, Overflow };

// Keep: same node+boot with a valid lease (same epoch, expiry extended). Insert/Takeover: new epoch = epoch + 1.
inline Acquire DecideAcquire(const Row& r, const store::NodeIdentity& owner, int64_t nowMs)
{
    if (!r.exists) return Acquire::Insert;
    const bool valid = r.expiresDbMs > nowMs;
    if (valid && r.node == owner.node && r.boot == owner.boot) return Acquire::Keep;
    if (valid) return Acquire::Held;
    if (r.epoch >= kMaxEpoch) return Acquire::Overflow;
    return Acquire::Takeover;
}

// Fence check of renew / fenced save: the row must exist and match owner + epoch (else NotOwner) and be unexpired
// by the DB clock (else LeaseExpired).
inline Error CheckFence(const Row& r, const CharacterFence& f, int64_t nowMs)
{
    if (!r.exists || r.node != f.owner.node || r.boot != f.owner.boot || r.epoch != f.epoch) return Error::NotOwner;
    if (r.expiresDbMs <= nowMs) return Error::LeaseExpired;
    return Error::Ok;
}

// Release only needs ownership: releasing an already expired own lease is fine (idempotent).
inline Error CheckRelease(const Row& r, const CharacterFence& f)
{
    if (!r.exists || r.node != f.owner.node || r.boot != f.owner.boot || r.epoch != f.epoch) return Error::NotOwner;
    return Error::Ok;
}

inline bool ValidFence(const CharacterFence& f) { return f.characterId > 0 && ValidOwner(f.owner) && f.epoch > 0; }

} // namespace mmo::persist::lease
