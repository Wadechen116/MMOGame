#pragma once
// Deterministic lease expiry for the world-store contract tests (SQLite and PostgreSQL). No wall-clock margins:
// the lease is shortened to 1 ms through the owner's own Renew (expiry computed by the DATABASE clock), then the
// test waits until the DATABASE clock, read through ReadRegionHead, is at or past that expiry. Scheduler delay or
// machine load can only make the wait shorter, never make a still-valid lease look expired or the other way round.
// Every "lease still valid" phase of the cases uses a long TTL (tens of seconds) for the same reason.
#include "IWorldStore.h"

#include <chrono>
#include <thread>
#include <variant>

namespace lease_expiry {

using namespace mmo::store;

constexpr uint32_t kLongTtlMs = 60000;  // a "valid" window no realistic scheduling stall can exhaust

// Returns true when the lease of f is provably expired by the DB clock (expiresAtMs <= dbNowMs of a later read),
// with the exact arithmetic of Renew checked (expiresAtMs == dbNowMs + 1). False on any store error or if the DB
// clock does not reach the expiry within 30 s (a broken clock, not load).
inline bool ExpireNow(IWorldStore& owner, const Fence& f)
{
    auto r = owner.Renew(f, 1);
    if (!std::holds_alternative<Lease>(r)) return false;
    const Lease l = std::get<Lease>(r);
    if (l.expiresAtMs != l.dbNowMs + 1) return false;
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (std::chrono::steady_clock::now() < give_up) {
        auto h = owner.ReadRegionHead(f.region);
        if (!std::holds_alternative<RegionHead>(h)) return false;
        const RegionHead& hd = std::get<RegionHead>(h);
        if (hd.leaseExpiresDbMs != l.expiresAtMs || hd.epoch != f.epoch) return false;  // nobody else touched it
        if (hd.dbNowMs >= hd.leaseExpiresDbMs) return true;                             // expired: expires <= now
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

} // namespace lease_expiry
