// WorldStore contract tests (owner: Claude). Two Database connections on one file stand in for two nodes.
// Usage: world_store_tests <scratch dir>
#include "WorldStore.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

using namespace mmo;
using namespace mmo::store;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#include "world_expire_cases.h"
#include "world_actor_cases.h"
#include "world_hp_cases.h"
#include "world_head_cases.h"
#include "world_lease_expiry.h"
#include "sqlite3.h"

template <typename T> static bool Ok(const WResult<T>& r) { return std::holds_alternative<T>(r); }
template <typename T> static WErr Err(const WResult<T>& r) { return Ok(r) ? WErr::Ok : std::get<WErr>(r); }
template <typename T> static const T& V(const WResult<T>& r) { return std::get<T>(r); }

static void Run(const std::string& dir)
{
    const std::string path = dir + "/world_store_test.db";
    for (const char* s : {"", "-wal", "-shm"}) std::remove((path + s).c_str());
    auto dbA = persist::Database::Open(path);
    auto dbB = persist::Database::Open(path);
    CHECK(dbA.ok() && dbB.ok());
    if (!dbA.ok() || !dbB.ok()) return;
    CHECK(dbA.value()->SchemaVersion() == 15);
    WorldStore A(*dbA.value(), mmo::persist::kRawHandleForTest), B(*dbB.value(), mmo::persist::kRawHandleForTest);
    // Fixtures below commit kills/pickups without a character lease; actor_cases turns the flag off for its cases.
    A.AllowUnfencedActorsForTests(true);
    B.AllowUnfencedActorsForTests(true);

    // A character to receive rewards/items.
    persist::AccountRepo acc(*dbA.value(), 1000);
    persist::CharacterRepo chars(*dbA.value());
    auto aid = acc.Create("worlduser", "password1");
    CHECK(aid.ok());
    auto cid = chars.Create(aid.value(), "Looter", 0);
    auto cid2 = chars.Create(aid.value(), "Rival", 0);
    CHECK(cid.ok() && cid2.ok());
    const int64_t hero = cid.value(), rival = cid2.value();

    const RegionKey R{1, 1, 7};
    const NodeIdentity nA{100, 1}, nB{200, 1};

    // --- leases. "Valid" windows use a long TTL; expiry is forced by the DB clock (lease_expiry::ExpireNow), so no
    // check depends on how fast this process is scheduled (world_store_tests was flaky under ctest -j8 on WSL).
    constexpr uint32_t kTtl = lease_expiry::kLongTtlMs;
    auto la = A.Acquire(R, nA, kTtl);
    CHECK(Ok(la) && V(la).epoch == 1 && V(la).committedSeq == 0);
    CHECK(Ok(la) && V(la).expiresAtMs == V(la).dbNowMs + kTtl);        // expiry = DB clock + TTL, exactly
    CHECK(Err(B.Acquire(R, nB, kTtl)) == WErr::LeaseHeld);         // valid lease of another node
    auto again = A.Acquire(R, nA, kTtl);
    CHECK(Ok(again) && V(again).epoch == 1);                         // idempotent re-acquire
    CHECK(Ok(again) && Ok(la) && V(again).expiresAtMs == V(la).expiresAtMs);  // ... lease unchanged
    Fence fA{R, nA, 1};
    auto rn = A.Renew(fA, kTtl);
    CHECK(Ok(rn) && V(rn).expiresAtMs == V(rn).dbNowMs + kTtl);
    CHECK(Err(B.Renew(Fence{R, nB, 1}, kTtl)) == WErr::NotOwner);
    CHECK(Err(A.Renew(Fence{R, nA, 9}, kTtl)) == WErr::StaleEpoch);
    CHECK(Err(A.Acquire(R, {0, 1}, kTtl)) == WErr::InvalidInput);

    // --- append, sequence, idempotent retry, no regression
    EntityState mob{5001, 2, 1, 1, true, "hp=100"};
    auto s1 = A.Append(fA, {1, 1}, 0, {{0, 0, 10, "spawn"}}, {mob});
    CHECK(Ok(s1) && V(s1) == 1);
    auto s1r = A.Append(fA, {1, 1}, 0, {{0, 0, 10, "spawn"}}, {mob});   // retry after unknown outcome
    CHECK(Ok(s1r) && V(s1r) == 1);
    CHECK(Err(A.Append(fA, {1, 2}, 0, {{0, 0, 11, "x"}}, {})) == WErr::Conflict);  // stale expectedSeq
    mob.version = 1;
    CHECK(Err(A.Append(fA, {1, 3}, 1, {{0, 0, 11, "x"}}, {mob})) == WErr::Conflict);  // version not increased
    mob.version = 2; mob.state = "hp=40";
    CHECK(V(A.Append(fA, {1, 4}, 1, {{0, 0, 11, "dmg"}}, {mob})) == 2);
    auto ev = B.ReadEvents(R, 0, 10);
    CHECK(Ok(ev) && V(ev).size() == 2 && V(ev)[1].seq == 2 && V(ev)[1].epoch == 1 && V(ev)[1].payload == "dmg");

    auto before = chars.Load(hero);  // snapshot taken BEFORE any grant (dataVersion 0)
    CHECK(before.ok() && before.value().dataVersion == 0);

    // --- kill: one reward per life, drops stored, replay returns original outcome
    KillRequest k;
    k.request = {2, 1}; k.entityId = 5001; k.generation = 1; k.killerCharacterId = hero;
    k.expReward = 50; k.goldReward = 30; k.drops = {{9001, 1, 7, 2}}; k.eventPayload = "kill"; k.finalState = "hp=0";
    auto ko = A.CommitKill(fA, 2, k);
    CHECK(Ok(ko) && !V(ko).replayed && V(ko).seq == 3);
    auto kr = A.CommitKill(fA, 2, k);                                  // same request, stale seq: still replay
    CHECK(Ok(kr) && V(kr).replayed && V(kr).seq == 3);
    KillRequest k2 = k; k2.request = {2, 2}; k2.killerCharacterId = rival;
    CHECK(Err(A.CommitKill(fA, 3, k2)) == WErr::Conflict);           // same life, different killer request
    KillRequest kOld = k; kOld.request = {2, 3}; kOld.generation = 0;
    CHECK(Err(A.CommitKill(fA, 3, kOld)) == WErr::InvalidInput);     // generation 0 is never valid
    auto heroRec = chars.Load(hero);
    CHECK(heroRec.ok() && heroRec.value().exp == 50 && heroRec.value().gold == 30);  // rewarded exactly once

    // --- a snapshot older than the grant cannot overwrite it; a reloaded one can
    CHECK(chars.Save(before.value()).error() == persist::Error::StaleSnapshot);
    auto fresh = chars.Load(hero);
    CHECK(fresh.ok() && fresh.value().dataVersion == 1 && fresh.value().gold == 30);
    CHECK(chars.Save(fresh.value()).ok());
    CHECK(chars.Load(hero).value().gold == 30);

    // --- pickup: single winner, replay, inventory full consumes nothing
    PickupRequest p{{3, 1}, 9001, 1, hero, 40, "pickup"};
    PickupRequest q{{3, 2}, 9001, 1, rival, 40, "pickup"};
    auto po = A.CommitPickup(fA, 3, p);
    CHECK(Ok(po) && V(po).seq == 4 && V(po).slot == 0);
    CHECK(Err(A.CommitPickup(fA, 4, q)) == WErr::AlreadyTaken);
    auto pr = A.CommitPickup(fA, 2, p);                                // replay with stale seq
    CHECK(Ok(pr) && V(pr).replayed && V(pr).slot == 0);
    CHECK(Err(A.CommitPickup(fA, 4, PickupRequest{{3, 1}, 9002, 1, hero, 40, ""})) == WErr::Conflict);  // id reuse
    heroRec = chars.Load(hero);
    CHECK(heroRec.value().inventory.size() == 1 && heroRec.value().inventory[0].itemId == 7 && heroRec.value().inventory[0].count == 2);
    // full inventory (maxSlots 1, slot 0 used, different item): rejected and the item stays on the ground
    KillRequest k3; k3.finalState = "hp=0"; k3.request = {2, 9}; k3.entityId = 5001; k3.generation = 2; k3.killerCharacterId = hero;
    mob.generation = 2; mob.version = 1; mob.alive = true;
    CHECK(V(A.Append(fA, {1, 5}, 4, {{0, 0, 12, "respawn"}}, {mob})) == 5);  // respawn: same id, generation 2
    KillRequest stale = k; stale.request = {2, 8};                   // late attack on the previous life (gen 1)
    CHECK(Err(A.CommitKill(fA, 5, stale)) == WErr::Conflict);
    k3.drops = {{9002, 1, 8, 1}, {9003, 1, 8, 1}};
    CHECK(V(A.CommitKill(fA, 5, k3)).seq == 6);
    CHECK(Ok(A.CommitPickup(fA, 6, PickupRequest{{3, 3}, 9002, 1, rival, 40, ""})));  // seq 7
    // hero: slot 0 holds item 7, maxSlots 1, item 8 does not stack -> InventoryFull, nothing consumed
    CHECK(Err(A.CommitPickup(fA, 7, PickupRequest{{3, 4}, 9003, 1, hero, 1, ""})) == WErr::InventoryFull);
    CHECK(Err(A.CommitPickup(fA, 7, PickupRequest{{3, 5}, 9003, 7, hero, 40, ""})) == WErr::NotFound);  // wrong generation

    // --- reused RequestId with any different field is Conflict (never a replayed success)
    KillRequest noState = k; noState.request = {2, 70}; noState.finalState.clear();
    CHECK(Err(A.CommitKill(fA, 7, noState)) == WErr::InvalidInput);
    KillRequest kMod = k; kMod.goldReward = 999;
    CHECK(Err(A.CommitKill(fA, 7, kMod)) == WErr::Conflict);
    PickupRequest pMod = p; pMod.characterId = rival;
    CHECK(Err(A.CommitPickup(fA, 7, pMod)) == WErr::Conflict);
    CHECK(Err(A.Append(fA, {1, 1}, 0, {{0, 0, 10, "spawn-changed"}}, {})) == WErr::Conflict);
    // lifecycle: kind immutable; same-generation dead -> alive refused; id shared with a ground item refused
    EntityState bad = mob; bad.generation = 2; bad.version = 9; bad.kind = 3;
    CHECK(Err(A.Append(fA, {1, 20}, 7, {{0, 0, 15, "k"}}, {bad})) == WErr::Conflict);
    EntityState revive = mob; revive.generation = 2; revive.version = 9; revive.alive = true;
    CHECK(Err(A.Append(fA, {1, 21}, 7, {{0, 0, 15, "r"}}, {revive})) == WErr::Conflict);
    CHECK(Err(A.Append(fA, {1, 22}, 7, {{0, 0, 15, "c"}}, {EntityState{9003, 2, 1, 1, true, ""}})) == WErr::Conflict);
    CHECK(Err(A.Append(fA, {1, 23}, 7, {{0, 0, 0, "zero type"}}, {})) == WErr::InvalidInput);
    CHECK(Err(A.Append(fA, {1, 24}, 7, {{0, 0, 1, ""}}, {EntityState{1, 2, 0, 1, true, ""}})) == WErr::InvalidInput);
    // rewards saturate at the game's uint32 range
    KillRequest big; big.finalState = "hp=0"; big.request = {2, 50}; big.entityId = 5001; big.generation = 3; big.killerCharacterId = hero;
    big.expReward = 0xffffffffLL; big.goldReward = 0xffffffffLL;
    EntityState g3 = mob; g3.generation = 3; g3.version = 1; g3.alive = true;
    CHECK(V(A.Append(fA, {1, 25}, 7, {{0, 0, 12, "respawn3"}}, {g3})) == 8);
    CHECK(Ok(A.CommitKill(fA, 8, big)));
    heroRec = chars.Load(hero);
    CHECK(heroRec.ok() && heroRec.value().exp == 0xffffffffLL && heroRec.value().gold == 0xffffffffLL);

    // --- only monsters give kill rewards; maxSlots bounded
    CHECK(Ok(A.Append(fA, {1, 30}, 9, {{0, 0, 1, "pc"}}, {EntityState{6001, 1, 1, 1, true, ""}})));
    KillRequest kp; kp.finalState = "hp=0"; kp.request = {2, 60}; kp.entityId = 6001; kp.generation = 1; kp.killerCharacterId = hero;
    CHECK(Err(A.CommitKill(fA, 10, kp)) == WErr::InvalidInput);
    CHECK(Err(A.CommitPickup(fA, 10, PickupRequest{{3, 60}, 9003, 1, hero, 257, ""})) == WErr::InvalidInput);

    // --- failover: lease expires by DB clock, B takes over with epoch 2, A is fenced
    CHECK(Err(B.Acquire(R, nB, kTtl)) == WErr::LeaseHeld);          // still valid right before the forced expiry
    CHECK(lease_expiry::ExpireNow(A, fA));
    auto lb = B.Acquire(R, nB, kTtl);
    CHECK(Ok(lb) && V(lb).epoch == 2 && V(lb).committedSeq >= 6);
    const uint64_t seqB = V(lb).committedSeq;
    CHECK(Err(A.Append(fA, {1, 6}, seqB, {{0, 0, 13, "zombie"}}, {})) == WErr::NotOwner);
    CHECK(Err(A.Renew(fA, kTtl)) == WErr::NotOwner);
    auto snap = B.LoadRegion(R);
    CHECK(Ok(snap) && V(snap).lease.epoch == 2 && V(snap).entities.size() == 2 && V(snap).entities[0].entityId == 5001 &&
          !V(snap).entities[0].alive && V(snap).entities[0].generation == 3 && V(snap).entities[0].state == "hp=0");
    CHECK(Ok(snap) && V(snap).items.size() == 1 && V(snap).items[0].entityId == 9003);  // taken items never resurrected
    Fence fB{R, nB, 2};
    auto sb = B.Append(fB, {1, 7}, seqB, {{0, 0, 14, "resume"}}, {});
    CHECK(Ok(sb) && V(sb) == seqB + 1);                              // sequence continues across epochs

    // --- an expired owner stops (fail-stop) even without a new owner
    const RegionKey R2{1, 1, 8};
    CHECK(Ok(A.Acquire(R2, nA, kTtl)));
    Fence fA2{R2, nA, 1};
    CHECK(Ok(A.Append(fA2, {4, 2}, 0, {{0, 0, 1, "early"}}, {})));   // control: valid before the forced expiry
    CHECK(lease_expiry::ExpireNow(A, fA2));
    CHECK(Err(A.Append(fA2, {4, 1}, 1, {{0, 0, 1, "late"}}, {})) == WErr::ExpiredLease);
    CHECK(Err(A.Renew(fA2, kTtl)) == WErr::ExpiredLease);
    auto re = A.Acquire(R2, {100, 2}, kTtl);                         // restarted node (new boot): new epoch
    CHECK(Ok(re) && V(re).epoch == 2);
    CHECK(Ok(A.Release(Fence{R2, {100, 2}, 2})));
    auto after = B.Acquire(R2, nB, kTtl);
    CHECK(Ok(after) && V(after).epoch == 3);                          // released lease is immediately available

    // --- entity owned by another region cannot be written from here
    CHECK(Ok(B.Append(Fence{R2, nB, 3}, {5, 1}, 1, {{0, 0, 1, "e"}}, {EntityState{7777, 2, 1, 1, true, ""}})));
    CHECK(Err(B.Append(fB, {5, 2}, seqB + 1, {{0, 0, 1, "steal"}}, {EntityState{7777, 2, 1, 2, true, ""}})) == WErr::NotOwner);

    // --- ground item expiry + drop positions (same cases as pg_world_store_tests)
    expire_cases::Run(A, B, rival, kTtl);

    // --- durable monster HP checkpoint (schema v8; same cases as pg_world_store_tests)
    {
        sqlite3* h = dbA.value()->Handle();
        hp_cases::Hooks hk;
        hk.expireRegionsOnEntityUpdate = [h](bool on) {
            const char* sql = on ? "CREATE TEMP TRIGGER hp_expire AFTER UPDATE ON main.world_entities BEGIN"
                                   " UPDATE world_regions SET lease_expires_ms = 0; END"
                                 : "DROP TRIGGER temp.hp_expire";
            return sqlite3_exec(h, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
        };
        hp_cases::Run(A, B, hk, hero, kTtl);
    }

    // --- ReadRegionHead (hot standby tail read; same cases as pg_world_store_tests)
    {
        sqlite3* h = dbA.value()->Handle();
        head_cases::Hooks hk;
        hk.withWriterLock = [h](const RegionKey&, const std::function<void()>& fn) {
            if (sqlite3_exec(h, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK) return false;
            fn();
            return sqlite3_exec(h, "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK;
        };
        head_cases::Run(A, B, hk, kTtl);
    }

    // --- actor (character lease) fence of CommitKill / CommitPickup (same cases as pg_world_store_tests)
    {
        sqlite3* h = dbA.value()->Handle();
        auto exec = [h](const std::string& sql) { return sqlite3_exec(h, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK; };
        const std::string now = "CAST(unixepoch('subsec') * 1000 AS INTEGER)";
        actor_cases::Hooks hk;
        hk.setLease = [&](int64_t ch, uint64_t node, uint64_t boot, uint64_t epoch, int64_t in) {
            return exec("INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) VALUES(" +
                        std::to_string(ch) + "," + std::to_string(node) + "," + std::to_string(boot) + "," + std::to_string(epoch) +
                        "," + now + "+(" + std::to_string(in) + ")) ON CONFLICT(character_id) DO UPDATE SET owner_node=excluded.owner_node,"
                        " owner_boot=excluded.owner_boot, epoch=excluded.epoch, expires_db_ms=excluded.expires_db_ms");
        };
        hk.readChar = [h](int64_t ch, actor_cases::CharRow& out) {
            sqlite3_stmt* s = nullptr;
            const std::string sql = "SELECT exp, gold, data_version, (SELECT COALESCE(SUM(count),0) FROM inventory WHERE character_id=" +
                                    std::to_string(ch) + ") FROM characters WHERE id=" + std::to_string(ch);
            if (sqlite3_prepare_v2(h, sql.c_str(), -1, &s, nullptr) != SQLITE_OK) return false;
            const bool ok = sqlite3_step(s) == SQLITE_ROW;
            if (ok) { out.exp = sqlite3_column_int64(s, 0); out.gold = sqlite3_column_int64(s, 1);
                      out.dataVersion = sqlite3_column_int64(s, 2); out.inventoryTotal = sqlite3_column_int64(s, 3); }
            sqlite3_finalize(s);
            return ok;
        };
        hk.setInventorySlot = [&](int64_t ch, int slot, int item, int64_t count) {
            return exec("DELETE FROM inventory WHERE character_id=" + std::to_string(ch)) &&
                   exec("INSERT INTO inventory(character_id, slot, item_id, count) VALUES(" + std::to_string(ch) + "," +
                        std::to_string(slot) + "," + std::to_string(item) + "," + std::to_string(count) + ")");
        };
        hk.expireLeasesOnEvent = [&](bool on) {
            return on ? exec("CREATE TEMP TRIGGER actor_expire AFTER INSERT ON main.world_events BEGIN"
                             " UPDATE character_leases SET expires_db_ms = 0; END")
                      : exec("DROP TRIGGER temp.actor_expire");
        };
        hk.allowUnfenced = [&](bool on) { A.AllowUnfencedActorsForTests(on); };
        actor_cases::Run(A, hk, hero, rival);
    }
}

// v10 -> v11 upgrade (monster position checkpoint columns) of an existing database with world entities.
static void RunUpgradeV10(const std::string& dir)
{
    const std::string up = dir + "/world_upgrade10_test.db";
    for (const char* sfx : {"", "-wal", "-shm"}) std::remove((up + sfx).c_str());
    {
        auto v10 = persist::Database::OpenAtVersionForTest(up, 10);
        CHECK(v10.ok() && v10.value()->SchemaVersion() == 10);
        if (!v10.ok()) return;
        sqlite3* h = v10.value()->Handle();
        CHECK(hp_cases::SeedV10([h](const std::string& q) { return sqlite3_exec(h, q.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK; },
                                "1", "0"));
    }
    {
        auto db = persist::Database::OpenAtVersionForTest(up, 15);
        CHECK(db.ok() && db.value()->SchemaVersion() == 15);
        if (db.ok()) {
            WorldStore S(*db.value(), mmo::persist::kRawHandleForTest);
            hp_cases::CheckAfterV11Upgrade(S);
        }
    }
    for (const char* sfx : {"", "-wal", "-shm"}) std::remove((up + sfx).c_str());
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        Run(argc > 1 ? argv[1] : ".");
        RunUpgradeV10(argc > 1 ? argv[1] : ".");
    } catch (const std::exception& e) {
        std::printf("FAIL exception: %s\n", e.what());
        return 1;
    }
    std::printf("world_store_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
