// Live shared-world authority tests (owner: Claude). Socket-free: WorldAuthority decisions + WorldService end to end
// on a SQLite file (the same WorldStore the game server uses with --db <file>).
// Usage: world_authority_tests <scratch dir>
#include "Backends.h"
#include "Persistence.h"
#include "WorldAuthority.h"
#include "WorldService.h"
#include "WorldStore.h"

#include <unordered_set>
#include <atomic>
#include <chrono>
#include <limits>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <algorithm>
#include <thread>

using namespace mmo;
using namespace mmo::core;
using namespace mmo::core::world;
using store::WErr;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

// Forwards to a real store; can turn the reply of the next CommitKill / Append into Io AFTER it committed
// (a lost COMMIT acknowledgement), or fail it with Io BEFORE writing.
class FlakyStore final : public store::IWorldStore {
public:
    explicit FlakyStore(std::unique_ptr<store::IWorldStore> s) : s_(std::move(s)) {}
    std::atomic<int> killIoAfterCommit{0}, killIoBefore{0}, appendIoAfterCommit{0}, expireIoAfterCommit{0};
    std::atomic<int> expireCalls{0};
    store::WResult<store::Lease> Acquire(const store::RegionKey& r, const store::NodeIdentity& w, uint32_t t) override { return s_->Acquire(r, w, t); }
    std::atomic<int> renewCalls{0}, renewLoss{0};
    store::WResult<store::Lease> Renew(const store::Fence& f, uint32_t t) override
    {
        ++renewCalls;
        if (renewLoss > 0) { --renewLoss; return WErr::ExpiredLease; }
        return s_->Renew(f, t);
    }
    store::WResult<persist::Unit> Release(const store::Fence& f) override { return s_->Release(f); }
    store::WResult<uint64_t> Append(const store::Fence& f, const store::RequestId& q, uint64_t s, std::vector<store::Event> e,
                                    const std::vector<store::EntityState>& u) override
    {
        auto r = s_->Append(f, q, s, std::move(e), u);
        if (appendIoAfterCommit > 0 && std::holds_alternative<uint64_t>(r)) { --appendIoAfterCommit; return WErr::Io; }
        return r;
    }
    store::WResult<store::KillOutcome> CommitKill(const store::Fence& f, uint64_t s, const store::KillRequest& k) override
    {
        if (killIoBefore > 0) { --killIoBefore; return WErr::Io; }
        auto r = s_->CommitKill(f, s, k);
        if (killIoAfterCommit > 0 && std::holds_alternative<store::KillOutcome>(r)) { --killIoAfterCommit; return WErr::Io; }
        return r;
    }
    store::WResult<store::PickupOutcome> CommitPickup(const store::Fence& f, uint64_t s, const store::PickupRequest& p) override { return s_->CommitPickup(f, s, p); }
    store::WResult<uint64_t> ExpireGroundItems(const store::Fence& f, const store::RequestId& q, uint64_t s,
                                               const std::vector<store::ItemKey>& items) override
    {
        ++expireCalls;
        auto r = s_->ExpireGroundItems(f, q, s, items);
        if (expireIoAfterCommit > 0 && std::holds_alternative<uint64_t>(r)) { --expireIoAfterCommit; return WErr::Io; }
        return r;
    }
    std::atomic<int> hpCalls{0}, hpIoBefore{0}, hpLoss{0};
    std::atomic<size_t> hpLargestBatch{0};
    store::WResult<uint32_t> CheckpointMonsterHp(const store::Fence& f, const std::vector<store::MonsterHp>& b) override
    {
        ++hpCalls;
        if (b.size() > hpLargestBatch) hpLargestBatch = b.size();
        if (hpIoBefore > 0) { --hpIoBefore; return WErr::Io; }
        if (hpLoss > 0) { --hpLoss; return WErr::StaleEpoch; }
        return s_->CheckpointMonsterHp(f, b);
    }
    store::WResult<store::RegionSnapshot> LoadRegion(const store::RegionKey& r) override { return s_->LoadRegion(r); }
    store::WResult<std::vector<store::Event>> ReadEvents(const store::RegionKey& r, uint64_t a, uint32_t m) override { return s_->ReadEvents(r, a, m); }
    store::WResult<store::RegionHead> ReadRegionHead(const store::RegionKey& r) override { return s_->ReadRegionHead(r); }
private:
    std::unique_ptr<store::IWorldStore> s_;
};

// Test-owned SQLite world store with AllowUnfencedActorsForTests(true) (same shape as StoreFactory's).
class FixtureSqliteStore final : public store::IWorldStore {
public:
    explicit FixtureSqliteStore(std::unique_ptr<persist::Database> db) : db_(std::move(db)), s_(*db_, mmo::persist::kRawHandleForTest) { s_.AllowUnfencedActorsForTests(true); }
    store::WResult<store::Lease> Acquire(const store::RegionKey& r, const store::NodeIdentity& w, uint32_t t) override { return s_.Acquire(r, w, t); }
    store::WResult<store::Lease> Renew(const store::Fence& f, uint32_t t) override { return s_.Renew(f, t); }
    store::WResult<persist::Unit> Release(const store::Fence& f) override { return s_.Release(f); }
    store::WResult<uint64_t> Append(const store::Fence& f, const store::RequestId& q, uint64_t s, std::vector<store::Event> e,
                                    const std::vector<store::EntityState>& u) override { return s_.Append(f, q, s, std::move(e), u); }
    store::WResult<store::KillOutcome> CommitKill(const store::Fence& f, uint64_t s, const store::KillRequest& k) override { return s_.CommitKill(f, s, k); }
    store::WResult<store::PickupOutcome> CommitPickup(const store::Fence& f, uint64_t s, const store::PickupRequest& p) override { return s_.CommitPickup(f, s, p); }
    store::WResult<uint64_t> ExpireGroundItems(const store::Fence& f, const store::RequestId& q, uint64_t s, const std::vector<store::ItemKey>& i) override { return s_.ExpireGroundItems(f, q, s, i); }
    store::WResult<uint32_t> CheckpointMonsterHp(const store::Fence& f, const std::vector<store::MonsterHp>& b) override { return s_.CheckpointMonsterHp(f, b); }
    store::WResult<store::RegionSnapshot> LoadRegion(const store::RegionKey& r) override { return s_.LoadRegion(r); }
    store::WResult<std::vector<store::Event>> ReadEvents(const store::RegionKey& r, uint64_t a, uint32_t m) override { return s_.ReadEvents(r, a, m); }
    store::WResult<store::RegionHead> ReadRegionHead(const store::RegionKey& r) override { return s_.ReadRegionHead(r); }
private:
    std::unique_ptr<persist::Database> db_;
    store::WorldStore s_;
};

constexpr uint32_t kMap = 7;
constexpr uint32_t kMonsters = 5;

WorldService::Config MakeConfig(const std::string& url, uint64_t node, uint64_t boot, FlakyStore** flaky = nullptr)
{
    WorldService::Config c;
    const BackendOpeners o = MakeBackendOpeners(url, 1000, mmo::store::StoreOptions{});
    // These fixtures have no character leases: a test-owned SQLite store with the fixture-only flag accepts
    // kills/pickups without an ActorFence (StoreFactory / the live server never set it; the fenced path is covered by
    // world_store_tests / pg_world_store_tests).
    (void)o;
    auto unfenced = [url](std::string& e) -> std::unique_ptr<store::IWorldStore> {
        if (url.rfind("sqlite:", 0) != 0) { e = "fixture expects sqlite:"; return nullptr; }
        auto db = persist::Database::Open(url.substr(7));
        if (!db.ok()) { e = "open failed"; return nullptr; }
        return std::make_unique<FixtureSqliteStore>(std::move(db.value()));
    };
    if (flaky) {
        c.opener = [flaky, unfenced](std::string& e) -> std::unique_ptr<store::IWorldStore> {
            auto s = unfenced(e);
            if (!s) return nullptr;
            auto f = std::make_unique<FlakyStore>(std::move(s));
            *flaky = f.get();
            return f;
        };
    } else {
        c.opener = unfenced;
    }
    c.region = RegionOf(kMap);
    c.node = {node, boot};
    c.ttlMs = 1500;
    c.renewMs = 300;
    c.marginMs = 400;
    c.ioRetryDelayMs = 1;
    return c;
}

std::vector<WorldService::Reply> Settle(WorldService& s)
{
    s.Flush();
    return s.DrainReplies();
}

int64_t ExpOf(persist::Database& db, int64_t id)
{
    persist::CharacterRepo chars(db);
    auto r = chars.Load(id);
    return r.ok() ? r.value().exp : -1;
}

// Startup sequence of the game server (StartWorldAuthority), minus the game entities.
RegionPlan Boot(WorldService& s, const store::RegionSnapshot& snap, WorldLedger& ledger)
{
    RegionPlan plan = PlanRegion(snap, kMap, kMonsters);
    std::vector<store::EntityState> ups;
    for (uint32_t wire : plan.create)
        ups.push_back({MonsterEntityId(kMap, wire), kMonsterKind, 1, 1, true, EncodeMonsterState({1, 10.f + wire, 20.f, 50})});
    if (!ups.empty()) {
        CHECK(s.PostAppend(0, ledger.NextRequest(), {{0, 0, kEventSpawn, "spawn"}}, ups));
        auto reps = Settle(s);
        CHECK(reps.size() == 1 && reps[0].error == WErr::Ok);
        for (uint32_t wire : plan.create) {
            plan.monsters[wire - 1].generation = 1;
            plan.monsters[wire - 1].version = 1;
            plan.monsters[wire - 1].alive = true;
        }
    }
    return plan;
}

void PureTests()
{
    // A shorter restart configuration must not lose a persisted reservation during planning.
    {
        store::RegionSnapshot snapshot;
        store::GroundItem item;
        item.entityId = 123; item.generation = 4; item.itemId = 12; item.count = 1;
        item.lootOwner = 7; item.lootPublicAtDbMs = 4600000;
        snapshot.items.push_back(item);
        const auto restored = PlanRegion(snapshot, 1, 0);
        CHECK(restored.items.size() == 1);
        CHECK(restored.items[0].lootOwner == 7 && restored.items[0].lootPublicAtDbMs == 4600000);
        const RestoredItem legacyAggregate{123, 4, 0, 12, 1, true, 1, 2};
        CHECK(legacyAggregate.hasPosition && legacyAggregate.x == 1 && legacyAggregate.y == 2 && legacyAggregate.lootOwner == 0);
    }

    // Ids: monsters and drops never collide; drops round-trip and are unique per (monster, generation, index).
    CHECK(MonsterEntityId(3, 9) == ((3ull << 32) | 9));
    uint32_t wire = 0;
    CHECK(MonsterWireOf(3, MonsterEntityId(3, 9), wire) && wire == 9);
    CHECK(!MonsterWireOf(4, MonsterEntityId(3, 9), wire));
    uint64_t d1 = 0, d2 = 0, d3 = 0;
    CHECK(DropEntityId(3, 9, 1, 0, d1) && DropEntityId(3, 9, 2, 0, d2) && DropEntityId(3, 10, 1, 0, d3));
    CHECK(d1 != d2 && d1 != d3 && d2 != d3 && (d1 >> 63) == 1);
    uint32_t m = 0, w = 0, idx = 0;
    uint64_t g = 0;
    CHECK(DecodeDropEntityId(d2, m, w, g, idx) && m == 3 && w == 9 && g == 2 && idx == 0);
    CHECK(!DropEntityId(3, 9, kMaxDropGeneration + 1, 0, d1));
    CHECK(!DropEntityId(kMaxMapId + 1, 9, 1, 0, d1));
    CHECK(!DropEntityId(3, kMaxMonsterWire + 1, 1, 0, d1));

    MonsterState st{4, 12.5f, 99.25f, 321}, back;
    CHECK(DecodeMonsterState(EncodeMonsterState(st), back) && back.type == 4 && back.hp == 321 && back.x == 12.5f && back.y == 99.25f);
    CHECK(!DecodeMonsterState("garbage", back) && !DecodeMonsterState("m1 1 nan 2 3", back) && !DecodeMonsterState("m1 1 2 3 4 x", back));

    CHECK(Classify(WErr::Ok) == WriteClass::Committed);
    CHECK(Classify(WErr::Io) == WriteClass::Unknown);
    CHECK(Classify(WErr::Conflict) == WriteClass::Refused);
    CHECK(Classify(WErr::NotOwner) == WriteClass::LeaseLost && Classify(WErr::StaleEpoch) == WriteClass::LeaseLost &&
          Classify(WErr::ExpiredLease) == WriteClass::LeaseLost);
    CHECK(ClassifyPickup(WErr::Ok) == PickupAction::Grant);
    CHECK(ClassifyPickup(WErr::AlreadyTaken) == PickupAction::Gone && ClassifyPickup(WErr::NotFound) == PickupAction::Gone);
    CHECK(ClassifyPickup(WErr::InventoryFull) == PickupAction::InventoryFull);
    CHECK(ClassifyPickup(WErr::Io) == PickupAction::Unknown);
    CHECK(ClassifyPickup(WErr::ExpiredLease) == PickupAction::FailStop);
    CHECK(ClassifyPickup(WErr::InvalidInput) == PickupAction::Refused);

    CHECK(GrantInMemory(true, true, false, false, false));
    CHECK(!GrantInMemory(false, true, false, false, false));  // offline: DB row already has it
    CHECK(!GrantInMemory(true, true, true, false, false));    // held: reload decides
    CHECK(!GrantInMemory(true, true, false, true, false));    // reload in flight: could double
    CHECK(!GrantInMemory(true, true, false, false, true));    // character lease lost

    // Fail-stop rule: lost, or within the safety margin of the local deadline.
    CHECK(LeaseUsable(false, 1000, 5000, 3000));
    CHECK(!LeaseUsable(false, 2000, 5000, 3000));
    CHECK(!LeaseUsable(true, 0, 5000, 3000));

    // Ledger: a kill reply is consumed once (a replayed/duplicated reply grants nothing).
    WorldLedger L(42);
    std::vector<MonsterLife> lives(2);
    lives[0].generation = lives[1].generation = 1;
    L.SetMonsters(lives);
    PendingKill k;
    k.request = L.NextRequest();
    k.monsterWire = 1;
    k.generation = 1;
    k.exp = 10;
    CHECK(k.request.hi == 42 && k.request.lo == (((uint64_t)L.Nonce() << 32) | 1) &&
          L.NextRequest().lo == (((uint64_t)L.Nonce() << 32) | 2));
    CHECK(L.BeginKill(k));
    CHECK(!L.BeginKill(k));                                  // same life cannot be killed twice
    PendingKill k2 = k;
    k2.generation = 2;
    k2.monsterWire = 2;
    CHECK(!L.BeginKill(k2));                                 // wrong generation
    PendingKill out;
    CHECK(L.TakeKill(k.request, out) && out.exp == 10);
    CHECK(!L.TakeKill(k.request, out));                      // replayed reply: nothing to grant
    CHECK(L.Monster(1)->killPending);                        // until resolved: no respawn
    L.ResolveKill(1);
    CHECK(!L.Monster(1)->killPending && !L.Monster(1)->alive);

    // RequestId nonce: two processes with the SAME boot id (standalone --boot-id reused) never share an id.
    {
        WorldLedger a(0x1234, 0xA0000001u), b(0x1234, 0xB0000002u);
        std::unordered_set<uint64_t> seen;
        bool disjoint = true;
        for (int i = 0; i < 1000; i++) {
            const store::RequestId ra = a.NextRequest(), rb = b.NextRequest();
            disjoint = disjoint && ra.hi == 0x1234 && rb.hi == 0x1234 && seen.insert(ra.lo).second && seen.insert(rb.lo).second;
        }
        CHECK(disjoint && seen.size() == 2000);
        CHECK((a.NextRequest().lo >> 32) == 0xA0000001u && (b.NextRequest().lo >> 32) == 0xB0000002u);
        // Drawn nonces: two default-constructed ledgers differ (CSPRNG + clock; a collision is ~2^-32).
        WorldLedger d1(0x1234), d2(0x1234);
        CHECK(d1.Nonce() != d2.Nonce());
        CHECK(!(d1.NextRequest() == d2.NextRequest()));
        // A retry of one operation reuses its id: the id lives in the pending entry and the reply matches it exactly.
        std::vector<MonsterLife> one(1);
        one[0].generation = 1;
        a.SetMonsters(one);
        PendingKill rk;
        rk.request = a.NextRequest();
        rk.monsterWire = 1;
        rk.generation = 1;
        const store::RequestId first = rk.request;
        CHECK(a.BeginKill(rk));
        CHECK(a.FindKill(first) != nullptr && a.FindKill(first)->request == first);  // retry posts the same id
        PendingKill got;
        CHECK(!a.TakeKill(store::RequestId{ first.hi, first.lo + 1 }, got));          // a different id matches nothing
        CHECK(a.TakeKill(first, got) && got.request == first);
        // Counter exhaustion: fail-stop, never a wrap back onto ids already used by this process.
        WorldLedger e(7, 5u);
        e.SetCounterForTest(UINT32_MAX - 1);
        store::RequestId last;
        CHECK(e.TryNextRequest(last) && last.lo == ((5ull << 32) | UINT32_MAX));
        store::RequestId none{ 1, 1 };
        CHECK(!e.TryNextRequest(none) && none.hi == 1 && none.lo == 1);               // nothing produced
        CHECK(!e.TryNextRequest(none));                                              // stays exhausted
    }

    // Pickup: a second attempt on the same item is refused locally while the first is pending.
    PendingPickup p1, p2;
    p1.request = L.NextRequest();
    p1.itemWire = 5;
    p2 = p1;
    p2.request = L.NextRequest();
    p2.characterId = 2;
    CHECK(L.BeginPickup(p1));
    CHECK(!L.BeginPickup(p2));
    PendingPickup po;
    CHECK(L.TakePickup(p1.request, po) && !L.TakePickup(p1.request, po));
    CHECK(L.PickupPending(5));  // still pending until resolved (unknown outcomes stay pending)
    L.ResolvePickup(5);
    CHECK(L.BeginPickup(p2));

    // ExpiryBatcher: one batch in flight, dedupe, bounded size, Io -> same id + same items, lease gate.
    {
        uint64_t ids = 0;
        auto newId = [&] { return store::RequestId{77, ++ids}; };
        ExpiryBatcher b(2, 100);
        store::RequestId id;
        std::vector<store::ItemKey> items;
        CHECK(!b.Next(true, 0, newId, id, items));                    // nothing queued
        b.Add({1, 1}); b.Add({2, 1}); b.Add({3, 1}); b.Add({1, 1});   // duplicate ignored
        b.Add({0, 1});                                                // invalid ignored
        CHECK(b.Queued() == 3);
        CHECK(!b.Next(false, 0, newId, id, items));                   // lease not usable: nothing posted
        CHECK(b.Next(true, 0, newId, id, items) && items.size() == 2 && id.lo == 1);
        b.Posted();
        CHECK(!b.Next(true, 0, newId, id, items));                    // one batch in flight
        b.Add({2, 1});                                                // in flight: ignored
        CHECK(b.Queued() == 1);
        CHECK(b.OnReply({77, 99}, WErr::Ok, 0) == ExpireAction::Stale);
        CHECK(b.OnReply({77, 1}, WErr::Io, 10) == ExpireAction::Retry);
        CHECK(!b.Next(true, 50, newId, id, items));                   // retry delay
        CHECK(b.Next(true, 110, newId, id, items) && id.lo == 1 && items.size() == 2 &&
              items[0].entityId == 1 && items[1].entityId == 2);      // same id, same items
        b.PostFailed(110);                                            // queue full
        CHECK(!b.Next(true, 150, newId, id, items));
        CHECK(b.Next(true, 210, newId, id, items) && id.lo == 1);
        b.Posted();
        CHECK(b.OnReply({77, 1}, WErr::Ok, 220) == ExpireAction::Done);
        CHECK(b.OnReply({77, 1}, WErr::Ok, 220) == ExpireAction::Stale);  // duplicate reply
        CHECK(b.Next(true, 220, newId, id, items) && id.lo == 2 && items.size() == 1 && items[0].entityId == 3);
        b.Posted();
        CHECK(b.OnReply({77, 2}, WErr::NotFound, 230) == ExpireAction::Dropped && !b.HasBatch());
        b.Add({1, 1});                                                // after Done it may be queued again
        CHECK(b.Next(true, 240, newId, id, items) && id.lo == 3);
        b.Posted();
        CHECK(b.OnReply({77, 3}, WErr::ExpiredLease, 250) == ExpireAction::FailStop);
    }
    // Restored item placement: stored position, else monster patrol point, else map center.
    {
        RestoredItem it;
        float x = 0, y = 0;
        it.hasPosition = true; it.x = 3.5f; it.y = 4.5f;
        PlaceRestoredItem(it, 100, 100, true, 50, 60, x, y);
        CHECK(x == 3.5f && y == 4.5f);
        it.x = 150;  // outside the map: not trusted
        PlaceRestoredItem(it, 100, 100, true, 50, 60, x, y);
        CHECK(x == 50 && y == 60);
        it.hasPosition = false;
        PlaceRestoredItem(it, 100, 100, false, 0, 0, x, y);
        CHECK(x == 50 && y == 50);
    }
    // Actor refusals (character lease / data_version) are a refusal, never a region lease loss.
    for (WErr e : {WErr::ActorNotOwner, WErr::ActorLeaseExpired, WErr::ActorVersionMismatch}) {
        CHECK(IsActorRefusal(e) && Classify(e) == WriteClass::Refused && ClassifyPickup(e) == PickupAction::Refused);
        CHECK(!IsWorldLeaseLoss(e));
    }
    CHECK(!IsActorRefusal(WErr::Conflict) && !IsActorRefusal(WErr::Io));
    // Grant gate (Codex 032 #1): posted only with durable saves, clean economy state, no other grant in flight.
    {
        GrantGateInput in;
        in.online = true; in.leaseUsable = true; in.maxWaitMs = 5000;
        CHECK(GateWorldGrant(in) == GrantGate::Post);
        // Exact repro: potion consumed in memory, Save(v0,count0) not yet durable -> the kill must wait.
        GrantGateInput r = in; r.savesPending = true;
        CHECK(GateWorldGrant(r) == GrantGate::Wait);
        r = in; r.economyDirty = true;  // consumed, not even posted yet
        CHECK(GateWorldGrant(r) == GrantGate::Wait);
        r = in; r.grantInFlight = true; CHECK(GateWorldGrant(r) == GrantGate::Wait);
        r = in; r.held = true; CHECK(GateWorldGrant(r) == GrantGate::Wait);
        r = in; r.fenced = true; CHECK(GateWorldGrant(r) == GrantGate::Wait);
        r = in; r.reloadInFlight = true; CHECK(GateWorldGrant(r) == GrantGate::Wait);
        r = in; r.savesPending = true; r.waitedMs = 5000; CHECK(GateWorldGrant(r) == GrantGate::Refuse);  // bounded
        r = in; r.online = false; CHECK(GateWorldGrant(r) == GrantGate::Refuse);
        r = in; r.leaseLost = true; CHECK(GateWorldGrant(r) == GrantGate::Refuse);
        r = in; r.leaseUsable = false; CHECK(GateWorldGrant(r) == GrantGate::Refuse);  // no valid local lease: fail closed
    }
    // Committed grant application (Codex 031): in memory only for the same session + epoch + exact before-version.
    {
        GrantApplyInput in;
        in.online = true; in.sameSession = true; in.postedEpoch = 3; in.currentEpoch = 3;
        in.memVersion = 7; in.expectedBefore = 7; in.committedAfter = 8;
        CHECK(DecideGrantApply(in) == GrantApply::InMemory);
        GrantApplyInput r = in; r.committedAfter = 0;  // replay: before-version from the request
        CHECK(DecideGrantApply(r) == GrantApply::InMemory);
        // Delayed reply after a relogin (new session; the new session loaded the row incl. the grant): no double.
        r = in; r.sameSession = false; r.memVersion = 8;
        CHECK(DecideGrantApply(r) == GrantApply::Reload);
        r = in; r.sameSession = false; r.memVersion = 7;  // relogin loaded before the commit: still reload, never guess
        CHECK(DecideGrantApply(r) == GrantApply::Reload);
        r = in; r.currentEpoch = 4; CHECK(DecideGrantApply(r) == GrantApply::Reload);  // lease handoff in between
        // Delayed reply after an authoritative reload that already contains the grant: memVersion == after.
        r = in; r.memVersion = 8; CHECK(DecideGrantApply(r) == GrantApply::Reload);
        r = in; r.held = true; CHECK(DecideGrantApply(r) == GrantApply::Reload);
        r = in; r.reloadInFlight = true; CHECK(DecideGrantApply(r) == GrantApply::Reload);
        r = in; r.committedAfter = 10; CHECK(DecideGrantApply(r) == GrantApply::Reload);  // inconsistent outcome
        r = in; r.online = false; CHECK(DecideGrantApply(r) == GrantApply::Nothing);
        r = in; r.leaseLost = true; CHECK(DecideGrantApply(r) == GrantApply::Nothing);
        r = in; r.postedEpoch = 0; r.currentEpoch = 0; CHECK(DecideGrantApply(r) == GrantApply::Reload);  // unfenced
    }
    // ExpiryBatcher backlog cap: overflow is reported (caller fail-stops), never silently dropped.
    {
        ExpiryBatcher b(2, 0, 3);
        CHECK(b.Add({1, 1}) && b.Add({2, 1}) && b.Add({3, 1}));
        CHECK(b.Add({2, 1}));            // duplicate: already known, fine
        CHECK(!b.Overflowed());
        CHECK(!b.Add({4, 1}) && b.Overflowed() && b.Backlog() == 3);
        store::RequestId id;
        std::vector<store::ItemKey> items;
        uint64_t n = 0;
        CHECK(b.Next(true, 0, [&] { return store::RequestId{5, ++n}; }, id, items) && items.size() == 2);
        b.Posted();
        CHECK(!b.Add({4, 1}));           // the in-flight batch still counts
        CHECK(b.OnReply(id, WErr::Ok, 0) == ExpireAction::Done && b.Backlog() == 1);
        CHECK(b.Add({4, 1}) && b.Backlog() == 2);
        ExpiryBatcher big;  // default cap 65536
        bool all = true;
        for (uint64_t i = 1; i <= ExpiryBatcher::kDefaultMaxBacklog; i++) all = all && big.Add({i, 1});
        CHECK(all && !big.Add({ExpiryBatcher::kDefaultMaxBacklog + 1, 1}) && big.Overflowed());
    }
    // WorldItemIndex: an item that expires locally while its pickup is pending keeps its identity until the pickup
    // is decided; a later Refused / InventoryFull / unknown-resolved finalize drops it (no leak).
    {
        WorldItemIndex idx;
        CHECK(idx.Add(10, 900, 1) && !idx.Add(11, 900, 1) && idx.KnowsEntity(900));
        idx.Forget(10, true);            // local expiry while the pickup is pending: kept for the reply
        CHECK(idx.Find(10) != nullptr && idx.Size() == 1);
        idx.FinalizePickup(10, false);   // pickup Refused after the item expired locally: identity dropped
        CHECK(idx.Find(10) == nullptr && !idx.KnowsEntity(900) && idx.Size() == 0);
        CHECK(idx.Add(12, 901, 1));
        idx.FinalizePickup(12, true);    // still on the ground locally: stays
        CHECK(idx.Find(12) != nullptr);
    }
    // AbortKill: a kill that never reached the DB leaves the life alive.
    {
        WorldLedger ledger(9);
        MonsterLife life;
        life.generation = 2;
        ledger.SetMonsters({life});
        PendingKill k;
        k.request = ledger.NextRequest(); k.monsterWire = 1; k.generation = 2; k.killerCharacterId = 5;
        CHECK(ledger.BeginKill(k) && !ledger.Monster(1)->alive && ledger.Monster(1)->killPending);
        CHECK(ledger.FindKill(k.request) != nullptr);
        PendingKill out;
        CHECK(ledger.TakeKill(k.request, out));
        ledger.AbortKill(1);
        CHECK(ledger.Monster(1)->alive && !ledger.Monster(1)->killPending && ledger.FindKill(k.request) == nullptr);
    }
}

void EndToEnd(const std::string& dir)
{
    const std::string path = dir + "/world_authority_test.db";
    for (const char* s : {"", "-wal", "-shm"}) std::remove((path + s).c_str());
    auto db = persist::Database::Open(path);
    CHECK(db.ok());
    if (!db.ok()) return;
    persist::AccountRepo acc(*db.value(), 1000);
    persist::CharacterRepo chars(*db.value());
    auto aid = acc.Create("authuser", "password1");
    CHECK(aid.ok());
    const int64_t hero = chars.Create(aid.value(), "Hero", 0).value();
    const int64_t rival = chars.Create(aid.value(), "Rival", 0).value();
    const std::string url = "sqlite:" + path;

    uint64_t dropId = 0;
    {
        // --- startup on an empty region persists the spawn table (generation 1).
        auto st = WorldService::Start(MakeConfig(url, 1, 11));
        CHECK(st.service != nullptr);
        if (!st.service) return;
        WorldService& A = *st.service;
        CHECK(st.snapshot.entities.empty() && st.lease.epoch >= 1);
        WorldLedger ledger(11);
        RegionPlan plan = Boot(A, st.snapshot, ledger);
        CHECK(plan.create.size() == kMonsters);
        ledger.SetMonsters(plan.monsters);

        // --- a second process on the same region is refused (LeaseHeld), even the same node with a new boot
        //     after waiting for the TTL (the first owner keeps renewing).
        auto other = WorldService::Start(MakeConfig(url, 2, 21));
        CHECK(!other.service && other.error == WErr::LeaseHeld);
        auto sameNode = WorldService::Start(MakeConfig(url, 1, 12));
        CHECK(!sameNode.service && sameNode.error == WErr::LeaseHeld);
        CHECK(A.LeaseUsableNow());  // renewals kept it alive meanwhile

        // --- kill once -> reward once, even if the reply is replayed.
        PendingKill k;
        k.request = ledger.NextRequest();
        k.monsterWire = 2;
        k.entityId = MonsterEntityId(kMap, 2);
        k.generation = 1;
        k.killerCharacterId = hero;
        k.exp = 30;
        k.gold = 15;
        CHECK(DropEntityId(kMap, 2, 1, 0, dropId));
        k.drops.push_back({dropId, 4, 1, 1.f, 2.f});
        CHECK(ledger.BeginKill(k));
        store::KillRequest req{k.request, k.entityId, 1, hero, 30, 15, {{dropId, 1, 4, 1}},
                               EncodeMonsterState({1, 12.f, 20.f, 0}), "kill"};
        const int64_t exp0 = ExpOf(*db.value(), hero);
        CHECK(A.PostKill(2, req));
        CHECK(A.PostKill(2, req));  // the same request delivered twice (replay)
        auto reps = Settle(A);
        CHECK(reps.size() == 2);
        int granted = 0;
        for (const auto& r : reps) {
            CHECK(r.error == WErr::Ok);
            PendingKill got;
            if (ledger.TakeKill(r.request, got) && Classify(r.error) == WriteClass::Committed) granted += int(got.exp);
        }
        CHECK(granted == 30);
        CHECK(reps.size() == 2 && !reps[0].kill.replayed && reps[1].kill.replayed);
        CHECK(ExpOf(*db.value(), hero) == exp0 + 30);  // DB granted exactly once

        // Another request for the same life is refused definitively (no reward).
        store::KillRequest again = req;
        again.request = ledger.NextRequest();
        again.drops.clear();
        CHECK(A.PostKill(2, again));
        reps = Settle(A);
        CHECK(reps.size() == 1 && reps[0].error == WErr::Conflict && Classify(reps[0].error) == WriteClass::Refused);
        CHECK(ExpOf(*db.value(), hero) == exp0 + 30);

        // --- pickup race between two characters: exactly one winner.
        store::PickupRequest ph{ledger.NextRequest(), dropId, 1, hero, 50, "pickup"};
        store::PickupRequest pr{ledger.NextRequest(), dropId, 1, rival, 50, "pickup"};
        CHECK(A.PostPickup(1, ph) && A.PostPickup(1, pr));
        reps = Settle(A);
        CHECK(reps.size() == 2);
        int winners = 0, gone = 0;
        for (const auto& r : reps) {
            if (ClassifyPickup(r.error) == PickupAction::Grant) ++winners;
            if (ClassifyPickup(r.error) == PickupAction::Gone) ++gone;
        }
        CHECK(winners == 1 && gone == 1);

        CHECK(A.CommittedSeq() == 3);  // spawn, kill, pickup (replay and refusals commit nothing)
        A.Stop(true);  // graceful: releases the lease
    }
    {
        // --- restart: same monsters (same ids); the killed life stays dead until a respawn generation is committed.
        FlakyStore* flaky = nullptr;
        auto st = WorldService::Start(MakeConfig(url, 1, 13, &flaky));
        CHECK(st.service != nullptr && flaky != nullptr);
        if (!st.service || !flaky) return;
        WorldService& B = *st.service;
        WorldLedger ledger(13);
        RegionPlan plan = Boot(B, st.snapshot, ledger);
        CHECK(plan.create.empty() && plan.ignored == 0);
        CHECK(plan.monsters[1].generation == 1 && !plan.monsters[1].alive && plan.monsters[1].hasState);
        CHECK(plan.monsters[0].alive && plan.monsters[0].generation == 1 && plan.monsters[0].state.x == 11.f);
        CHECK(plan.items.empty());  // the drop was picked up
        ledger.SetMonsters(plan.monsters);

        // Respawn = same entity id, generation + 1.
        store::EntityState up{MonsterEntityId(kMap, 2), kMonsterKind, 2, 1, true, EncodeMonsterState({1, 12.f, 20.f, 50})};
        CHECK(B.PostAppend(2, ledger.NextRequest(), {{0, 0, kEventRespawn, "respawn"}}, {up}));
        auto reps = Settle(B);
        CHECK(reps.size() == 1 && reps[0].error == WErr::Ok);

        // Lost COMMIT reply: the worker retries the same request and reports the (replayed) commit; reward once.
        const int64_t exp0 = ExpOf(*db.value(), rival);
        uint64_t drop2 = 0;
        CHECK(DropEntityId(kMap, 2, 2, 0, drop2));
        store::KillRequest kr{ledger.NextRequest(), MonsterEntityId(kMap, 2), 2, rival, 5, 1, {{drop2, 1, 4, 1}},
                              EncodeMonsterState({1, 12.f, 20.f, 0}), "kill"};
        flaky->killIoAfterCommit = 1;
        CHECK(B.PostKill(2, kr));
        reps = Settle(B);
        CHECK(reps.size() == 1 && reps[0].error == WErr::Ok && reps[0].kill.replayed);
        CHECK(ExpOf(*db.value(), rival) == exp0 + 5);

        // Persistent Io: the outcome stays unknown (reply Io); the region read decides (here: not committed).
        store::EntityState up3{MonsterEntityId(kMap, 2), kMonsterKind, 3, 1, true, EncodeMonsterState({1, 12.f, 20.f, 50})};
        CHECK(B.PostAppend(2, ledger.NextRequest(), {{0, 0, kEventRespawn, "respawn"}}, {up3}));
        reps = Settle(B);
        CHECK(reps.size() == 1 && reps[0].error == WErr::Ok);
        flaky->killIoBefore = 10;
        store::KillRequest kr3{ledger.NextRequest(), MonsterEntityId(kMap, 2), 3, hero, 5, 1, {}, EncodeMonsterState({1, 12.f, 20.f, 0}), "kill"};
        CHECK(B.PostKill(2, kr3));
        reps = Settle(B);
        CHECK(reps.size() == 1 && reps[0].error == WErr::Io && Classify(reps[0].error) == WriteClass::Unknown);
        flaky->killIoBefore = 0;
        CHECK(B.PostLoad(0));
        reps = Settle(B);
        CHECK(reps.size() == 1 && reps[0].error == WErr::Ok);
        CHECK(!KillCommittedIn(reps[0].snapshot, MonsterEntityId(kMap, 2), 3));  // still alive in the DB
        CHECK(KillCommittedIn(reps[0].snapshot, MonsterEntityId(kMap, 2), 2));   // the previous life was killed
        // ... and the next write still uses the exact sequence after the unknown outcome.
        CHECK(B.PostKill(2, kr3));
        reps = Settle(B);
        CHECK(reps.size() == 1 && reps[0].error == WErr::Ok && !reps[0].kill.replayed);

        // A lost Append reply: retried with the same id/sequence -> replay, sequence stays exact.
        store::EntityState up4{MonsterEntityId(kMap, 2), kMonsterKind, 4, 1, true, EncodeMonsterState({1, 12.f, 20.f, 50})};
        flaky->appendIoAfterCommit = 1;
        CHECK(B.PostAppend(2, ledger.NextRequest(), {{0, 0, kEventRespawn, "respawn"}}, {up4}));
        reps = Settle(B);
        CHECK(reps.size() == 1 && reps[0].error == WErr::Ok);
        store::EntityState up5 = up4;
        up5.generation = 5;  // (no kill in between: only to prove the next write is accepted)
        CHECK(B.PostAppend(2, ledger.NextRequest(), {{0, 0, kEventRespawn, "respawn"}}, {up5}));
        reps = Settle(B);
        CHECK(reps.size() == 1 && reps[0].error == WErr::Ok);

        // --- lease lost -> fail-stop: another owner takes the region (after a forced release by the old fence,
        //     standing in for an expiry during a partition). The worker's renew sees it; every write is refused.
        {
            std::string e;
            auto raw = store::OpenWorldStore(url, e);
            CHECK(raw != nullptr);
            CHECK(std::holds_alternative<persist::Unit>(raw->Release(B.CurrentFence())));
            CHECK(std::holds_alternative<store::Lease>(raw->Acquire(RegionOf(kMap), {9, 99}, 5000)));
        }
        B.RenewNow();
        for (int i = 0; i < 200 && !B.LeaseLost(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK(B.LeaseLost() && !B.LeaseUsableNow());
        store::EntityState up6 = up5;
        up6.generation = 6;
        CHECK(B.PostAppend(2, ledger.NextRequest(), {{0, 0, kEventRespawn, "respawn"}}, {up6}));
        reps = Settle(B);
        CHECK(reps.size() == 1 && Classify(reps[0].error) == WriteClass::LeaseLost);
        B.Stop(true);  // lost: nothing released
    }
    {
        // The new owner (node 9) still holds the lease: a restart of node 1 is refused.
        auto st = WorldService::Start(MakeConfig(url, 1, 14));
        CHECK(!st.service && st.error == WErr::LeaseHeld);
    }
    {
        // --- local expiry without renewal -> not usable (fail-stop) even before the DB says so.
        std::this_thread::sleep_for(std::chrono::milliseconds(5200));  // node 9's lease (5 s) expires
        WorldService::Config c = MakeConfig(url, 1, 15);
        c.ttlMs = 1500;
        c.renewMs = 1400;  // first renew after the safety margin window
        c.marginMs = 1000;
        auto st = WorldService::Start(c);
        CHECK(st.service != nullptr);
        if (st.service) {
            CHECK(st.service->LeaseUsableNow());
            std::this_thread::sleep_for(std::chrono::milliseconds(700));
            CHECK(!st.service->LeaseUsableNow());  // within the margin: fail-stop
            CHECK(!st.service->LeaseLost());       // (not lost by the DB yet)
            // Restored state after the takeovers: same ids; generation 6 was refused (lease lost), 5 stands.
            RegionPlan plan = PlanRegion(st.snapshot, kMap, kMonsters);
            CHECK(plan.create.empty() && plan.monsters[1].generation == 5 && plan.monsters[1].alive);
        }
    }
}

// Server-side ground item expiry: batching through the worker, Io retry with the same RequestId, restart restores
// only items still on the ground, at their stored positions.
void ExpiryEndToEnd(const std::string& dir)
{
    const std::string path = dir + "/world_expiry_test.db";
    for (const char* s : {"", "-wal", "-shm"}) std::remove((path + s).c_str());
    auto db = persist::Database::Open(path);
    CHECK(db.ok());
    if (!db.ok()) return;
    persist::AccountRepo acc(*db.value(), 1000);
    persist::CharacterRepo chars(*db.value());
    auto aid = acc.Create("expiryuser", "password1");
    CHECK(aid.ok());
    const int64_t hero = chars.Create(aid.value(), "Expirer", 0).value();
    const std::string url = "sqlite:" + path;

    uint64_t d[4] = {};
    for (uint32_t i = 0; i < 4; i++) CHECK(DropEntityId(kMap, 1, 1, i, d[i]));
    {
        FlakyStore* flaky = nullptr;
        auto st = WorldService::Start(MakeConfig(url, 1, 31, &flaky));
        CHECK(st.service != nullptr && flaky != nullptr);
        if (!st.service || !flaky) return;
        WorldService& A = *st.service;
        WorldLedger ledger(31);
        RegionPlan plan = Boot(A, st.snapshot, ledger);
        ledger.SetMonsters(plan.monsters);
        // Kill of monster 1 with four positioned drops (d[3] without a position).
        store::KillRequest kr{ledger.NextRequest(), MonsterEntityId(kMap, 1), 1, hero, 1, 1,
                              {{d[0], 1, 4, 1, 3.5f, 4.5f}, {d[1], 1, 4, 1, 6.f, 7.f}, {d[2], 1, 5, 1, 8.25f, 9.75f},
                               {d[3], 1, 5, 1, 0.f, 0.f}},
                              EncodeMonsterState({1, 11.f, 20.f, 0}), "kill"};
        CHECK(A.PostKill(1, kr));
        auto reps = Settle(A);
        CHECK(reps.size() == 1 && reps[0].error == WErr::Ok);

        // Tick: d[0], d[1] and d[3] expired locally -> one batch, one request.
        ExpiryBatcher batcher(4096, 0);
        batcher.Add({d[0], 1}); batcher.Add({d[1], 1}); batcher.Add({d[3], 1});
        store::RequestId id, id2;
        std::vector<store::ItemKey> items, items2;
        CHECK(batcher.Next(A.LeaseUsableNow(), 1, [&] { return ledger.NextRequest(); }, id, items) && items.size() == 3);
        flaky->expireIoAfterCommit = 10;  // committed, but every reply is lost (beyond the worker's retries)
        CHECK(A.PostExpire(0, id, items));
        batcher.Posted();
        reps = Settle(A);
        CHECK(reps.size() == 1 && reps[0].kind == WorldService::Reply::Kind::Expire && reps[0].error == WErr::Io);
        CHECK(batcher.OnReply(reps[0].request, reps[0].error, 2) == ExpireAction::Retry);
        flaky->expireIoAfterCommit = 0;
        // Retry: same RequestId, same items -> answered as the original commit (replay), nothing new.
        CHECK(batcher.Next(A.LeaseUsableNow(), 3, [&] { return ledger.NextRequest(); }, id2, items2));
        CHECK(id2 == id && items2.size() == 3);
        CHECK(A.PostExpire(0, id2, items2));
        batcher.Posted();
        reps = Settle(A);
        CHECK(reps.size() == 1 && reps[0].error == WErr::Ok);
        CHECK(batcher.OnReply(reps[0].request, reps[0].error, 4) == ExpireAction::Done && !batcher.HasBatch());
        CHECK(reps.size() == 1 && reps[0].seq == 3);  // spawn 1, kill 2, expire 3 (committed once)
        // The worker resynced the sequence after the replay: the next write still commits.
        CHECK(A.PostExpire(0, ledger.NextRequest(), {{d[0], 1}}));  // already expired: recorded no-op
        reps = Settle(A);
        CHECK(reps.size() == 1 && reps[0].error == WErr::Ok && reps[0].seq == 4);
        // An expired item can no longer be picked up.
        CHECK(A.PostPickup(1, store::PickupRequest{ledger.NextRequest(), d[1], 1, hero, 50, ""}));
        reps = Settle(A);
        CHECK(reps.size() == 1 && ClassifyPickup(reps[0].error) == PickupAction::Gone);
        A.Stop(true);
    }
    {
        // Restart: only d[2] is restored, at its stored position; what a client is shown is exactly that.
        auto st = WorldService::Start(MakeConfig(url, 1, 32));
        CHECK(st.service != nullptr);
        if (!st.service) return;
        RegionPlan plan = PlanRegion(st.snapshot, kMap, kMonsters);
        CHECK(plan.items.size() == 1);
        if (plan.items.size() == 1) {
            const RestoredItem& it = plan.items[0];
            CHECK(it.entityId == d[2] && it.itemId == 5 && it.monsterWire == 1 && it.hasPosition);
            float x = 0, y = 0;
            PlaceRestoredItem(it, 1000, 1000, true, 11.f, 20.f, x, y);
            CHECK(x == 8.25f && y == 9.75f);
        }
        st.service->Stop(true);
    }
}

// ---- authority snapshot (Gateway ingress metadata) ----
// Wraps the fixture store: Acquire/Renew advance a fake local clock by rpcDelayMs (a slow RPC), report a chosen
// remaining TTL, or answer a lease loss.
class ClockStore final : public store::IWorldStore {
public:
    ClockStore(std::unique_ptr<store::IWorldStore> s, std::atomic<uint64_t>* clock) : s_(std::move(s)), clock_(clock) {}
    std::atomic<uint64_t> rpcDelayMs{0};
    std::atomic<int64_t> remainingMs{-1};   // >= 0: report dbNow = 0, expiresAt = remainingMs
    std::atomic<int> renewLoss{0};          // > 0: next renews answer NotOwner
    std::atomic<int> renews{0};
    store::WResult<store::Lease> Acquire(const store::RegionKey& r, const store::NodeIdentity& w, uint32_t t) override { return Shape(s_->Acquire(r, w, t)); }
    store::WResult<store::Lease> Renew(const store::Fence& f, uint32_t t) override
    {
        ++renews;
        if (renewLoss > 0) { --renewLoss; *clock_ += rpcDelayMs.load(); return WErr::NotOwner; }
        return Shape(s_->Renew(f, t));
    }
    store::WResult<persist::Unit> Release(const store::Fence& f) override { return s_->Release(f); }
    store::WResult<uint64_t> Append(const store::Fence& f, const store::RequestId& q, uint64_t s, std::vector<store::Event> e,
                                    const std::vector<store::EntityState>& u) override { return s_->Append(f, q, s, std::move(e), u); }
    store::WResult<store::KillOutcome> CommitKill(const store::Fence& f, uint64_t s, const store::KillRequest& k) override { return s_->CommitKill(f, s, k); }
    store::WResult<store::PickupOutcome> CommitPickup(const store::Fence& f, uint64_t s, const store::PickupRequest& p) override { return s_->CommitPickup(f, s, p); }
    store::WResult<uint64_t> ExpireGroundItems(const store::Fence& f, const store::RequestId& q, uint64_t s, const std::vector<store::ItemKey>& i) override { return s_->ExpireGroundItems(f, q, s, i); }
    store::WResult<uint32_t> CheckpointMonsterHp(const store::Fence& f, const std::vector<store::MonsterHp>& b) override { return s_->CheckpointMonsterHp(f, b); }
    store::WResult<store::RegionSnapshot> LoadRegion(const store::RegionKey& r) override { return s_->LoadRegion(r); }
    store::WResult<std::vector<store::Event>> ReadEvents(const store::RegionKey& r, uint64_t a, uint32_t m) override { return s_->ReadEvents(r, a, m); }
    store::WResult<store::RegionHead> ReadRegionHead(const store::RegionKey& r) override { return s_->ReadRegionHead(r); }
private:
    store::WResult<store::Lease> Shape(store::WResult<store::Lease> r)
    {
        *clock_ += rpcDelayMs.load();  // the RPC took this long (local clock moved during the call)
        if (std::holds_alternative<store::Lease>(r) && remainingMs.load() >= 0) {
            auto& l = std::get<store::Lease>(r);
            l.dbNowMs = 0;
            l.expiresAtMs = remainingMs.load();
        }
        return r;
    }
    std::unique_ptr<store::IWorldStore> s_;
    std::atomic<uint64_t>* clock_;
};

// Renews once on the worker and waits for it (renew runs before the queued Load).
void RenewAndSettle(WorldService& s)
{
    s.RenewNow();
    CHECK(s.PostLoad(0));
    Settle(s);
}

struct FakeProof : store::IReadyProofPublisher {
    explicit FakeProof(std::atomic<int>* r) : result(r) {}
    WErr PublishReadyProof(const store::Fence&, uint64_t, uint64_t, uint32_t) override
    {
        if (clock) *clock += delayMs.load();
        return WErr(result->load());
    }
    std::atomic<int>* result;
    std::atomic<uint64_t>* clock = nullptr;
    std::atomic<uint64_t> delayMs{0};
};

void AuthoritySnapshotTests(const std::string& dir)
{
    // Pure rules: the published bound is exactly the LeaseUsable boundary (deadline - margin), capped by the
    // registration heartbeat cutoff when registered.
    CHECK(UsableDeadline(5000, 3000) == 2000 && UsableDeadline(3000, 3000) == 0 && UsableDeadline(1000, 3000) == 0);
    for (uint64_t now : {0ull, 1999ull, 2000ull, 2001ull})
        CHECK(LeaseUsable(false, now, 5000, 3000) == (now < UsableDeadline(5000, 3000)));
    CHECK(AuthorityValidUntil(10000, false, RegistrationHealth{ true, 0 }) == 10000);  // standalone: no cap
    CHECK(AuthorityValidUntil(10000, true, RegistrationHealth{ false, 9000 }) == 9000);
    CHECK(AuthorityValidUntil(10000, true, RegistrationHealth{ false, 12000 }) == 10000);
    CHECK(AuthorityValidUntil(10000, true, RegistrationHealth{ true, 12000 }) == 0);

    const std::string path = dir + "/world_authority_snapshot_test.db";
    auto fresh = [&] { for (const char* s : {"", "-wal", "-shm"}) std::remove((path + s).c_str()); };
    fresh();
    const std::string url = "sqlite:" + path;
    std::atomic<uint64_t> clock{100000};
    std::atomic<int> proofResult{int(WErr::Ok)};
    std::atomic<bool> regFailed{false};
    std::atomic<uint64_t> regDeadline{0};
    ClockStore* cs = nullptr;
    FakeProof* fp = nullptr;
    auto make = [&](uint64_t boot, bool registered, bool withHealth) {
        WorldService::Config c = MakeConfig(url, 1, boot);
        auto inner = c.opener;
        c.opener = [inner, &clock, &cs](std::string& e) -> std::unique_ptr<store::IWorldStore> {
            auto s = inner(e);
            if (!s) return nullptr;
            auto w = std::make_unique<ClockStore>(std::move(s), &clock);
            w->rpcDelayMs = 700;
            w->remainingMs = 12000;
            cs = w.get();
            return w;
        };
        c.renewMs = 60000 - 1;  // renews only on demand (RenewNow) in these tests
        c.ttlMs = 60000;
        c.marginMs = 400;      // the snapshot margin comes from cfg (not TTL/6 = 10000)
        c.leaseClock = [&clock] { return clock.load(); };
        if (registered)
            c.proofOpener = [&proofResult, &clock, &fp](std::string&) -> std::unique_ptr<store::IReadyProofPublisher> {
                auto p = std::make_unique<FakeProof>(&proofResult);
                p->clock = &clock;
                fp = p.get();
                return p;
            };
        if (withHealth)
            c.registrationHealth = [&] { return RegistrationHealth{ regFailed.load(), regDeadline.load() }; };
        return c;
    };
    {
        // Standalone. Acquire started at 100000 and took 700 ms: deadline = start + 12000 (DB remaining).
        auto st = WorldService::Start(make(41, false, false));
        CHECK(st.service != nullptr && cs != nullptr);
        if (!st.service || !cs) return;
        WorldService& A = *st.service;
        world::WorldAuthoritySnapshot s = A.GetAuthoritySnapshot();
        CHECK(s.validUntilMs == 100000 + 12000 - 400);
        CHECK(s.region.world == kWorldId && s.region.map == kMap && s.region.region == kRegionId);
        CHECK(s.ownerNode == 1 && s.ownerBoot == 41 && s.ownerEpoch == st.lease.epoch && s.ownerEpoch != 0);
        CHECK(!s.ready);  // region not ready yet (recovery not done)
        A.MarkRegionReady();
        CHECK(A.GetAuthoritySnapshot().ready);
        clock += 1000;  // reading later does not move the bound (never now + TTL)
        CHECK(A.GetAuthoritySnapshot().validUntilMs == 111600);

        clock = 103000;  // fast renew
        cs->rpcDelayMs = 0;
        RenewAndSettle(A);
        s = A.GetAuthoritySnapshot();
        CHECK(s.validUntilMs == 103000 + 12000 - 400 && s.ready && s.ownerEpoch == st.lease.epoch);

        // Slow renew: anchored at the START (104000), not at the reply (109000).
        clock = 104000;
        cs->rpcDelayMs = 5000;
        RenewAndSettle(A);
        s = A.GetAuthoritySnapshot();
        CHECK(s.validUntilMs == 104000 + 12000 - 400);

        // The bound is exactly the LeaseUsable boundary: usable + ready just before, neither at it.
        clock = 115599;
        CHECK(A.LeaseUsableNow() && A.GetAuthoritySnapshot().ready);
        clock = 115600;
        CHECK(!A.LeaseUsableNow() && !A.GetAuthoritySnapshot().ready);
        // A later renew makes the lease usable again, but readiness stays latched off.
        cs->rpcDelayMs = 0;
        RenewAndSettle(A);
        CHECK(A.LeaseUsableNow() && !A.GetAuthoritySnapshot().ready);
        A.Stop(false);
        CHECK(!A.GetAuthoritySnapshot().ready);
    }
    {
        fresh();
        clock = 200000;
        auto st = WorldService::Start(make(42, false, false));
        CHECK(st.service != nullptr && cs != nullptr);
        if (!st.service || !cs) return;
        WorldService& B = *st.service;
        B.MarkRegionReady();
        CHECK(B.GetAuthoritySnapshot().ready);
        // Lease loss: ready false, sticky (a later MarkRegionReady does not revive it).
        cs->renewLoss = 1;
        RenewAndSettle(B);
        CHECK(B.LeaseLost() && !B.GetAuthoritySnapshot().ready);
        B.MarkRegionReady();
        CHECK(!B.GetAuthoritySnapshot().ready);
        B.Stop(false);
    }
    {
        fresh();
        clock = 250000;
        auto st = WorldService::Start(make(48, false, false));
        CHECK(st.service != nullptr);
        if (!st.service) return;
        st.service->MarkRegionReady();
        CHECK(st.service->GetAuthoritySnapshot().ready);
        st.service->Stop(true);  // released: no longer an authority
        CHECK(!st.service->GetAuthoritySnapshot().ready);
    }
    {
        // Registered: needs MarkRegionReady + first proof Ok + healthy registration; capped by the heartbeat cutoff.
        fresh();
        clock = 400000;
        regFailed = false;
        regDeadline = 409000;
        proofResult = int(WErr::Ok);
        auto st = WorldService::Start(make(43, true, true));
        CHECK(st.service != nullptr && cs != nullptr);
        if (!st.service || !cs) return;
        WorldService& C = *st.service;
        CHECK(C.GetAuthoritySnapshot().validUntilMs == 409000);  // registration cutoff < world 411600
        C.MarkRegionReady();
        CHECK(!C.GetAuthoritySnapshot().ready);                  // no proof yet
        CHECK(C.PostReadyProof(1, 0));
        Settle(C);
        CHECK(C.ProofPublished() && C.GetAuthoritySnapshot().ready);
        regDeadline = 420000;
        CHECK(C.GetAuthoritySnapshot().validUntilMs == 400000 + 12000 - 400);  // world bound is now the minimum
        // Registration Refused / fail-stop: not ready, bound 0, sticky after the flag clears.
        regFailed = true;
        world::WorldAuthoritySnapshot s = C.GetAuthoritySnapshot();
        CHECK(!s.ready && s.validUntilMs == 0);
        regFailed = false;
        CHECK(!C.GetAuthoritySnapshot().ready);
        C.Stop(true);
    }
    {
        // Proof Ok alone does not mark the region ready; a stale heartbeat cutoff drops readiness.
        fresh();
        clock = 500000;
        regFailed = false;
        regDeadline = 520000;
        proofResult = int(WErr::Ok);
        auto st = WorldService::Start(make(44, true, true));
        CHECK(st.service != nullptr && cs != nullptr);
        if (!st.service || !cs) return;
        WorldService& D = *st.service;
        CHECK(D.PostReadyProof(1, 0));
        Settle(D);
        CHECK(D.ProofPublished() && !D.GetAuthoritySnapshot().ready);
        D.MarkRegionReady();
        CHECK(D.GetAuthoritySnapshot().ready);
        regDeadline = 500700;  // cutoff reached (clock is 500700 after the 700 ms Acquire)
        CHECK(!D.GetAuthoritySnapshot().ready);
        regDeadline = 520000;
        CHECK(!D.GetAuthoritySnapshot().ready);  // sticky
        D.Stop(true);
    }
    {
        // Proof refusal on re-publish (after a renew): ready false.
        fresh();
        clock = 600000;
        regDeadline = 620000;
        proofResult = int(WErr::Ok);
        auto st = WorldService::Start(make(45, true, true));
        CHECK(st.service != nullptr && cs != nullptr);
        if (!st.service || !cs) return;
        WorldService& E = *st.service;
        E.MarkRegionReady();
        CHECK(E.PostReadyProof(1, 0));
        Settle(E);
        CHECK(E.GetAuthoritySnapshot().ready);
        proofResult = int(WErr::NotOwner);
        cs->rpcDelayMs = 0;
        RenewAndSettle(E);
        CHECK(E.ProofRefused() && !E.GetAuthoritySnapshot().ready);
        E.Stop(true);
    }
    {
        // Regression (proof expiry): the lease renews Ok but the ready-proof re-publish fails with Io. The proof
        // deadline (START of the last SUCCESSFUL publish + ttlMs - marginMs) must not move, the published bound
        // must not pass it, and ready must drop (sticky) once it is reached.
        fresh();
        clock = 800000;
        regFailed = false;
        regDeadline = 10000000;
        proofResult = int(WErr::Ok);
        auto st = WorldService::Start(make(47, true, true));
        CHECK(st.service != nullptr && cs != nullptr);
        if (!st.service || !cs) return;
        WorldService& G = *st.service;
        G.MarkRegionReady();
        CHECK(G.PostReadyProof(1, 0));
        Settle(G);  // proof published at 800700: proof deadline 800700 + 60000 - 400 = 860300
        CHECK(G.ProofPublished() && G.GetAuthoritySnapshot().ready);
        CHECK(G.GetAuthoritySnapshot().validUntilMs == 800000 + 12000 - 400);  // world bound smaller
        cs->rpcDelayMs = 0;
        clock = 805000;  // renew + successful re-publish: proof deadline moves to 805000 + 59600 = 864600
        RenewAndSettle(G);
        CHECK(G.GetAuthoritySnapshot().ready);
        proofResult = int(WErr::Io);
        for (uint64_t t = 815000; t <= 865000; t += 10000) {
            clock = t;
            RenewAndSettle(G);  // lease Ok (t + 11600), proof re-publish Io: proof deadline stays 864600
            const world::WorldAuthoritySnapshot s = G.GetAuthoritySnapshot();
            CHECK(!G.LeaseLost() && G.LeaseUsableNow() && !G.ProofRefused());
            CHECK(s.validUntilMs == std::min<uint64_t>(t + 12000 - 400, 864600));
            CHECK(s.ready == (t < 864600));
            if (t == 855000) {
                clock = 864599;
                CHECK(G.GetAuthoritySnapshot().ready);
                clock = 864600;
                CHECK(!G.GetAuthoritySnapshot().ready);
                clock = t;
            }
        }
        // A later successful re-publish does not revive readiness (sticky).
        proofResult = int(WErr::Ok);
        clock = 866000;
        RenewAndSettle(G);
        CHECK(!G.GetAuthoritySnapshot().ready);
        G.Stop(true);
    }
    {
        // Late proof Ok: a re-publish that starts before the old proof cutoff but returns after it neither extends
        // the proof deadline nor revives readiness (sticky), even though the lease renew itself was Ok.
        fresh();
        clock = 900000;
        regFailed = false;
        regDeadline = 10000000;
        proofResult = int(WErr::Ok);
        auto st = WorldService::Start(make(49, true, true));
        CHECK(st.service != nullptr && cs != nullptr);
        if (!st.service || !cs) return;
        WorldService& H = *st.service;
        H.MarkRegionReady();
        CHECK(H.PostReadyProof(1, 0));
        Settle(H);  // proof deadline 900700 + 59600 = 960300
        CHECK(fp != nullptr && H.GetAuthoritySnapshot().ready);
        if (!fp) return;
        cs->rpcDelayMs = 0;
        proofResult = int(WErr::Io);
        for (uint64_t t = 910000; t <= 950000; t += 10000) { clock = t; RenewAndSettle(H); }
        CHECK(H.GetAuthoritySnapshot().ready && H.GetAuthoritySnapshot().validUntilMs == 960300);
        proofResult = int(WErr::Ok);
        clock = 960000;       // RPC starts 300 ms before the proof cutoff...
        fp->delayMs = 1000;   // ...and its Ok returns at 961000, after it
        RenewAndSettle(H);
        fp->delayMs = 0;
        CHECK(!H.LeaseLost() && H.LeaseUsableNow() && !H.ProofRefused());
        world::WorldAuthoritySnapshot s = H.GetAuthoritySnapshot();
        CHECK(!s.ready && s.validUntilMs <= 960300);
        clock = 965000;       // a later timely Ok does not revive
        RenewAndSettle(H);
        CHECK(!H.GetAuthoritySnapshot().ready);
        H.Stop(true);
    }
    {
        // Late renew Ok: the renew RPC starts before the old world usable deadline but returns after it; the
        // worker latches readiness off without any snapshot poll in between.
        fresh();
        clock = 1000000;
        auto st = WorldService::Start(make(50, false, false));
        CHECK(st.service != nullptr && cs != nullptr);
        if (!st.service || !cs) return;
        WorldService& K = *st.service;
        K.MarkRegionReady();
        CHECK(K.GetAuthoritySnapshot().ready);  // usable deadline 1011600
        clock = 1011000;
        cs->rpcDelayMs = 1000;                  // Ok returns at 1012000
        RenewAndSettle(K);
        CHECK(!K.LeaseLost() && K.LeaseUsableNow());
        CHECK(!K.GetAuthoritySnapshot().ready);
        cs->rpcDelayMs = 0;
        clock = 1013000;
        RenewAndSettle(K);
        CHECK(!K.GetAuthoritySnapshot().ready);
        K.Stop(true);
    }
    {
        // Snapshot ordering on the FIRST publication: a snapshot read between the proof-deadline store and the
        // proofActive store is simply not ready (no spurious authorityDown latch); afterwards ready with the cap.
        fresh();
        clock = 1100000;
        regFailed = false;
        regDeadline = 10000000;
        proofResult = int(WErr::Ok);
        WorldService::Config c = make(51, true, true);
        WorldService* svc = nullptr;
        std::atomic<int> hookCalls{0}, hookReady{0}, hookActive{0};
        c.testHookProofDeadlineStored = [&] {
            ++hookCalls;
            if (!svc) return;
            if (svc->ProofPublished()) ++hookActive;
            for (int i = 0; i < 50; ++i)
                if (svc->GetAuthoritySnapshot().ready) ++hookReady;
        };
        auto st = WorldService::Start(c);
        CHECK(st.service != nullptr);
        if (!st.service) return;
        WorldService& M = *st.service;
        svc = &M;
        M.MarkRegionReady();
        // Concurrent reader during the whole first publication as well.
        std::atomic<bool> stopReader{false};
        std::atomic<int> readerBad{0};
        std::thread reader([&] {
            while (!stopReader.load()) {
                const world::WorldAuthoritySnapshot s = M.GetAuthoritySnapshot();
                if (s.ready && s.validUntilMs > 1100700 + 60000 - 400) ++readerBad;  // ready without the proof cap
            }
        });
        CHECK(M.PostReadyProof(1, 0));
        Settle(M);
        stopReader = true;
        reader.join();
        CHECK(hookCalls.load() == 1 && hookActive.load() == 0 && hookReady.load() == 0 && readerBad.load() == 0);
        const world::WorldAuthoritySnapshot s = M.GetAuthoritySnapshot();
        CHECK(M.ProofPublished() && s.ready);  // no spurious latch from the in-between reads
        CHECK(s.validUntilMs == std::min<uint64_t>(1100000 + 12000 - 400, 1100700 + 60000 - 400));
        M.Stop(true);
    }
    {
        // Registered without a health source: never ready, bound 0.
        fresh();
        clock = 700000;
        auto st = WorldService::Start(make(46, true, false));
        CHECK(st.service != nullptr);
        if (!st.service) return;
        WorldService& F = *st.service;
        F.MarkRegionReady();
        CHECK(F.PostReadyProof(1, 0));
        Settle(F);
        world::WorldAuthoritySnapshot s = F.GetAuthoritySnapshot();
        CHECK(!s.ready && s.validUntilMs == 0);
        F.Stop(true);
    }
}

} // namespace

// ---- durable monster HP (schema v8): WorldService batching/flush + restart recovery ----
void MonsterHpEndToEnd(const std::string& dir)
{
    const std::string path = dir + "/world_hp_test.db";
    for (const char* s : {"", "-wal", "-shm"}) std::remove((path + s).c_str());
    auto db = persist::Database::Open(path);
    CHECK(db.ok());
    if (!db.ok()) return;
    persist::AccountRepo acc(*db.value(), 1000);
    persist::CharacterRepo chars(*db.value());
    auto aid = acc.Create("hpuser", "password1");
    CHECK(aid.ok());
    const int64_t hero = chars.Create(aid.value(), "HpHero", 0).value();
    const std::string url = "sqlite:" + path;
    auto id = [](uint32_t wire) { return MonsterEntityId(kMap, wire); };

    // Pure: restore clamp.
    MonsterLife l;
    CHECK(RestoredMonsterHp(l, 50) == 50);               // no checkpoint: full HP
    l.checkpointHp = 17;
    CHECK(RestoredMonsterHp(l, 50) == 17);
    CHECK(RestoredMonsterHp(l, 10) == 10);               // clamped to maxHp
    l.alive = false;
    CHECK(RestoredMonsterHp(l, 50) == 50);               // dead lives ignore it (caller sets hp 0)

    // Pure: restored position (schema v11) only for an alive life with a checkpoint, strictly inside the map.
    {
        MonsterLife p;
        float x = -1, y = -1;
        CHECK(!RestoredMonsterPos(p, 100, 100, x, y) && x == -1 && y == -1);  // none
        p.checkpointHp = 10; p.hasCheckpointPos = true; p.checkpointX = 12.5f; p.checkpointY = 40.25f;
        CHECK(RestoredMonsterPos(p, 100, 100, x, y) && x == 12.5f && y == 40.25f);
        CHECK(!RestoredMonsterPos(p, 12.5f, 100, x, y));           // on/over the map edge: spawn position
        p.checkpointX = 0; CHECK(!RestoredMonsterPos(p, 100, 100, x, y));
        p.checkpointX = -3; CHECK(!RestoredMonsterPos(p, 100, 100, x, y));
        p.checkpointX = std::numeric_limits<float>::quiet_NaN(); CHECK(!RestoredMonsterPos(p, 100, 100, x, y));
        p.checkpointX = 12.5f; p.checkpointHp = 0; CHECK(!RestoredMonsterPos(p, 100, 100, x, y));  // no HP checkpoint
        p.checkpointHp = 10; p.alive = false; CHECK(!RestoredMonsterPos(p, 100, 100, x, y));         // dead
    }
    // Pure: movement throttle bounds the dirty rate by distance (threshold 0.5, strict).
    {
        MonsterMoveThrottle t(0.5f);
        t.Reset(3);
        CHECK(t.Moved(0, 10, 10));                 // never marked
        t.Note(0, 10, 10);
        CHECK(!t.Moved(0, 10, 10) && !t.Moved(0, 10.3f, 10.3f) && !t.Moved(0, 10.5f, 10));  // within 0.5 (0.5 itself: no)
        CHECK(t.Moved(0, 10.51f, 10) && t.Moved(0, 10, 9.4f) && t.Moved(0, 10.4f, 10.4f));  // > 0.5 (0.566)
        // A monster walking 0.1 per tick for 50 ticks is marked every 6th step (~0.6 > 0.5): 8 marks, not 50.
        int marks = 0;
        float x = 10;
        for (int i = 0; i < 50; i++) {
            x += 0.1f;
            if (t.Moved(0, x, 10)) { t.Note(0, x, 10); marks++; }
        }
        CHECK(marks >= 7 && marks <= 10);
        CHECK(!t.Moved(5, 1, 1));                  // out of range: never marks
        t.Note(5, 1, 1);                           // ignored
        t.Reset(3);
        CHECK(t.Moved(0, x, 10));                  // reset forgets the marks
    }

    {
        FlakyStore* flaky = nullptr;
        auto cfg = MakeConfig(url, 1, 41, &flaky);
        cfg.hpFlushMs = 60000;  // only explicit/at-stop checkpoints in this block
        cfg.hpBatchMax = 2;
        cfg.hpMaxDirty = 4;
        auto st = WorldService::Start(cfg);
        CHECK(st.service != nullptr && flaky != nullptr);
        if (!st.service || !flaky) return;
        WorldService& A = *st.service;
        WorldLedger ledger(41);
        RegionPlan plan = Boot(A, st.snapshot, ledger);
        ledger.SetMonsters(plan.monsters);

        // Many hits on the same monster are one dirty entry; nothing is written before the interval.
        for (int32_t hp = 49; hp >= 30; hp--) A.MarkMonsterHp(id(1), 1, hp, float(hp) + 0.5f, float(hp) + 100.25f);
        A.MarkMonsterHp(id(2), 1, 40, float(40) + 0.5f, float(40) + 100.25f);
        A.MarkMonsterHp(id(3), 1, 0, float(0) + 0.5f, float(0) + 100.25f);    // ignored: death is CommitKill's
        A.MarkMonsterHp(0, 1, 5, float(5) + 0.5f, float(5) + 100.25f);        // ignored
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK(A.HpDirty() == 2 && flaky->hpCalls == 0);
        A.MarkMonsterHp(id(3), 1, 33, float(33) + 0.5f, float(33) + 100.25f);
        A.MarkMonsterHp(id(4), 1, 44, float(44) + 0.5f, float(44) + 100.25f);
        A.MarkMonsterHp(id(5), 1, 45, float(45) + 0.5f, float(45) + 100.25f);   // dirty bound (4) reached: dropped
        CHECK(A.HpDirty() == 4 && A.GetHpStats().dropped == 1);
        A.CheckpointHpNow();
        A.Flush();
        CHECK(A.HpDirty() == 0);
        CHECK(flaky->hpCalls == 2 && flaky->hpLargestBatch == 2);  // 4 entries in batches of 2
        CHECK(A.GetHpStats().rowsWritten == 4 && A.GetHpStats().failures == 0);
        const uint64_t seqBefore = A.CommittedSeq();

        // Io (outcome unknown) beyond the retries: values go back to the dirty set; a newer mark wins.
        flaky->hpIoBefore = 3;  // ioRetries = 2 -> 3 failing calls
        A.MarkMonsterHp(id(1), 1, 25, float(25) + 0.5f, float(25) + 100.25f);
        A.CheckpointHpNow();
        A.Flush();
        CHECK(A.GetHpStats().failures == 1 && A.HpDirty() == 1);
        A.CheckpointHpNow();
        A.Flush();
        CHECK(A.HpDirty() == 0 && A.GetHpStats().rowsWritten == 5);

        // Kill of monster 2 commits; a later checkpoint of that life must not touch it.
        store::KillRequest kr{ledger.NextRequest(), id(2), 1, hero, 1, 1, {}, EncodeMonsterState({1, 12.f, 20.f, 0}), "kill"};
        CHECK(A.PostKill(2, kr));
        auto reps = Settle(A);
        CHECK(reps.size() == 1 && reps[0].error == WErr::Ok);
        A.MarkMonsterHp(id(2), 1, 39, float(39) + 0.5f, float(39) + 100.25f);
        A.MarkMonsterHp(id(3), 2, 20, float(20) + 0.5f, float(20) + 100.25f);   // generation that does not exist: skipped by the store
        A.CheckpointHpNow();
        A.Flush();
        CHECK(A.GetHpStats().rowsWritten == 5 && A.GetHpStats().failures == 1);  // only the earlier Io batch
        CHECK(A.CommittedSeq() == seqBefore + 1);  // checkpoints never advance the event sequence (only the kill did)

        // Position-only change (same HP) replaces the dirty entry's position; bad coordinates are ignored (never
        // poison a whole batch).
        A.MarkMonsterHp(id(3), 1, 33, 1.0e9f, 5.f);
        A.MarkMonsterHp(id(3), 1, 33, std::numeric_limits<float>::quiet_NaN(), 5.f);
        CHECK(A.HpDirty() == 0);
        A.MarkMonsterHp(id(3), 1, 33, 60.f, 61.f);
        A.MarkMonsterHp(id(3), 1, 33, 33.5f, 133.25f);  // moved back: last value wins
        CHECK(A.HpDirty() == 1);
        // Graceful stop writes the last values before the release.
        A.MarkMonsterHp(id(4), 1, 7, float(7) + 0.5f, float(7) + 100.25f);
        st.service->Stop(true);
    }
    {
        // Restart: the plan restores the checkpointed HP; dead and never-checkpointed monsters do not use one.
        auto st = WorldService::Start(MakeConfig(url, 1, 42));
        CHECK(st.service != nullptr);
        if (!st.service) return;
        RegionPlan plan = PlanRegion(st.snapshot, kMap, kMonsters);
        CHECK(plan.create.empty());
        CHECK(plan.monsters[0].checkpointHp == 25 && RestoredMonsterHp(plan.monsters[0], 50) == 25);
        CHECK(!plan.monsters[1].alive && plan.monsters[1].checkpointHp == 0);
        CHECK(plan.monsters[2].checkpointHp == 33);
        CHECK(plan.monsters[3].checkpointHp == 7 && RestoredMonsterHp(plan.monsters[3], 5) == 5);
        CHECK(plan.monsters[4].checkpointHp == 0 && RestoredMonsterHp(plan.monsters[4], 50) == 50);
        // Positions (schema v11) travel with the HP checkpoint of the same life.
        float x = 0, y = 0;
        CHECK(RestoredMonsterPos(plan.monsters[0], 1000, 1000, x, y) && x == 25.5f && y == 125.25f);
        CHECK(!plan.monsters[1].hasCheckpointPos && !RestoredMonsterPos(plan.monsters[1], 1000, 1000, x, y));  // dead
        CHECK(RestoredMonsterPos(plan.monsters[2], 1000, 1000, x, y) && x == 33.5f && y == 133.25f);
        CHECK(RestoredMonsterPos(plan.monsters[3], 1000, 1000, x, y) && x == 7.5f && y == 107.25f);
        CHECK(!plan.monsters[4].hasCheckpointPos);

        // Respawn of monster 1 (generation 2) voids the older life's checkpoint.
        WorldService& A = *st.service;
        WorldLedger ledger(42);
        store::EntityState u{id(1), kMonsterKind, 2, 1, true, EncodeMonsterState({1, 11.f, 20.f, 50})};
        CHECK(A.PostAppend(0, ledger.NextRequest(), {{0, 0, kEventRespawn, "respawn"}}, {u}));
        auto reps = Settle(A);
        CHECK(reps.size() == 1 && reps[0].error == WErr::Ok);
        CHECK(A.PostLoad(0));
        reps = Settle(A);
        CHECK(reps.size() == 1 && reps[0].error == WErr::Ok);
        if (reps.size() == 1) {
            RegionPlan p2 = PlanRegion(reps[0].snapshot, kMap, kMonsters);
            CHECK(p2.monsters[0].generation == 2 && p2.monsters[0].checkpointHp == 0 && !p2.monsters[0].hasCheckpointPos);
        }
        st.service->Stop(true);
    }
    {
        // Lease loss reported by a checkpoint latches LeaseLost (the game server's fail-stop path).
        FlakyStore* flaky = nullptr;
        auto cfg = MakeConfig(url, 1, 43, &flaky);
        auto st = WorldService::Start(cfg);
        CHECK(st.service != nullptr && flaky != nullptr);
        if (!st.service || !flaky) return;
        flaky->hpLoss = 1;
        st.service->MarkMonsterHp(id(3), 1, 10, float(10) + 0.5f, float(10) + 100.25f);
        st.service->CheckpointHpNow();
        st.service->Flush();
        CHECK(st.service->LeaseLost() && !st.service->LeaseUsableNow());
        st.service->Stop(false);
    }
    {
        // Interval flush without any explicit trigger.
        FlakyStore* flaky = nullptr;
        auto cfg = MakeConfig(url, 1, 44, &flaky);
        cfg.hpFlushMs = 50;
        auto st = WorldService::Start(cfg);
        CHECK(st.service != nullptr && flaky != nullptr);
        if (!st.service || !flaky) return;
        st.service->MarkMonsterHp(id(3), 1, 12, float(12) + 0.5f, float(12) + 100.25f);
        for (int i = 0; i < 100 && st.service->GetHpStats().rowsWritten == 0; i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK(st.service->GetHpStats().rowsWritten == 1 && flaky->hpCalls == 1);
        st.service->Stop(true);
    }
}


// Regression (gm-flake livelock): after a renew reports lease loss, DoRenew returned early without advancing
// nextRenewMs_, so Run() took the renew branch forever and never drained the queue -> Flush()/Stop() hung and the
// worker spun. Requests posted after the loss must be refused, Flush/Stop must return, and renewal must not spin.
void LostLeaseDrainTest(const std::string& dir)
{
    const std::string path = dir + "/world_lostdrain_test.db";
    for (const char* s : {"", "-wal", "-shm"}) std::remove((path + s).c_str());
    {
        auto db = persist::Database::Open(path);
        CHECK(db.ok());
        if (!db.ok()) return;
    }
    const std::string url = "sqlite:" + path;
    std::atomic<bool> done{false};
    // Own watchdog: a regression must fail this binary, never hang ctest.
    std::thread watchdog([&] {
        for (int i = 0; i < 1500 && !done.load(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (!done.load()) {
            std::printf("FAIL LostLeaseDrainTest: Flush/Stop did not return within 15 s (renew livelock)\n");
            std::fflush(stdout);
            std::_Exit(3);
        }
    });
    {
        FlakyStore* flaky = nullptr;
        WorldService::Config cfg = MakeConfig(url, 1, 51, &flaky);
        cfg.renewMs = 50;
        auto st = WorldService::Start(cfg);
        CHECK(st.service != nullptr && flaky != nullptr);
        if (st.service && flaky) {
            WorldService& A = *st.service;
            WorldLedger ledger(51);
            RegionPlan plan = Boot(A, st.snapshot, ledger);
            ledger.SetMonsters(plan.monsters);
            const uint64_t seqBefore = A.CommittedSeq();
            flaky->renewLoss = 1;
            A.RenewNow();
            for (int i = 0; i < 300 && !A.LeaseLost(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            CHECK(A.LeaseLost());
            const int renewsAtLoss = flaky->renewCalls.load();
            // Let the post-loss retry timer (500 ms) expire: before the fix the renew branch now wins every loop.
            std::this_thread::sleep_for(std::chrono::milliseconds(800));
            const uint64_t ticks0 = A.RenewTicks();
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            const uint64_t ticks = A.RenewTicks() - ticks0;
            std::printf("LostLeaseDrainTest: renew-branch entries in 500 ms after loss = %llu\n", (unsigned long long)ticks);
            CHECK(ticks <= 30);  // ~10 at renewMs=50; the livelock produced millions
            const int kN = 5;
            for (int i = 0; i < kN; i++) {
                store::EntityState up{MonsterEntityId(kMap, 1), kMonsterKind, 10u + i, 1, true, EncodeMonsterState({1, 10.f, 20.f, 50})};
                CHECK(A.PostAppend(1, ledger.NextRequest(), {{0, 0, kEventRespawn, "respawn"}}, {up}));
            }
            auto reps = Settle(A);  // must return
            CHECK(reps.size() == (size_t)kN);
            for (const auto& r : reps) CHECK(Classify(r.error) == WriteClass::LeaseLost);
            CHECK(A.CommittedSeq() == seqBefore);  // nothing applied
            CHECK(flaky->renewCalls.load() == renewsAtLoss);  // no store renew after the loss (fail-stop)
            CHECK(A.PostAppend(1, ledger.NextRequest(), {{0, 0, kEventRespawn, "respawn"}}, {}));
            A.Stop(true);  // queue non-empty at stop: must drain and exit
        }
    }
    done.store(true);
    watchdog.join();
}
int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        PureTests();
        EndToEnd(argc > 1 ? argv[1] : ".");
        ExpiryEndToEnd(argc > 1 ? argv[1] : ".");
        AuthoritySnapshotTests(argc > 1 ? argv[1] : ".");
        MonsterHpEndToEnd(argc > 1 ? argv[1] : ".");
        LostLeaseDrainTest(argc > 1 ? argv[1] : ".");
    } catch (const std::exception& e) {
        std::printf("FAIL exception: %s\n", e.what());
        return 1;
    }
    std::printf("world_authority_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
