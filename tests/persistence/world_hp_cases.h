#pragma once
// Shared CheckpointMonsterHp contract cases (schema v8 HP + v11 position, owner: Claude). Run against SQLite (world_store_tests) and
// PostgreSQL (pg_world_store_tests) with identical expectations. The including file defines CHECK.
#include "IWorldStore.h"
#include "world_lease_expiry.h"

#include <chrono>
#include <cmath>
#include <limits>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace hp_cases {

using namespace mmo::store;

template <typename T> inline bool IsOk(const WResult<T>& r) { return std::holds_alternative<T>(r); }
template <typename T> inline WErr ErrOf(const WResult<T>& r) { return IsOk(r) ? WErr::Ok : std::get<WErr>(r); }
template <typename T> inline T Get(const WResult<T>& r) { return IsOk(r) ? std::get<T>(r) : T{}; }

struct Hooks {
    // Installs (true) / removes (false) a trigger that expires EVERY region lease (lease_expires_ms = 0) when a
    // world_entities row is updated: the lease runs out in the middle of the checkpoint transaction.
    std::function<bool(bool)> expireRegionsOnEntityUpdate;
};

inline const EntityState* Find(const RegionSnapshot& s, uint64_t id)
{
    for (const auto& e : s.entities)
        if (e.entityId == id) return &e;
    return nullptr;
}
// checkpointHp of an entity in a LoadRegion result; -1 if the read failed or the entity is missing.
inline int32_t HpOf(const WResult<RegionSnapshot>& r, uint64_t id)
{
    if (!IsOk(r)) return -1;
    const EntityState* e = Find(std::get<RegionSnapshot>(r), id);
    return e ? e->checkpointHp : -1;
}

// Checkpointed position of an entity: true + exact (x, y) match (a float stored and read back is exact).
inline bool PosIs(const WResult<RegionSnapshot>& r, uint64_t id, float x, float y)
{
    if (!IsOk(r)) return false;
    const EntityState* e = Find(std::get<RegionSnapshot>(r), id);
    return e && e->hasCheckpointPos && e->checkpointX == x && e->checkpointY == y;
}
inline bool NoPos(const WResult<RegionSnapshot>& r, uint64_t id)
{
    if (!IsOk(r)) return false;
    const EntityState* e = Find(std::get<RegionSnapshot>(r), id);
    return e && !e->hasCheckpointPos && e->checkpointX == 0 && e->checkpointY == 0;
}

// A and B: two independent connections/stores on the same database (fixture flag AllowUnfencedActorsForTests on
// A). hero: an existing character id. ttlMs: a LONG lease TTL (lease_expiry::kLongTtlMs); the expired-lease case forces expiry by the DB clock.
inline void Run(IWorldStore& A, IWorldStore& B, const Hooks& hk, int64_t hero, uint32_t ttlMs)
{
    const RegionKey R{2, 1, 1}, R2{2, 1, 2}, R3{2, 1, 3};
    const NodeIdentity nA{500, 1}, nB{600, 1};
    auto la = A.Acquire(R, nA, ttlMs);
    auto lb = B.Acquire(R2, nB, ttlMs);
    CHECK(IsOk(la) && IsOk(lb));
    if (!IsOk(la) || !IsOk(lb)) return;
    const Fence fA{R, nA, Get(la).epoch}, fB{R2, nB, Get(lb).epoch};
    uint64_t seq = Get(la).committedSeq;

    // 8201..8203 monsters, 8204 a player (kind 1) in R; 8205 a monster of R2.
    CHECK(IsOk(A.Append(fA, {80, 1}, seq, {{0, 0, 10, "spawn"}},
                        {EntityState{8201, 2, 1, 1, true, "m1"}, EntityState{8202, 2, 1, 1, true, "m2"},
                         EntityState{8203, 2, 1, 1, true, "m3"}, EntityState{8204, 1, 1, 1, true, "p"}})));
    seq++;
    CHECK(IsOk(B.Append(fB, {80, 2}, Get(lb).committedSeq, {{0, 0, 10, "spawn"}}, {EntityState{8205, 2, 1, 1, true, "m5"}})));

    // input validation (nothing written)
    CHECK(ErrOf(A.CheckpointMonsterHp(fA, {})) == WErr::InvalidInput);
    CHECK(ErrOf(A.CheckpointMonsterHp(fA, {{8201, 1, 0}})) == WErr::InvalidInput);        // hp 0 is a death
    CHECK(ErrOf(A.CheckpointMonsterHp(fA, {{8201, 1, -3}})) == WErr::InvalidInput);
    CHECK(ErrOf(A.CheckpointMonsterHp(fA, {{8201, 0, 5}})) == WErr::InvalidInput);
    CHECK(ErrOf(A.CheckpointMonsterHp(fA, {{0, 1, 5}})) == WErr::InvalidInput);
    CHECK(ErrOf(A.CheckpointMonsterHp(fA, {{8201, 1, 5}, {8201, 1, 6}})) == WErr::InvalidInput);  // duplicate entity
    // v11 position validation: finite and |v| <= kMaxCoord (1e7), else the whole batch is refused
    {
        const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
        CHECK(ErrOf(A.CheckpointMonsterHp(fA, {{8201, 1, 5, nan, 1}})) == WErr::InvalidInput);
        CHECK(ErrOf(A.CheckpointMonsterHp(fA, {{8201, 1, 5, 1, nan}})) == WErr::InvalidInput);
        CHECK(ErrOf(A.CheckpointMonsterHp(fA, {{8201, 1, 5, inf, 1}})) == WErr::InvalidInput);
        CHECK(ErrOf(A.CheckpointMonsterHp(fA, {{8201, 1, 5, 1, -inf}})) == WErr::InvalidInput);
        CHECK(ErrOf(A.CheckpointMonsterHp(fA, {{8201, 1, 5, 2.0e7f, 1}})) == WErr::InvalidInput);
        CHECK(ErrOf(A.CheckpointMonsterHp(fA, {{8202, 1, 5, 3, 3}, {8201, 1, 5, 1, -2.0e7f}})) == WErr::InvalidInput);
        auto sv = B.LoadRegion(R);
        CHECK(NoPos(sv, 8201) && NoPos(sv, 8202) && HpOf(sv, 8201) == 0 && HpOf(sv, 8202) == 0);  // nothing written
    }
    {
        std::vector<MonsterHp> big;
        for (uint64_t i = 0; i < 1025; i++) big.push_back({100000 + i, 1, 5});
        CHECK(ErrOf(A.CheckpointMonsterHp(fA, big)) == WErr::InvalidInput);
        big.pop_back();
        CHECK(IsOk(A.CheckpointMonsterHp(fA, big)) && Get(A.CheckpointMonsterHp(fA, big)) == 0);  // 1024: unknown ids skipped
    }

    // only alive monsters of this life in the fenced region are written
    auto c1 = A.CheckpointMonsterHp(fA, {{8201, 1, 40, 12.5f, 33.25f}, {8202, 1, 30, 101.125f, 7.75f}, {8203, 2, 9, 1, 1},
                                         {8204, 1, 10, 2, 2}, {8205, 1, 9, 3, 3}, {9999, 1, 5, 4, 4}});
    CHECK(IsOk(c1) && Get(c1) == 2);
    auto s1 = B.LoadRegion(R);
    CHECK(IsOk(s1));
    if (IsOk(s1)) {
        const auto& snap = std::get<RegionSnapshot>(s1);
        const EntityState *a = Find(snap, 8201), *b = Find(snap, 8202), *c = Find(snap, 8203), *p = Find(snap, 8204);
        CHECK(a && a->checkpointHp == 40 && a->version == 1 && a->state == "m1");  // version/state untouched
        CHECK(b && b->checkpointHp == 30);
        CHECK(c && c->checkpointHp == 0);   // stale/newer generation ignored
        CHECK(p && p->checkpointHp == 0);   // not a monster
        CHECK(snap.lease.committedSeq == seq);  // no event, no sequence change
    }
    CHECK(PosIs(s1, 8201, 12.5f, 33.25f) && PosIs(s1, 8202, 101.125f, 7.75f));
    CHECK(NoPos(s1, 8203) && NoPos(s1, 8204));  // stale generation / not a monster: no position either
    auto s5 = B.LoadRegion(R2);
    CHECK(HpOf(s5, 8205) == 0 && NoPos(s5, 8205));  // other region untouched
    // last writer wins; idempotent
    CHECK(Get(A.CheckpointMonsterHp(fA, {{8201, 1, 41, 13.5f, 34.5f}})) == 1);
    CHECK(Get(A.CheckpointMonsterHp(fA, {{8201, 1, 41, 13.5f, 34.5f}})) == 1);
    {
        auto sl = B.LoadRegion(R);
        CHECK(HpOf(sl, 8201) == 41 && PosIs(sl, 8201, 13.5f, 34.5f));
    }

    // dead monster untouched: kill 8202, then a checkpoint of that life writes nothing and reports nothing
    KillRequest k;
    k.request = {80, 3}; k.entityId = 8202; k.generation = 1; k.killerCharacterId = hero;
    k.finalState = "m2 dead"; k.eventPayload = "kill";
    auto ko = A.CommitKill(fA, seq, k);
    CHECK(IsOk(ko));
    seq++;
    CHECK(IsOk(A.CheckpointMonsterHp(fA, {{8202, 1, 12, 50, 50}})) && Get(A.CheckpointMonsterHp(fA, {{8202, 1, 12, 50, 50}})) == 0);
    auto s2 = B.LoadRegion(R);
    CHECK(NoPos(s2, 8202));  // dead: its position checkpoint is never reported
    if (IsOk(s2)) {
        const EntityState* b = Find(std::get<RegionSnapshot>(s2), 8202);
        CHECK(b && !b->alive && b->checkpointHp == 0 && b->state == "m2 dead" && b->version == 2);
    } else {
        CHECK(false);
    }

    // respawn (generation 2): the old life's checkpoint is void; a stale-generation checkpoint is ignored
    CHECK(IsOk(A.Append(fA, {80, 4}, seq, {{0, 0, 11, "respawn"}}, {EntityState{8202, 2, 2, 1, true, "m2b"}})));
    seq++;
    CHECK(IsOk(A.Append(fA, {80, 5}, seq, {{0, 0, 11, "respawn"}}, {EntityState{8201, 2, 2, 1, true, "m1b"}})));
    seq++;
    auto s3 = B.LoadRegion(R);
    CHECK(HpOf(s3, 8201) == 0);  // 41 belonged to generation 1
    CHECK(NoPos(s3, 8201) && NoPos(s3, 8202));  // respawn voids the old life's position too
    CHECK(Get(A.CheckpointMonsterHp(fA, {{8201, 1, 20, 60, 60}, {8202, 1, 20, 61, 61}})) == 0);
    {
        auto sg = B.LoadRegion(R);
        CHECK(NoPos(sg, 8201) && NoPos(sg, 8202));  // stale-generation positions ignored
    }
    CHECK(Get(A.CheckpointMonsterHp(fA, {{8201, 2, 21, 70.5f, 80.5f}, {8202, 2, 22, -5.25f, 9999999.0f}})) == 2);
    auto s4 = B.LoadRegion(R);
    CHECK(HpOf(s4, 8201) == 21 && HpOf(s4, 8202) == 22);
    CHECK(PosIs(s4, 8201, 70.5f, 80.5f) && PosIs(s4, 8202, -5.25f, 9999999.0f));

    // fences: foreign owner, wrong epoch, foreign region -> refused, nothing written
    CHECK(ErrOf(B.CheckpointMonsterHp(Fence{R, nB, fA.epoch}, {{8201, 2, 1, 1, 1}})) == WErr::NotOwner);
    CHECK(ErrOf(A.CheckpointMonsterHp(Fence{R, nA, fA.epoch + 1}, {{8201, 2, 1}})) == WErr::StaleEpoch);
    CHECK(ErrOf(A.CheckpointMonsterHp(Fence{R2, nA, fB.epoch}, {{8205, 1, 1}})) == WErr::NotOwner);
    CHECK(ErrOf(B.CheckpointMonsterHp(Fence{R2, nB, fB.epoch + 1}, {{8205, 1, 1}})) == WErr::StaleEpoch);
    CHECK(ErrOf(A.CheckpointMonsterHp(Fence{R3, nA, 1}, {{8201, 2, 1}})) == WErr::NotOwner);  // never acquired
    auto s6 = B.LoadRegion(R);
    CHECK(HpOf(s6, 8201) == 21 && PosIs(s6, 8201, 70.5f, 80.5f));  // fence refusal: position unchanged
    auto s7 = B.LoadRegion(R2);
    CHECK(HpOf(s7, 8205) == 0);

    // expired lease (by the DB clock) -> ExpiredLease
    {
        auto l3 = A.Acquire(R3, nA, ttlMs);
        CHECK(IsOk(l3));
        if (IsOk(l3)) {
            const Fence f3{R3, nA, Get(l3).epoch};
            CHECK(IsOk(A.Append(f3, {80, 6}, Get(l3).committedSeq, {{0, 0, 10, "spawn"}}, {EntityState{8206, 2, 1, 1, true, "m6"}})));
            CHECK(lease_expiry::ExpireNow(A, f3));
            CHECK(ErrOf(A.CheckpointMonsterHp(f3, {{8206, 1, 3}})) == WErr::ExpiredLease);
            auto s8 = B.LoadRegion(R3);
            CHECK(HpOf(s8, 8206) == 0);
        }
    }

    // final fence: the lease runs out DURING the transaction (trigger on the entity update) -> ExpiredLease, rolled back
    CHECK(hk.expireRegionsOnEntityUpdate && hk.expireRegionsOnEntityUpdate(true));
    CHECK(ErrOf(A.CheckpointMonsterHp(fA, {{8201, 2, 7, 1.5f, 2.5f}})) == WErr::ExpiredLease);
    CHECK(hk.expireRegionsOnEntityUpdate(false));
    auto s9 = B.LoadRegion(R);
    CHECK(HpOf(s9, 8201) == 21 && PosIs(s9, 8201, 70.5f, 80.5f));  // rolled back (HP and position)
    // the trigger's own lease expiry was rolled back with it: the lease is still valid
    CHECK(Get(A.CheckpointMonsterHp(fA, {{8201, 2, 8, 3.5f, 4.5f}})) == 1);
    {
        auto sz = B.LoadRegion(R);
        CHECK(HpOf(sz, 8201) == 8 && PosIs(sz, 8201, 3.5f, 4.5f));
    }
    CHECK(IsOk(A.Release(fA)));
    CHECK(IsOk(B.Release(fB)));
}

// ---- v10 -> v11 upgrade of an EXISTING database (schema v11 adds world_entities.cx/cy).
// SeedV10 runs on the raw v10 database: 8301 alive monster with a v10 HP checkpoint (hp 25, gen 1), 8302 alive
// without one, 8303 dead with a stale checkpoint. trueLit: the engine's boolean/int literal for alive=1.
inline bool SeedV10(const std::function<bool(const std::string&)>& exec, const std::string& trueLit, const std::string& falseLit)
{
    return exec("INSERT INTO world_entities(world_id, entity_id, map_id, region_id, kind, generation, version, alive, state,"
                " hp, hp_generation) VALUES (3, 8301, 1, 1, 2, 1, 1, " + trueLit + ", '', 25, 1),"
                " (3, 8302, 1, 1, 2, 1, 1, " + trueLit + ", '', 0, 0), (3, 8303, 1, 1, 2, 1, 2, " + falseLit + ", '', 9, 1)");
}
// After the upgrade (store opened at v11): existing rows keep their HP checkpoint and report NO position; a new
// checkpoint writes HP + position; the dead row stays untouched.
inline void CheckAfterV11Upgrade(IWorldStore& S)
{
    const RegionKey R{3, 1, 1};
    const NodeIdentity n{700, 1};
    auto s0 = S.LoadRegion(R);
    CHECK(IsOk(s0) && std::get<RegionSnapshot>(s0).entities.size() == 3);
    CHECK(HpOf(s0, 8301) == 25 && NoPos(s0, 8301));
    CHECK(HpOf(s0, 8302) == 0 && NoPos(s0, 8302));
    CHECK(HpOf(s0, 8303) == 0 && NoPos(s0, 8303));
    auto l = S.Acquire(R, n, lease_expiry::kLongTtlMs);
    CHECK(IsOk(l));
    if (!IsOk(l)) return;
    const Fence f{R, n, Get(l).epoch};
    CHECK(Get(S.CheckpointMonsterHp(f, {{8301, 1, 24, 10.5f, 20.5f}, {8302, 1, 30, 11.0f, 21.0f}, {8303, 1, 5, 1, 1}})) == 2);
    auto s1 = S.LoadRegion(R);
    CHECK(HpOf(s1, 8301) == 24 && PosIs(s1, 8301, 10.5f, 20.5f));
    CHECK(HpOf(s1, 8302) == 30 && PosIs(s1, 8302, 11.0f, 21.0f));
    CHECK(HpOf(s1, 8303) == 0 && NoPos(s1, 8303));
    CHECK(IsOk(s1) && std::get<RegionSnapshot>(s1).lease.committedSeq == 0);
    CHECK(IsOk(S.Release(f)));
}

} // namespace hp_cases
