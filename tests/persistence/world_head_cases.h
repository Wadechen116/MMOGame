#pragma once
// Shared ReadRegionHead contract cases (hot standby tail read, owner: Claude). Run against SQLite (world_store_tests)
// and PostgreSQL (pg_world_store_tests) with identical expectations. The including file defines CHECK.
#include "IWorldStore.h"
#include "world_lease_expiry.h"

#include <chrono>
#include <functional>
#include <thread>

namespace head_cases {

using namespace mmo::store;

template <typename T> inline bool IsOk(const WResult<T>& r) { return std::holds_alternative<T>(r); }
template <typename T> inline T Get(const WResult<T>& r) { return IsOk(r) ? std::get<T>(r) : T{}; }

struct Hooks {
    // Runs fn while another connection holds the region's write lock (SQLite: BEGIN IMMEDIATE on A's connection;
    // PG: SELECT ... FOR UPDATE of the region row in an open transaction). Returns false if the lock was not taken.
    std::function<bool(const RegionKey&, const std::function<void()>&)> withWriterLock;
};

inline bool SameAsSnapshot(const RegionHead& h, const RegionSnapshot& s)
{
    return h.owner.node == s.lease.owner.node && h.owner.boot == s.lease.owner.boot && h.epoch == s.lease.epoch &&
           h.leaseExpiresDbMs == s.lease.expiresAtMs && h.committedSeq == s.lease.committedSeq;
}

// A writes, B reads (another connection). ttlMs: a LONG lease (lease_expiry::kLongTtlMs); expiry is forced through
// lease_expiry::ExpireNow (DB clock), never by sleeping past a short TTL.
inline void Run(IWorldStore& A, IWorldStore& B, const Hooks& hk, uint32_t ttlMs)
{
    const RegionKey R{1, 9, 4242};
    const NodeIdentity nA{901, 11}, nB{902, 12};

    // Missing row: exists=false, zeros, DB clock still reported.
    auto h0 = B.ReadRegionHead(R);
    CHECK(IsOk(h0) && !Get(h0).exists && Get(h0).epoch == 0 && Get(h0).committedSeq == 0 && Get(h0).owner.node == 0 &&
          Get(h0).dbNowMs > 0);

    auto la = A.Acquire(R, nA, ttlMs);
    CHECK(IsOk(la));
    const Lease l = Get(la);
    auto h1 = B.ReadRegionHead(R);
    CHECK(IsOk(h1) && Get(h1).exists && Get(h1).owner.node == nA.node && Get(h1).owner.boot == nA.boot &&
          Get(h1).epoch == l.epoch && Get(h1).leaseExpiresDbMs == l.expiresAtMs && Get(h1).committedSeq == l.committedSeq &&
          Get(h1).leaseExpiresDbMs > Get(h1).dbNowMs && Get(h1).dbNowMs >= l.dbNowMs);

    // Committed writes are visible to the other connection; equals LoadRegion's lease fields.
    const Fence f{R, nA, l.epoch};
    EntityState mob{4242001, 2, 1, 1, true, "s"};
    auto s1 = A.Append(f, {4242, 1}, l.committedSeq, {{0, 0, 10, "spawn"}}, {mob});
    CHECK(IsOk(s1) && Get(s1) == l.committedSeq + 1);
    auto h2 = B.ReadRegionHead(R);
    auto snap = B.LoadRegion(R);
    CHECK(IsOk(h2) && Get(h2).committedSeq == l.committedSeq + 1 && IsOk(snap) && SameAsSnapshot(Get(h2), Get(snap)));

    // HP checkpoint: no sequence advance.
    auto hp = A.CheckpointMonsterHp(f, {{4242001, 1, 7}});
    CHECK(IsOk(hp) && Get(hp) == 1u);
    auto h3 = B.ReadRegionHead(R);
    CHECK(IsOk(h3) && Get(h3).committedSeq == Get(h2).committedSeq);

    // No locks: answers while a writer holds the region lock.
    if (hk.withWriterLock) {
        bool answered = false;
        uint64_t seen = 0;
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(hk.withWriterLock(R, [&] {
            auto h = B.ReadRegionHead(R);
            answered = IsOk(h);
            seen = Get(h).committedSeq;
        }));
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(answered && seen == Get(h2).committedSeq && ms < 1000);
    }

    // A reader never takes the lease: B still sees A as owner, B cannot acquire.
    CHECK(IsOk(B.ReadRegionHead(R)) && std::get<WErr>(B.Acquire(R, nB, ttlMs)) == WErr::LeaseHeld);

    // Expiry by the DB clock is visible in the head (standby trigger).
    CHECK(lease_expiry::ExpireNow(A, Fence{R, nA, l.epoch}));
    auto h4 = B.ReadRegionHead(R);
    CHECK(IsOk(h4) && Get(h4).leaseExpiresDbMs <= Get(h4).dbNowMs && Get(h4).owner.node == nA.node);
    auto lb = B.Acquire(R, nB, ttlMs);
    CHECK(IsOk(lb) && Get(lb).epoch == l.epoch + 1 && Get(lb).committedSeq == Get(h2).committedSeq);
    auto h5 = A.ReadRegionHead(R);
    CHECK(IsOk(h5) && Get(h5).owner.node == nB.node && Get(h5).epoch == l.epoch + 1 && Get(h5).leaseExpiresDbMs > Get(h5).dbNowMs);

    // Release ends the lease now: head shows it expired, epoch kept.
    CHECK(IsOk(B.Release(Fence{R, nB, Get(lb).epoch})));
    auto h6 = A.ReadRegionHead(R);
    CHECK(IsOk(h6) && Get(h6).leaseExpiresDbMs <= Get(h6).dbNowMs && Get(h6).epoch == l.epoch + 1);
}

} // namespace head_cases
