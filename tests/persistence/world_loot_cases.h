#pragma once
// Shared loot-window cases (schema v13) of CommitKill / CommitPickup for every WorldStore backend (owner: Claude).
// Include after CHECK is defined. The 30 s / 60 s windows used here are the GameServer Options defaults, a design
// choice (not verified Dekaron values); the store takes any lengths within kMaxLootWindowMs.
//
// A and B: two store instances on two connections of the same database (B stands in for a restarted process /
// the node that takes the region over). Both must support SetLootClockForTests (fixture clock for the loot windows
// only; leases keep the DB clock).
#include "IWorldStore.h"
#include "WorldStoreCommon.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <variant>
#include <vector>

namespace loot_cases {

using namespace mmo::store;

struct Hooks {
    std::function<int64_t(const std::string& name)> newChar;      // creates a character, returns its id (> 0)
    std::function<bool(const std::string& sql)> exec;             // raw SQL on A's connection
    std::function<int64_t(const std::string& sql)> scalar;        // one int64 value; INT64_MIN on error
    std::string dbNow;                                            // SQL expression: DB clock in ms
    std::function<void(bool on)> allowUnfenced;                   // A and B
    // Arms/disarms a trigger that makes every world_events INSERT fail (forces a rollback late in CommitPickup).
    std::function<bool(bool on)> failEventInsert;
    // Arms/disarms a trigger that makes the pickup CAS UPDATE on world_ground_items fail (statement error).
    std::function<bool(bool on)> failCasUpdate;
};

template <typename T> bool IsOkR(const WResult<T>& r) { return std::holds_alternative<T>(r); }
template <typename T> WErr ErrR(const WResult<T>& r) { return IsOkR(r) ? WErr::Ok : std::get<WErr>(r); }

constexpr int64_t kOwnerMs = 30000, kPublicMs = 60000;
constexpr int32_t kLootItem = 7;

struct World {
    IWorldStore* S = nullptr;
    Fence f;
    uint64_t seq = 0;
};

inline uint64_t g_req = 0x10ff000;  // request ids of these cases (distinct from the other fixtures)

// Spawns monster `mob`, kills it by `killer` with one drop `drop` and the given loot set. Returns the kill error.
inline WErr KillWithDrop(World& w, uint64_t mob, uint64_t drop, int64_t killer, const std::vector<int64_t>& eligible,
                         int64_t ownerMs = kOwnerMs, int64_t publicMs = kPublicMs)
{
    auto sp = w.S->Append(w.f, {++g_req, 1}, w.seq, {{0, 0, 10, "spawn"}}, {EntityState{mob, 2, 1, 1, true, "m"}});
    if (!IsOkR(sp)) return ErrR(sp);
    w.seq = std::get<uint64_t>(sp);
    KillRequest k;
    k.request = {++g_req, 1};
    k.entityId = mob; k.generation = 1; k.killerCharacterId = killer;
    k.finalState = "dead"; k.eventPayload = "kill";
    k.drops = {{drop, 1, kLootItem, 1, 3.f, 4.f}};
    k.lootEligible = eligible;
    if (!eligible.empty()) { k.lootOwnerMs = ownerMs; k.lootPublicMs = publicMs; }
    auto r = w.S->CommitKill(w.f, w.seq, k);
    if (IsOkR(r)) w.seq = std::get<KillOutcome>(r).seq;
    return ErrR(r);
}

inline WResult<PickupOutcome> PickReq(World& w, uint64_t drop, int64_t ch, RequestId id, const ActorFence& actor = {})
{
    PickupRequest p;
    p.request = id;
    p.entityId = drop; p.generation = 1; p.characterId = ch; p.maxSlots = 40; p.eventPayload = "pickup";
    p.actor = actor;
    auto r = w.S->CommitPickup(w.f, w.seq, p);
    if (IsOkR(r) && !std::get<PickupOutcome>(r).replayed) w.seq = std::get<PickupOutcome>(r).seq;
    return r;
}
inline WErr Pick(World& w, uint64_t drop, int64_t ch, const ActorFence& actor = {})
{
    return ErrR(PickReq(w, drop, ch, {++g_req, 1}, actor));
}

inline int64_t Held(const Hooks& h, int64_t ch)
{
    return h.scalar("SELECT COALESCE(SUM(count),0) FROM inventory WHERE character_id=" + std::to_string(ch) +
                    " AND item_id=" + std::to_string(kLootItem));
}

inline bool OnGround(IWorldStore& S, const RegionKey& r, uint64_t drop, GroundItem* out = nullptr)
{
    auto snap = S.LoadRegion(r);
    if (!IsOkR(snap)) return false;
    for (const auto& g : std::get<RegionSnapshot>(snap).items)
        if (g.entityId == drop) { if (out) *out = g; return true; }
    return false;
}

// A refused pickup changes nothing: same committed sequence, item still on the ground, picker's inventory unchanged.
inline void ExpectRefused(World& w, const Hooks& h, const RegionKey& R, uint64_t drop, int64_t ch, WErr want = WErr::NotLootEligible,
                          const ActorFence& actor = {})
{
    const uint64_t seqBefore = w.seq;
    const int64_t heldBefore = Held(h, ch);
    CHECK(Pick(w, drop, ch, actor) == want);
    CHECK(w.seq == seqBefore);
    CHECK(OnGround(*w.S, R, drop));
    CHECK(Held(h, ch) == heldBefore);
    auto head = w.S->ReadRegionHead(R);
    CHECK(IsOkR(head) && std::get<RegionHead>(head).committedSeq == seqBefore);
}

template <typename Store>
inline void Run(Store& A, Store& B, const Hooks& h)
{
    h.allowUnfenced(true);
    const int64_t hero = h.newChar("LootOwner"), mate = h.newChar("LootMate"), late = h.newChar("LootLate"),
                  stranger = h.newChar("LootStranger"), mate2 = h.newChar("LootMate2");
    CHECK(hero > 0 && mate > 0 && late > 0 && stranger > 0 && mate2 > 0);
    const RegionKey R{1, 1, 31};
    const NodeIdentity nA{800, 1}, nB{801, 1};
    auto la = A.Acquire(R, nA, 60000);
    CHECK(IsOkR(la));
    if (!IsOkR(la)) return;
    World w{&A, Fence{R, nA, std::get<Lease>(la).epoch}, std::get<Lease>(la).committedSeq};

    std::atomic<int64_t> clk{1000000000000};  // fixture loot clock (shared by A and B)
    const int64_t T0 = clk.load();
    A.SetLootClockForTests([&clk] { return clk.load(); });
    B.SetLootClockForTests([&clk] { return clk.load(); });
    const std::vector<int64_t> party{hero, mate, mate2};  // captured at kill time; `late` joins afterwards

    // --- input validation: the loot set must contain the killer, <= 7 distinct ids > 0, 0 <= owner <= public.
    {
        auto bad = [&](std::vector<int64_t> el, int64_t o, int64_t p) {
            KillRequest k;
            k.request = {++g_req, 1}; k.entityId = 70001; k.generation = 1; k.killerCharacterId = hero;
            k.finalState = "dead"; k.drops = {{70501, 1, kLootItem, 1, 0.f, 0.f}};
            k.lootEligible = std::move(el); k.lootOwnerMs = o; k.lootPublicMs = p;
            return ErrR(A.CommitKill(w.f, w.seq, k));
        };
        CHECK(bad({mate}, kOwnerMs, kPublicMs) == WErr::InvalidInput);                       // killer missing
        CHECK(bad({hero, mate, hero}, kOwnerMs, kPublicMs) == WErr::InvalidInput);            // duplicate
        CHECK(bad({hero, 0}, kOwnerMs, kPublicMs) == WErr::InvalidInput);                     // id <= 0
        CHECK(bad({hero, 2, 3, 4, 5, 6, 7, 8}, kOwnerMs, kPublicMs) == WErr::InvalidInput);   // 8 > 7
        CHECK(bad({hero}, kPublicMs, kOwnerMs) == WErr::InvalidInput);                        // owner > public
        CHECK(bad({hero}, -1, kPublicMs) == WErr::InvalidInput);
        CHECK(bad({hero}, 0, kMaxLootWindowMs + 1) == WErr::InvalidInput);
        CHECK(bad({}, kOwnerMs, kPublicMs) == WErr::InvalidInput);                            // windows without a set
        auto head = A.ReadRegionHead(R);
        CHECK(IsOkR(head) && std::get<RegionHead>(head).committedSeq == w.seq);
    }

    // --- boundaries 0 / 29999 / 30000 / 59999 / 60000 ms after creation
    clk = T0;
    CHECK(KillWithDrop(w, 70002, 70502, hero, party) == WErr::Ok);  // D1: eligible member at 30000
    CHECK(KillWithDrop(w, 70003, 70503, hero, party) == WErr::Ok);  // D2: stranger at 60000
    CHECK(KillWithDrop(w, 70004, 70504, hero, party) == WErr::Ok);  // D3: owner at 0
    CHECK(KillWithDrop(w, 70005, 70505, hero, party) == WErr::Ok);  // D4: late joiner at 60000
    CHECK(KillWithDrop(w, 70006, 70506, hero, party) == WErr::Ok);  // D5: owner at 59999 (after a reconnect)
    {
        GroundItem g;
        CHECK(OnGround(A, R, 70502, &g));
        CHECK(g.lootOwner == hero && g.lootOwnerUntilDbMs == T0 + kOwnerMs && g.lootPublicAtDbMs == T0 + kPublicMs);
        CHECK(h.scalar("SELECT COUNT(*) FROM world_ground_item_loot WHERE entity_id=70502") == 3);
        CHECK(h.scalar("SELECT loot_created_db_ms FROM world_ground_items WHERE entity_id=70502") == T0);
    }
    clk = T0 + 0;
    ExpectRefused(w, h, R, 70502, mate);
    ExpectRefused(w, h, R, 70502, stranger);
    ExpectRefused(w, h, R, 70505, late);
    CHECK(Pick(w, 70504, hero) == WErr::Ok);  // owner at 0
    CHECK(!OnGround(A, R, 70504) && Held(h, hero) == 1);
    clk = T0 + 29999;
    ExpectRefused(w, h, R, 70502, mate);
    ExpectRefused(w, h, R, 70502, mate2);
    ExpectRefused(w, h, R, 70502, stranger);
    ExpectRefused(w, h, R, 70505, late);
    clk = T0 + 30000;
    ExpectRefused(w, h, R, 70502, stranger);
    ExpectRefused(w, h, R, 70505, late);  // joined after the kill: not in the captured set
    clk = T0 + 59999;
    ExpectRefused(w, h, R, 70503, stranger);
    ExpectRefused(w, h, R, 70505, late);
    clk = T0 + 30000;
    CHECK(Pick(w, 70502, mate) == WErr::Ok);  // captured member, from 30000
    CHECK(!OnGround(A, R, 70502) && Held(h, mate) == 1);
    CHECK(h.scalar("SELECT taken_by FROM world_ground_items WHERE entity_id=70502") == mate);
    clk = T0 + 60000;
    CHECK(Pick(w, 70503, stranger) == WErr::Ok);  // anyone from 60000
    CHECK(Pick(w, 70505, late) == WErr::Ok);
    CHECK(Held(h, stranger) == 1 && Held(h, late) == 1);

    // --- owner reconnects: new session = new character lease epoch, same CharacterId -> still the owner.
    {
        auto setLease = [&](uint64_t epoch) {
            return h.exec("INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) VALUES(" +
                          std::to_string(hero) + ",41,42," + std::to_string(epoch) + "," + h.dbNow + "+60000)"
                          " ON CONFLICT(character_id) DO UPDATE SET owner_node=excluded.owner_node, owner_boot=excluded.owner_boot,"
                          " epoch=excluded.epoch, expires_db_ms=excluded.expires_db_ms");
        };
        auto version = [&] { return h.scalar("SELECT data_version FROM characters WHERE id=" + std::to_string(hero)); };
        CHECK(setLease(5));
        const ActorFence oldSession{hero, 41, 42, 5, version()};
        CHECK(setLease(6));  // the first session ended; the character re-entered with a new lease epoch
        h.allowUnfenced(false);
        clk = T0 + 59999;
        ExpectRefused(w, h, R, 70506, hero, WErr::ActorNotOwner, oldSession);  // the old session's fence is dead
        CHECK(Pick(w, 70506, hero, ActorFence{hero, 41, 42, 6, version()}) == WErr::Ok);
        h.allowUnfenced(true);
        CHECK(Held(h, hero) == 2);
        CHECK(h.exec("DELETE FROM character_leases WHERE character_id=" + std::to_string(hero)));
    }

    // --- old row / kill without a loot set: public at once.
    clk = T0;
    CHECK(KillWithDrop(w, 70007, 70507, hero, {}) == WErr::Ok);
    {
        GroundItem g;
        CHECK(OnGround(A, R, 70507, &g) && g.lootOwner == 0);
    }
    CHECK(Pick(w, 70507, stranger) == WErr::Ok);
    // A row written before v13 carries the column defaults (owner 0): simulate it in place.
    CHECK(KillWithDrop(w, 70008, 70508, hero, party) == WErr::Ok);
    CHECK(h.exec("DELETE FROM world_ground_item_loot WHERE entity_id=70508") &&
          h.exec("UPDATE world_ground_items SET loot_owner=0, loot_created_db_ms=0, loot_owner_until_db_ms=0,"
                 " loot_public_at_db_ms=0 WHERE entity_id=70508"));
    CHECK(Pick(w, 70508, stranger) == WErr::Ok);

    // --- replay: the same RequestId never consumes twice (and a refused request is not recorded).
    {
        CHECK(KillWithDrop(w, 70009, 70509, hero, party) == WErr::Ok);
        clk = T0 + 1;
        const RequestId rid{++g_req, 1};
        CHECK(ErrR(PickReq(w, 70509, mate, rid)) == WErr::NotLootEligible);
        clk = T0 + kOwnerMs;
        const int64_t before = Held(h, mate);
        auto first = PickReq(w, 70509, mate, rid);
        CHECK(IsOkR(first) && !std::get<PickupOutcome>(first).replayed);
        const uint64_t seqAfter = w.seq;
        auto again = PickReq(w, 70509, mate, rid);
        CHECK(IsOkR(again) && std::get<PickupOutcome>(again).replayed &&
              std::get<PickupOutcome>(again).seq == std::get<PickupOutcome>(first).seq);
        clk = T0;  // a replay answers from the request log even when the window would refuse now
        auto third = PickReq(w, 70509, mate, rid);
        CHECK(IsOkR(third) && std::get<PickupOutcome>(third).replayed);
        CHECK(w.seq == seqAfter && Held(h, mate) == before + 1);
        // Another request for the same item: AlreadyTaken, nothing changes.
        clk = T0 + kPublicMs;
        CHECK(Pick(w, 70509, stranger) == WErr::AlreadyTaken);
        CHECK(Held(h, mate) == before + 1);
    }
    // Kill replay: the loot set is part of the request fingerprint; a replay never re-stamps the deadlines.
    {
        clk = T0;
        auto sp = A.Append(w.f, {++g_req, 1}, w.seq, {{0, 0, 10, "spawn"}}, {EntityState{70011, 2, 1, 1, true, "m"}});
        CHECK(IsOkR(sp));
        if (IsOkR(sp)) w.seq = std::get<uint64_t>(sp);
        KillRequest k;
        k.request = {++g_req, 1};
        k.entityId = 70011; k.generation = 1; k.killerCharacterId = hero; k.finalState = "dead"; k.eventPayload = "kill";
        k.drops = {{70511, 1, kLootItem, 1, 3.f, 4.f}};
        k.lootEligible = party; k.lootOwnerMs = kOwnerMs; k.lootPublicMs = kPublicMs;
        auto first = A.CommitKill(w.f, w.seq, k);
        CHECK(IsOkR(first) && !std::get<KillOutcome>(first).replayed);
        if (IsOkR(first)) w.seq = std::get<KillOutcome>(first).seq;
        clk = T0 + 5000;
        auto again = A.CommitKill(w.f, w.seq, k);
        CHECK(IsOkR(again) && std::get<KillOutcome>(again).replayed);
        GroundItem g;
        CHECK(OnGround(A, R, 70511, &g) && g.lootOwnerUntilDbMs == T0 + kOwnerMs);
        KillRequest other = k;
        other.lootEligible = {hero};
        CHECK(ErrR(A.CommitKill(w.f, w.seq, other)) == WErr::Conflict);
        CHECK(h.scalar("SELECT COUNT(*) FROM world_ground_item_loot WHERE entity_id=70511") == 3);
    }

    // --- shared party window (user decision 2026-12-24, GameServer defaults lootOwnerMs = 0 / lootPublicMs = 30 s):
    // the killer AND every member of the kill-time party may take the drop from its creation; later joiners and
    // strangers only from publicAt (exact boundary); a solo kill's set is the killer alone.
    {
        constexpr int64_t kShared = 30000;
        clk = T0;
        CHECK(KillWithDrop(w, 70060, 70560, hero, party, 0, kShared) == WErr::Ok);
        CHECK(KillWithDrop(w, 70061, 70561, hero, party, 0, kShared) == WErr::Ok);
        CHECK(KillWithDrop(w, 70062, 70562, stranger, {stranger}, 0, kShared) == WErr::Ok);
        GroundItem g;
        CHECK(OnGround(A, R, 70560, &g) && g.lootOwner == hero && g.lootOwnerUntilDbMs == T0 &&
              g.lootPublicAtDbMs == T0 + kShared);
        ExpectRefused(w, h, R, 70560, late);      // joined after the kill: never in the snapshot
        ExpectRefused(w, h, R, 70560, stranger);
        const int64_t mateBefore = Held(h, mate);
        CHECK(Pick(w, 70560, mate) == WErr::Ok);  // captured member, at the very creation instant (not killer-only)
        CHECK(Held(h, mate) == mateBefore + 1);
        clk = T0 + kShared - 1;
        ExpectRefused(w, h, R, 70561, stranger);  // last refused millisecond
        ExpectRefused(w, h, R, 70562, hero);      // solo kill by `stranger`: nobody else, not even an old partner
        CHECK(Pick(w, 70562, stranger) == WErr::Ok);
        clk = T0 + kShared;                       // boundary: public
        CHECK(Pick(w, 70561, late) == WErr::Ok);
        CHECK(Pick(w, 70561, stranger) == WErr::AlreadyTaken);  // exactly one winner
        // Pure rule (LootAllows) with ownerUntil == created: eligibility alone decides inside the window.
        using detail::LootAllows;
        CHECK(LootAllows(hero, T0, T0 + kShared, true, mate, T0));
        CHECK(!LootAllows(hero, T0, T0 + kShared, false, late, T0));
        CHECK(!LootAllows(hero, T0, T0 + kShared, false, late, T0 + kShared - 1));
        CHECK(LootAllows(hero, T0, T0 + kShared, false, late, T0 + kShared));
        CHECK(LootAllows(hero, T0, T0 + kShared, false, hero, T0));   // the killer even if not flagged eligible
        CHECK(LootAllows(0, 0, 0, false, late, 0));                     // ownerless (player/legacy) item: public
        CHECK(!LootAllows(hero, T0 + 1, T0 + kShared, true, mate, T0)); // a killer-only phase still binds members
    }

    // --- rollback: a failure after the inventory write loses neither the item nor the window.
    {
        clk = T0;
        CHECK(KillWithDrop(w, 70010, 70510, hero, party) == WErr::Ok);
        clk = T0 + kOwnerMs;
        CHECK(h.failEventInsert(true));
        const uint64_t seqBefore = w.seq;
        const int64_t before = Held(h, mate);
        const WErr e = Pick(w, 70510, mate);
        CHECK(e == WErr::Io || e == WErr::Conflict);
        CHECK(h.failEventInsert(false));
        CHECK(w.seq == seqBefore && OnGround(A, R, 70510) && Held(h, mate) == before);
        GroundItem g;
        CHECK(OnGround(A, R, 70510, &g) && g.lootOwnerUntilDbMs == T0 + kOwnerMs);
        clk = T0 + kOwnerMs - 1;
        ExpectRefused(w, h, R, 70510, mate);  // the window survived the rollback unchanged
        clk = T0 + kOwnerMs;
        CHECK(Pick(w, 70510, mate) == WErr::Ok);
        CHECK(Held(h, mate) == before + 1);
    }

    // --- CAS statement error (review P2): a failing UPDATE is Io (resync), never AlreadyTaken; nothing changes.
    {
        clk = T0;
        CHECK(KillWithDrop(w, 70012, 70512, hero, party) == WErr::Ok);
        clk = T0 + kOwnerMs;
        CHECK(h.failCasUpdate(true));
        const uint64_t seqBefore = w.seq;
        const int64_t before = Held(h, mate);
        const WErr e = Pick(w, 70512, mate);
        CHECK(e == WErr::Io);
        CHECK(e != WErr::AlreadyTaken);
        CHECK(h.failCasUpdate(false));
        CHECK(w.seq == seqBefore && OnGround(A, R, 70512) && Held(h, mate) == before);
        CHECK(Pick(w, 70512, mate) == WErr::Ok);  // still there and still pickable after the fault clears
        CHECK(Held(h, mate) == before + 1);
    }

    // --- concurrency: two writers (two connections) race for one item; exactly one consume.
    for (int round = 0; round < 6; round++) {
        clk = T0;
        const uint64_t drop = 70520 + uint64_t(round);
        CHECK(KillWithDrop(w, 70020 + uint64_t(round), drop, hero, party) == WErr::Ok);
        clk = round % 2 ? T0 + kPublicMs : T0 + kOwnerMs;  // party window: mate vs owner; public: mate2 vs stranger
        const int64_t c1 = round % 2 ? mate2 : mate, c2 = round % 2 ? stranger : hero;
        const int64_t before = Held(h, c1) + Held(h, c2);
        World wa = w, wb = w;
        wb.S = &B;
        WErr ea = WErr::Io, eb = WErr::Io;
        std::atomic<int> go{0};
        std::thread ta([&] { go++; while (go.load() < 2) {} ea = Pick(wa, drop, c1); });
        std::thread tb([&] { go++; while (go.load() < 2) {} eb = Pick(wb, drop, c2); });
        ta.join();
        tb.join();
        CHECK((ea == WErr::Ok) != (eb == WErr::Ok));
        CHECK(ea == WErr::Ok || ea == WErr::Conflict || ea == WErr::AlreadyTaken);
        CHECK(eb == WErr::Ok || eb == WErr::Conflict || eb == WErr::AlreadyTaken);
        w.seq = ea == WErr::Ok ? wa.seq : wb.seq;
        CHECK(Held(h, c1) + Held(h, c2) == before + 1);
        CHECK(!OnGround(A, R, drop));
        // The loser retrying on the new sequence finds the item gone.
        CHECK(Pick(w, drop, ea == WErr::Ok ? c2 : c1) == WErr::AlreadyTaken);
        CHECK(Held(h, c1) + Held(h, c2) == before + 1);
    }

    // --- expired / invalid region lease: refused, nothing consumed (also for an otherwise allowed picker).
    clk = T0;
    CHECK(KillWithDrop(w, 70030, 70530, hero, party) == WErr::Ok);
    {
        World stale = w;
        stale.f.epoch = w.f.epoch + 1;
        ExpectRefused(stale, h, R, 70530, hero, WErr::StaleEpoch);
        World other = w;
        other.f.owner = nB;
        ExpectRefused(other, h, R, 70530, hero, WErr::NotOwner);
        World behind = w;
        behind.seq = w.seq - 1;
        CHECK(Pick(behind, 70530, hero) == WErr::Conflict);
    }

    // --- restart / takeover: B (another process) takes the region over; the deadlines stay where the kill put them.
    {
        CHECK(IsOkR(A.Release(w.f)));
        ExpectRefused(w, h, R, 70530, hero, WErr::ExpiredLease);  // released lease: even the owner is refused
        auto lb = B.Acquire(R, nB, 60000);
        CHECK(IsOkR(lb));
        if (!IsOkR(lb)) return;
        World wb{&B, Fence{R, nB, std::get<Lease>(lb).epoch}, std::get<Lease>(lb).committedSeq};
        CHECK(wb.f.epoch == w.f.epoch + 1 && wb.seq == w.seq);
        GroundItem g;
        CHECK(OnGround(B, R, 70530, &g) && g.lootOwner == hero && g.lootOwnerUntilDbMs == T0 + kOwnerMs &&
              g.lootPublicAtDbMs == T0 + kPublicMs);
        clk = T0 + kOwnerMs - 1;
        ExpectRefused(wb, h, R, 70530, mate);
        ExpectRefused(w, h, R, 70530, hero, WErr::NotOwner);  // the old owner's fence is dead after the takeover
        clk = T0 + kPublicMs - 1;
        ExpectRefused(wb, h, R, 70530, stranger);
        clk = T0 + kOwnerMs;
        CHECK(Pick(wb, 70530, mate) == WErr::Ok);

        // Production clock (no fixture clock): created = the DB clock of the kill transaction; a restarted node
        // reading the row immediately afterwards still refuses a party member (30 s are not over).
        A.SetLootClockForTests(nullptr);
        B.SetLootClockForTests(nullptr);
        const int64_t dbBefore = h.scalar("SELECT " + h.dbNow);
        CHECK(KillWithDrop(wb, 70031, 70531, hero, party) == WErr::Ok);
        const int64_t dbAfter = h.scalar("SELECT " + h.dbNow);
        const int64_t created = h.scalar("SELECT loot_created_db_ms FROM world_ground_items WHERE entity_id=70531");
        CHECK(created >= dbBefore && created <= dbAfter);
        CHECK(h.scalar("SELECT loot_owner_until_db_ms FROM world_ground_items WHERE entity_id=70531") == created + kOwnerMs);
        CHECK(h.scalar("SELECT loot_public_at_db_ms FROM world_ground_items WHERE entity_id=70531") == created + kPublicMs);
        CHECK(IsOkR(B.Release(wb.f)));
        auto la2 = A.Acquire(R, nA, 60000);  // the first node comes back (restart) and takes the region again
        CHECK(IsOkR(la2));
        if (!IsOkR(la2)) return;
        World wa{&A, Fence{R, nA, std::get<Lease>(la2).epoch}, std::get<Lease>(la2).committedSeq};
        ExpectRefused(wa, h, R, 70531, mate);
        ExpectRefused(wa, h, R, 70531, stranger);
        CHECK(Pick(wa, 70531, hero) == WErr::Ok);
        CHECK(IsOkR(A.Release(wa.f)));
    }

    // --- loot deadline overflow (fixture loot clock near INT64_MAX; the DB clock itself is never near it):
    // created + lootPublicMs == INT64_MAX is fine; one more, or a zero / negative clock, refuses the whole kill
    // with Io before any write (no ground row, committed sequence unchanged). Never a saturated deadline.
    {
        constexpr int64_t kMax = INT64_MAX;
        const RegionKey R2{1, 1, 33};
        auto lo = A.Acquire(R2, nA, 60000);
        CHECK(IsOkR(lo));
        if (!IsOkR(lo)) return;
        World wo{&A, Fence{R2, nA, std::get<Lease>(lo).epoch}, std::get<Lease>(lo).committedSeq};
        std::atomic<int64_t> oc{kMax - kPublicMs};
        A.SetLootClockForTests([&oc] { return oc.load(); });
        CHECK(KillWithDrop(wo, 70040, 70540, hero, party) == WErr::Ok);  // exact boundary: public == INT64_MAX
        GroundItem g;
        CHECK(OnGround(A, R2, 70540, &g) && g.lootOwnerUntilDbMs == kMax - kPublicMs + kOwnerMs &&
              g.lootPublicAtDbMs == kMax);
        auto refused = [&](uint64_t mob, uint64_t drop, int64_t clock) {
            oc = clock;
            // The spawn Append commits on its own; then the kill alone must leave nothing behind.
            auto sp = wo.S->Append(wo.f, {++g_req, 1}, wo.seq, {{0, 0, 10, "spawn"}}, {EntityState{mob, 2, 1, 1, true, "m"}});
            CHECK(IsOkR(sp));
            if (!IsOkR(sp)) return;
            wo.seq = std::get<uint64_t>(sp);
            KillRequest k;
            k.request = {++g_req, 1};
            k.entityId = mob; k.generation = 1; k.killerCharacterId = hero;
            k.finalState = "dead"; k.eventPayload = "kill";
            k.drops = {{drop, 1, kLootItem, 1, 3.f, 4.f}};
            k.lootEligible = party; k.lootOwnerMs = kOwnerMs; k.lootPublicMs = kPublicMs;
            CHECK(ErrR(A.CommitKill(wo.f, wo.seq, k)) == WErr::Io);
            CHECK(!OnGround(A, R2, drop));
            CHECK(h.scalar("SELECT COUNT(*) FROM world_ground_items WHERE entity_id=" + std::to_string(drop)) == 0);
            auto head = A.ReadRegionHead(R2);
            CHECK(IsOkR(head) && std::get<RegionHead>(head).committedSeq == wo.seq);
        };
        refused(70041, 70541, kMax - kPublicMs + 1);  // one past the boundary
        refused(70042, 70542, 0);                     // zero clock
        refused(70043, 70543, -1);                    // negative clock
        // Control: a public kill (no loot set) never reads the loot clock and is unchanged.
        oc = -1;
        CHECK(KillWithDrop(wo, 70044, 70544, hero, {}) == WErr::Ok);
        CHECK(OnGround(A, R2, 70544));
        A.SetLootClockForTests(nullptr);
        CHECK(IsOkR(A.Release(wo.f)));
    }
}

// Upgrade v12 -> v13: a ground item row written by a v12 server (no loot columns yet).
inline bool SeedV12(const std::function<bool(const std::string&)>& exec)
{
    return exec("INSERT INTO world_ground_items(world_id, entity_id, generation, map_id, region_id, item_id, count, x, y)"
                " VALUES(1, 70900, 1, 1, 32, 7, 1, 2.5, 3.5)");
}
// After the upgrade: the old row has no owner and is public for anyone, at any time.
template <typename Store>
inline void CheckV12Public(Store& S, int64_t picker)
{
    S.AllowUnfencedActorsForTests(true);
    S.SetLootClockForTests([] { return int64_t(0); });  // even "before" any window: no owner -> public
    const RegionKey R{1, 1, 32};
    auto l = S.Acquire(R, NodeIdentity{802, 1}, 60000);
    CHECK(IsOkR(l));
    if (!IsOkR(l)) return;
    World w{&S, Fence{R, NodeIdentity{802, 1}, std::get<Lease>(l).epoch}, std::get<Lease>(l).committedSeq};
    GroundItem g;
    CHECK(OnGround(S, R, 70900, &g) && g.lootOwner == 0 && g.lootOwnerUntilDbMs == 0 && g.lootPublicAtDbMs == 0);
    CHECK(Pick(w, 70900, picker) == WErr::Ok);
    CHECK(!OnGround(S, R, 70900));
    S.SetLootClockForTests(nullptr);
}

} // namespace loot_cases
