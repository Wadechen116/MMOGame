#pragma once
// Shared ExpireGroundItems + drop position contract cases (owner: Claude). Run against SQLite (world_store_tests) and
// PostgreSQL (pg_world_store_tests) with identical expectations. The including file defines CHECK.
#include "IWorldStore.h"
#include "world_lease_expiry.h"

#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <thread>

namespace expire_cases {

using namespace mmo::store;

template <typename T> inline bool IsOk(const WResult<T>& r) { return std::holds_alternative<T>(r); }
template <typename T> inline WErr ErrOf(const WResult<T>& r) { return IsOk(r) ? WErr::Ok : std::get<WErr>(r); }

inline std::string Rec(uint64_t e, uint64_t g, uint8_t outcome)
{
    std::string s;
    for (int i = 0; i < 8; i++) s.push_back(char((e >> (8 * i)) & 0xff));
    for (int i = 0; i < 8; i++) s.push_back(char((g >> (8 * i)) & 0xff));
    s.push_back(char(outcome));
    return s;
}

inline const GroundItem* FindItem(const RegionSnapshot& s, uint64_t id)
{
    for (const auto& g : s.items)
        if (g.entityId == id) return &g;
    return nullptr;
}

// A and B: two independent connections/stores on the same database. hero: an existing character id.
// ttlMs: a LONG lease TTL (lease_expiry::kLongTtlMs); the zombie case forces expiry by the DB clock (ExpireNow).
inline void Run(IWorldStore& A, IWorldStore& B, int64_t hero, uint32_t ttlMs)
{
    const RegionKey R{1, 1, 9}, R4{1, 1, 10};
    const NodeIdentity nA{300, 1}, nB{400, 1};
    auto la = A.Acquire(R, nA, ttlMs);
    CHECK(IsOk(la));
    if (!IsOk(la)) return;
    const Fence fA{R, nA, std::get<Lease>(la).epoch};
    uint64_t seq = std::get<Lease>(la).committedSeq;

    // monster + kill with positioned drops
    CHECK(IsOk(A.Append(fA, {70, 1}, seq, {{0, 0, 10, "spawn"}}, {EntityState{8001, 2, 1, 1, true, "m"}})));
    seq++;
    KillRequest k;
    k.request = {71, 1}; k.entityId = 8001; k.generation = 1; k.killerCharacterId = hero;
    k.finalState = "m1 dead at 12.5 33.25";  // monster death position lives in finalState (opaque blob)
    k.eventPayload = "kill";
    k.drops = {{9501, 1, 7, 1, 12.5f, 33.25f}, {9502, 1, 7, 1, 0.1f, 1e-7f}, {9503, 1, 8, 1, 0.f, 0.f}};
    KillRequest bad = k; bad.request = {71, 2}; bad.drops[0].x = std::numeric_limits<float>::quiet_NaN();
    CHECK(ErrOf(A.CommitKill(fA, seq, bad)) == WErr::InvalidInput);  // positions must be finite
    auto ko = A.CommitKill(fA, seq, k);
    CHECK(IsOk(ko) && std::get<KillOutcome>(ko).seq == seq + 1);
    seq++;
    KillRequest moved = k; moved.drops[0].x = 12.75f;               // same id, different position
    CHECK(ErrOf(A.CommitKill(fA, seq, moved)) == WErr::Conflict);   // positions are part of the fingerprint
    auto replay = A.CommitKill(fA, 0, k);
    CHECK(IsOk(replay) && std::get<KillOutcome>(replay).replayed);

    // positions round-trip exactly (both engines)
    auto s0 = B.LoadRegion(R);
    CHECK(IsOk(s0));
    if (IsOk(s0)) {
        const auto& snap = std::get<RegionSnapshot>(s0);
        const GroundItem *a = FindItem(snap, 9501), *b = FindItem(snap, 9502), *c = FindItem(snap, 9503);
        CHECK(a && a->x == 12.5f && a->y == 33.25f && a->itemId == 7);
        CHECK(b && b->x == 0.1f && b->y == 1e-7f);
        CHECK(c && c->x == 0.f && c->y == 0.f);
    }

    // 9502 picked up, then expire {9501, 9502}
    CHECK(IsOk(A.CommitPickup(fA, seq, PickupRequest{{72, 1}, 9502, 1, hero, 40, ""})));
    seq++;
    auto ex = A.ExpireGroundItems(fA, {73, 1}, seq, {{9502, 1}, {9501, 1}});
    CHECK(IsOk(ex) && std::get<uint64_t>(ex) == seq + 1);
    seq++;
    const uint64_t expireSeq = seq;
    // replay: same id, same set in another order, stale expectedSeq -> original sequence, nothing new
    auto exr = A.ExpireGroundItems(fA, {73, 1}, 0, {{9501, 1}, {9502, 1}});
    CHECK(IsOk(exr) && std::get<uint64_t>(exr) == expireSeq);
    CHECK(ErrOf(A.ExpireGroundItems(fA, {73, 1}, seq, {{9501, 1}})) == WErr::Conflict);  // same id, other list
    // the event records every item in canonical order with its outcome
    auto ev = B.ReadEvents(R, expireSeq - 1, 10);
    CHECK(IsOk(ev) && std::get<std::vector<Event>>(ev).size() == 1);
    if (IsOk(ev) && std::get<std::vector<Event>>(ev).size() == 1) {
        const Event& e = std::get<std::vector<Event>>(ev)[0];
        CHECK(e.type == kEventExpire && e.seq == expireSeq && e.payload == "expire" + Rec(9501, 1, 0) + Rec(9502, 1, 1));
    }
    // expired item can never be picked up
    CHECK(ErrOf(A.CommitPickup(fA, seq, PickupRequest{{72, 2}, 9501, 1, hero, 40, ""})) == WErr::AlreadyTaken);
    // expiring it again is a recorded no-op (outcome 2)
    auto ex2 = A.ExpireGroundItems(fA, {73, 2}, seq, {{9501, 1}});
    CHECK(IsOk(ex2) && std::get<uint64_t>(ex2) == seq + 1);
    seq++;
    auto ev2 = B.ReadEvents(R, seq - 1, 10);
    CHECK(IsOk(ev2) && std::get<std::vector<Event>>(ev2).size() == 1 &&
          std::get<std::vector<Event>>(ev2)[0].payload == "expire" + Rec(9501, 1, 2));

    // input validation and refusals write nothing
    CHECK(ErrOf(A.ExpireGroundItems(fA, {73, 3}, seq, {})) == WErr::InvalidInput);
    CHECK(ErrOf(A.ExpireGroundItems(fA, {73, 4}, seq, std::vector<ItemKey>(4097, ItemKey{9503, 1}))) == WErr::InvalidInput);
    CHECK(ErrOf(A.ExpireGroundItems(fA, {73, 5}, seq, {{9503, 1}, {9503, 1}})) == WErr::InvalidInput);  // duplicate
    CHECK(ErrOf(A.ExpireGroundItems(fA, {73, 6}, seq, {{9503, 0}})) == WErr::InvalidInput);
    CHECK(ErrOf(A.ExpireGroundItems(fA, {73, 7}, seq, {{9503, 1}, {99999, 1}})) == WErr::NotFound);
    CHECK(ErrOf(A.ExpireGroundItems(fA, {73, 8}, seq + 5, {{9503, 1}})) == WErr::Conflict);  // wrong expectedSeq
    // an item of another region -> NotOwner
    auto l4 = A.Acquire(R4, nA, ttlMs);
    CHECK(IsOk(l4));
    if (IsOk(l4)) {
        const Fence f4{R4, nA, std::get<Lease>(l4).epoch};
        const uint64_t s4 = std::get<Lease>(l4).committedSeq;
        CHECK(IsOk(A.Append(f4, {74, 1}, s4, {{0, 0, 10, "spawn"}}, {EntityState{8101, 2, 1, 1, true, "m"}})));
        KillRequest k4 = k; k4.request = {74, 2}; k4.entityId = 8101; k4.drops = {{9601, 1, 7, 1, 5.f, 5.f}};
        CHECK(IsOk(A.CommitKill(f4, s4 + 1, k4)));
    }
    CHECK(ErrOf(A.ExpireGroundItems(fA, {73, 9}, seq, {{9503, 1}, {9601, 1}})) == WErr::NotOwner);
    auto s1 = B.LoadRegion(R);
    CHECK(IsOk(s1) && std::get<RegionSnapshot>(s1).lease.committedSeq == seq);  // refusals wrote nothing
    CHECK(IsOk(s1) && std::get<RegionSnapshot>(s1).items.size() == 1 && std::get<RegionSnapshot>(s1).items[0].entityId == 9503);

    // zombie: A's lease expires, B takes over; A's old fence is refused, B expires the rest
    CHECK(lease_expiry::ExpireNow(A, fA));
    auto lb = B.Acquire(R, nB, lease_expiry::kLongTtlMs);
    CHECK(IsOk(lb) && std::get<Lease>(lb).epoch == fA.epoch + 1 && std::get<Lease>(lb).committedSeq == seq);
    CHECK(ErrOf(A.ExpireGroundItems(fA, {73, 10}, seq, {{9503, 1}})) == WErr::NotOwner);
    CHECK(ErrOf(B.ExpireGroundItems(Fence{R, nB, fA.epoch}, {73, 11}, seq, {{9503, 1}})) == WErr::StaleEpoch);
    if (IsOk(lb)) {
        const Fence fB{R, nB, std::get<Lease>(lb).epoch};
        auto exB = B.ExpireGroundItems(fB, {73, 12}, seq, {{9503, 1}});
        CHECK(IsOk(exB) && std::get<uint64_t>(exB) == seq + 1);
        // the old owner's committed request still answers as a replay (outcome known), never re-executes
        auto late = A.ExpireGroundItems(fA, {73, 1}, 0, {{9501, 1}, {9502, 1}});
        CHECK(IsOk(late) && std::get<uint64_t>(late) == expireSeq);
    }
    auto s2 = A.LoadRegion(R);
    CHECK(IsOk(s2) && std::get<RegionSnapshot>(s2).items.empty());  // LoadRegion never returns expired items
}

} // namespace expire_cases
