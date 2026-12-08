#pragma once
// Shared actor-fence cases of CommitKill / CommitPickup for every WorldStore backend (owner: Claude).
// Include after CHECK is defined. The store under test (A) must have AllowUnfencedActorsForTests OFF while these
// run; Hooks::allowUnfenced switches it (the backend test turns it back on for its other fixtures).
#include "IWorldStore.h"
#include "WorldStoreCommon.h"

#include <algorithm>
#include <functional>
#include <string>
#include <variant>

namespace actor_cases {

using namespace mmo::store;

struct CharRow {
    int64_t exp = -1, gold = -1, dataVersion = -1, inventoryTotal = -1;
};

struct Hooks {
    // Upsert the character lease row: expires = DB now + expiresInMs (negative = already expired).
    std::function<bool(int64_t ch, uint64_t node, uint64_t boot, uint64_t epoch, int64_t expiresInMs)> setLease;
    std::function<bool(int64_t ch, CharRow& out)> readChar;
    // Replaces the whole inventory with one stack (raw SQL: data_version unchanged).
    std::function<bool(int64_t ch, int slot, int itemId, int64_t count)> setInventorySlot;
    // Arms/disarms a trigger that expires every character lease when a world event is inserted (i.e. AFTER the
    // first actor check, before COMMIT): proves the final check right before COMMIT.
    std::function<bool(bool on)> expireLeasesOnEvent;
    std::function<void(bool on)> allowUnfenced;
};

template <typename T> bool IsOkR(const WResult<T>& r) { return std::holds_alternative<T>(r); }
template <typename T> WErr ErrR(const WResult<T>& r) { return IsOkR(r) ? WErr::Ok : std::get<WErr>(r); }

inline bool SameChar(const CharRow& a, const CharRow& b)
{
    return a.exp == b.exp && a.gold == b.gold && a.dataVersion == b.dataVersion && a.inventoryTotal == b.inventoryTotal;
}

inline void Run(IWorldStore& A, const Hooks& h, int64_t hero, int64_t rival)
{
    h.allowUnfenced(false);
    const RegionKey R{1, 1, 21};
    const NodeIdentity region{700, 1};
    auto la = A.Acquire(R, region, 60000);
    CHECK(IsOkR(la));
    if (!IsOkR(la)) return;
    const Fence f{R, region, std::get<Lease>(la).epoch};
    uint64_t seq = std::get<Lease>(la).committedSeq;
    CHECK(IsOkR(A.Append(f, {900, 1}, seq, {{0, 0, 10, "spawn"}}, {EntityState{8801, 2, 1, 1, true, "m"}})));
    seq++;

    const uint64_t node = 31, boot = 77;
    CHECK(h.setLease(hero, node, boot, 5, 60000));
    CharRow before;
    CHECK(h.readChar(hero, before));

    KillRequest k;
    k.request = {901, 1}; k.entityId = 8801; k.generation = 1; k.killerCharacterId = hero;
    k.expReward = 10; k.goldReward = 3; k.finalState = "dead"; k.eventPayload = "kill";
    k.drops = {{8851, 1, 7, 1, 1.f, 2.f}};
    k.actor = {hero, node, boot, 5, before.dataVersion};

    auto unchanged = [&](const char* what) {
        CharRow now;
        CHECK(h.readChar(hero, now) && SameChar(now, before));
        auto snap = A.LoadRegion(R);
        CHECK(IsOkR(snap));
        if (!IsOkR(snap)) return;
        const auto& s = std::get<RegionSnapshot>(snap);
        CHECK(s.lease.committedSeq == seq);
        bool alive = false;
        for (const auto& e : s.entities) if (e.entityId == 8801) alive = e.alive;
        CHECK(alive);
        CHECK(s.items.empty());
        (void)what;
    };

    // Shape: missing fence (flag off), wrong character, zero node/boot/epoch, negative expected version.
    { KillRequest x = k; x.actor = ActorFence{}; CHECK(ErrR(A.CommitKill(f, seq, x)) == WErr::InvalidInput); }
    { KillRequest x = k; x.actor.characterId = rival; CHECK(ErrR(A.CommitKill(f, seq, x)) == WErr::InvalidInput); }
    { KillRequest x = k; x.actor.node = 0; CHECK(ErrR(A.CommitKill(f, seq, x)) == WErr::InvalidInput); }
    { KillRequest x = k; x.actor.boot = 0; CHECK(ErrR(A.CommitKill(f, seq, x)) == WErr::InvalidInput); }
    { KillRequest x = k; x.actor.epoch = 0; CHECK(ErrR(A.CommitKill(f, seq, x)) == WErr::InvalidInput); }
    { KillRequest x = k; x.actor.expectedDataVersion = -1; CHECK(ErrR(A.CommitKill(f, seq, x)) == WErr::InvalidInput); }
    // A drop count above the shared stack bound is invalid input.
    { KillRequest x = k; x.drops[0].count = int32_t(detail::kMaxStack + 1); CHECK(ErrR(A.CommitKill(f, seq, x)) == WErr::InvalidInput); }
    unchanged("shape");

    // Lease of another owner / another epoch -> ActorNotOwner; expired -> ActorLeaseExpired; version -> mismatch.
    { KillRequest x = k; x.actor.node = 32; CHECK(ErrR(A.CommitKill(f, seq, x)) == WErr::ActorNotOwner); }
    { KillRequest x = k; x.actor.boot = 78; CHECK(ErrR(A.CommitKill(f, seq, x)) == WErr::ActorNotOwner); }
    { KillRequest x = k; x.actor.epoch = 4; CHECK(ErrR(A.CommitKill(f, seq, x)) == WErr::ActorNotOwner); }
    { KillRequest x = k; x.actor.expectedDataVersion = before.dataVersion + 1;
      CHECK(ErrR(A.CommitKill(f, seq, x)) == WErr::ActorVersionMismatch); }
    unchanged("not owner / version");
    CHECK(h.setLease(hero, node, boot, 5, -1));
    CHECK(ErrR(A.CommitKill(f, seq, k)) == WErr::ActorLeaseExpired);
    unchanged("expired");
    // No lease row at all for the rival.
    { KillRequest x = k; x.killerCharacterId = rival; x.actor.characterId = rival; x.request = {901, 9};
      CHECK(ErrR(A.CommitKill(f, seq, x)) == WErr::ActorNotOwner); }
    unchanged("no lease row");

    // The final check right before COMMIT: the lease expires during the transaction -> everything rolled back.
    CHECK(h.setLease(hero, node, boot, 5, 60000));
    CHECK(h.expireLeasesOnEvent(true));
    CHECK(ErrR(A.CommitKill(f, seq, k)) == WErr::ActorLeaseExpired);
    CHECK(h.expireLeasesOnEvent(false));
    unchanged("final check");

    // Valid fence: committed, outcome carries data_version after the grant.
    CHECK(h.setLease(hero, node, boot, 5, 60000));
    auto ko = A.CommitKill(f, seq, k);
    CHECK(IsOkR(ko));
    if (!IsOkR(ko)) return;
    CHECK(!std::get<KillOutcome>(ko).replayed && std::get<KillOutcome>(ko).seq == seq + 1);
    CHECK(std::get<KillOutcome>(ko).characterDataVersion == before.dataVersion + 1);
    seq++;
    CharRow afterKill;
    CHECK(h.readChar(hero, afterKill) && afterKill.dataVersion == before.dataVersion + 1 && afterKill.exp == std::min<int64_t>(detail::kMaxCharValue, before.exp + 10));
    // Replay of the committed id after the lease moved on: historical outcome, actor fence NOT re-checked.
    CHECK(h.setLease(hero, 99, 99, 6, -1));
    auto kr = A.CommitKill(f, seq, k);
    CHECK(IsOkR(kr) && std::get<KillOutcome>(kr).replayed && std::get<KillOutcome>(kr).seq == seq &&
          std::get<KillOutcome>(kr).characterDataVersion == 0);

    // ---- pickup of the drop
    CHECK(h.setLease(hero, node, boot, 6, 60000));
    PickupRequest p;
    p.request = {902, 1}; p.entityId = 8851; p.generation = 1; p.characterId = hero; p.maxSlots = 40; p.eventPayload = "pickup";
    p.actor = {hero, node, boot, 6, afterKill.dataVersion};
    { PickupRequest x = p; x.actor = ActorFence{}; CHECK(ErrR(A.CommitPickup(f, seq, x)) == WErr::InvalidInput); }
    { PickupRequest x = p; x.actor.characterId = rival; CHECK(ErrR(A.CommitPickup(f, seq, x)) == WErr::InvalidInput); }
    { PickupRequest x = p; x.actor.epoch = 5; CHECK(ErrR(A.CommitPickup(f, seq, x)) == WErr::ActorNotOwner); }
    { PickupRequest x = p; x.actor.expectedDataVersion = afterKill.dataVersion - 1;
      CHECK(ErrR(A.CommitPickup(f, seq, x)) == WErr::ActorVersionMismatch); }
    CHECK(h.expireLeasesOnEvent(true));
    CHECK(ErrR(A.CommitPickup(f, seq, p)) == WErr::ActorLeaseExpired);
    CHECK(h.expireLeasesOnEvent(false));
    CHECK(h.setLease(hero, node, boot, 6, -1));
    CHECK(ErrR(A.CommitPickup(f, seq, p)) == WErr::ActorLeaseExpired);
    {
        CharRow now;
        CHECK(h.readChar(hero, now) && SameChar(now, afterKill));
        auto snap = A.LoadRegion(R);
        CHECK(IsOkR(snap) && std::get<RegionSnapshot>(snap).lease.committedSeq == seq &&
              std::get<RegionSnapshot>(snap).items.size() == 1);
    }
    // Stack bound shared with saves: an existing stack at the bound refuses (+1 would exceed it).
    CHECK(h.setLease(hero, node, boot, 6, 60000));
    CHECK(h.setInventorySlot(hero, 0, 7, detail::kMaxStack));
    CharRow full;
    CHECK(h.readChar(hero, full));
    p.actor.expectedDataVersion = full.dataVersion;
    CHECK(ErrR(A.CommitPickup(f, seq, p)) == WErr::InventoryFull);
    // One below the bound: exactly reaches it -> Ok.
    CHECK(h.setInventorySlot(hero, 0, 7, detail::kMaxStack - 1));
    CHECK(h.readChar(hero, full));
    p.actor.expectedDataVersion = full.dataVersion;
    auto po = A.CommitPickup(f, seq, p);
    CHECK(IsOkR(po) && std::get<PickupOutcome>(po).slot == 0 && std::get<PickupOutcome>(po).characterDataVersion == full.dataVersion + 1);
    CharRow afterPickup;
    CHECK(h.readChar(hero, afterPickup) && afterPickup.dataVersion == full.dataVersion + 1 &&
          afterPickup.inventoryTotal == detail::kMaxStack);
    auto pr = A.CommitPickup(f, seq, p);  // replay (no actor re-check)
    CHECK(IsOkR(pr) && std::get<PickupOutcome>(pr).replayed && std::get<PickupOutcome>(pr).characterDataVersion == 0);
    CHECK(IsOkR(A.Release(f)));
    h.allowUnfenced(true);
}

} // namespace actor_cases
