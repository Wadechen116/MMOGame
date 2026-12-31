#pragma once
// Lane outbox (2026-12-31, risk R-64): the town Buy / Sell delivery outbox. Pure, header-only, game-thread only.
//
// Problem: a Buy / Sell commits points + receipt (transaction A, TownItemStore) and, later, the legacy gold + inventory
// (transaction B, the character snapshot). A crash between A and B lost the delivery for good.
//
// Design (exactly once):
//   * Transaction A also writes an UNDELIVERED town_outbox row (same op id) holding the delivery: the changed inventory
//     slots (before / after) and the legacy gold delta.
//   * Every character snapshot carries the op ids whose delivery its gold + inventory already contain
//     (CharacterRecord::townDeliveredOps). CharacterRepo::Save flips their `delivered` flag IN THE SAME TRANSACTION
//     as the gold + inventory rows (TownOutboxMark.h). So: the DB row contains a delivery  <=>  its flag is 1.
//   * World entry (town ON): the undelivered rows are exactly the deliveries the loaded row does NOT contain. Each is
//     applied once, in seq order, to the loaded state, and the op ids join the snapshot's mark list; the next durable
//     snapshot writes the state and the flags atomically. A crash before that leaves both untouched, so the next entry
//     replays the same rows onto the same DB row: no double apply, no loss, however many crashes.
//
// Gold (decision): gold is the legacy uint32 PlayerEntity::gold, never in town_wallets / the receipt transaction. The
// outbox stores the signed DELTA (Buy: -price, Sell: +value). Replay adds it to the LOADED gold (the durable value):
// gold changes that were in memory only before the crash are lost like any crash loss, the shop delta is kept.
// It cannot double-apply because the flag and the gold commit in one transaction (above). Bounds: a Buy whose delta
// would take gold below 0 sets 0 (shortfall counted and logged; the points / item side is already paid and durable);
// a Sell above UINT32_MAX caps (overflow counted).
// Items: additions go to the recorded slot when it is empty or holds the same item, else to the first empty slot; no
// room -> Blocked (nothing applied, row stays undelivered, retried at the next entry). A removal (Sell) whose item is
// not in the loaded row -> Void: the sold item never became durable, so neither does its sale (no gold, no change);
// the row is marked delivered with the next snapshot.
#include "TownTypes.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace mmo::town::outbox {

struct SlotChange {
    uint32_t slot = 0;
    SlotValue before{}, after{};
};

constexpr std::size_t kMaxChanges = 64;
constexpr std::size_t kMaxEncoded = 1024;  // == persistence::town::kMaxOutboxDeliveryLen

// "slot:bi:bq:ai:aq;..." (decimal). Empty string = no slot change.
inline std::string Encode(const std::vector<SlotChange>& v)
{
    std::string o;
    for (const auto& c : v) {
        char b[80];
        std::snprintf(b, sizeof b, "%u:%u:%u:%u:%u;", c.slot, c.before.itemId, c.before.quantity, c.after.itemId,
                      c.after.quantity);
        o += b;
    }
    return o;
}

inline bool ParseU32(const char*& p, char end, uint32_t& out)
{
    if (*p < '0' || *p > '9') return false;
    uint64_t v = 0;
    int digits = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (uint64_t)(*p - '0');
        if (++digits > 10 || v > 0xFFFFFFFFull) return false;
        ++p;
    }
    if (*p != end) return false;
    ++p;
    out = (uint32_t)v;
    return true;
}

// Strict: every slot < slotCount, each slot at most once, a change must change something, a slot value is either
// empty (0, 0) or (item >= 1, qty >= 1).
inline bool Decode(const std::string& s, std::size_t slotCount, std::vector<SlotChange>& out)
{
    out.clear();
    if (s.size() > kMaxEncoded) return false;
    const char* p = s.c_str();
    const char* end = p + s.size();
    std::vector<bool> seen(slotCount, false);
    while (p < end) {
        SlotChange c;
        if (!ParseU32(p, ':', c.slot) || !ParseU32(p, ':', c.before.itemId) || !ParseU32(p, ':', c.before.quantity) ||
            !ParseU32(p, ':', c.after.itemId) || !ParseU32(p, ';', c.after.quantity))
            return false;
        if (c.slot >= slotCount || seen[c.slot] || out.size() >= kMaxChanges) return false;
        const auto okv = [](SlotValue v) { return (v.itemId == 0) == (v.quantity == 0); };
        if (!okv(c.before) || !okv(c.after)) return false;
        if (c.before.itemId == c.after.itemId && c.before.quantity == c.after.quantity) return false;
        seen[c.slot] = true;
        out.push_back(c);
    }
    return true;
}

// The slots that differ between the live inventory and the committed plan (both InventoryPort-like).
template <class A, class B>
std::vector<SlotChange> Diff(const A& before, const B& after)
{
    std::vector<SlotChange> v;
    for (std::size_t i = 0; i < before.SlotCount() && i < after.SlotCount(); ++i) {
        const SlotValue a = before.Get(i), b = after.Get(i);
        if (a.itemId != b.itemId || a.quantity != b.quantity) v.push_back({ (uint32_t)i, a, b });
    }
    return v;
}

enum class Outcome : uint8_t { Applied, Void, Blocked, Invalid };
inline const char* OutcomeText(Outcome o)
{
    switch (o) {
    case Outcome::Applied: return "applied";
    case Outcome::Void: return "void";
    case Outcome::Blocked: return "blocked";
    case Outcome::Invalid: return "invalid";
    }
    return "?";
}

struct Result {
    Outcome outcome = Outcome::Invalid;
    int64_t goldShortfall = 0;  // Buy: price not covered by the loaded gold (gold set to 0)
    int64_t goldOverflow = 0;   // Sell: value above UINT32_MAX (capped)
    std::vector<int> changedSlots;
};

// Applies one undelivered outbox row to (inv, gold). Applied: inv/gold changed. Void / Blocked / Invalid: untouched.
inline Result Apply(InventoryPort& inv, uint32_t& gold, int64_t goldDelta, const std::string& delivery)
{
    Result r;
    std::vector<SlotChange> ch;
    if (!Decode(delivery, inv.SlotCount(), ch) || goldDelta < -(int64_t)0xFFFFFFFFLL || goldDelta > (int64_t)0xFFFFFFFFLL)
        return r;  // Invalid
    std::vector<SlotValue> work(inv.SlotCount());
    for (std::size_t i = 0; i < work.size(); ++i) work[i] = inv.Get(i);
    struct Add { uint32_t slot, item, qty; };
    std::vector<Add> adds;
    // Removals first (Sell / stack decrease): the loaded row must hold them.
    for (const auto& c : ch) {
        const SlotValue b = c.before, a = c.after;
        uint32_t remove = 0, add = 0;
        if (b.itemId != 0 && (a.itemId == b.itemId)) {
            if (b.quantity > a.quantity) remove = b.quantity - a.quantity;
            else add = a.quantity - b.quantity;
        } else {
            if (b.itemId != 0) remove = b.quantity;
            if (a.itemId != 0) add = a.quantity;
        }
        if (remove) {
            SlotValue& cur = work[c.slot];
            if (cur.itemId != b.itemId || cur.quantity < remove) { r.outcome = Outcome::Void; return r; }
            cur.quantity -= remove;
            if (cur.quantity == 0) cur.itemId = 0;
        }
        if (add) adds.push_back({ c.slot, a.itemId, add });
    }
    for (const auto& a : adds) {
        uint32_t target = a.slot;
        SlotValue& cur = work[target];
        const bool fits = (cur.itemId == 0 || cur.itemId == a.item) && (uint64_t)cur.quantity + a.qty <= 0x7FFFFFFFull;
        if (!fits) {
            bool found = false;
            for (std::size_t i = 0; i < work.size() && !found; ++i)
                if (work[i].itemId == 0) { target = (uint32_t)i; found = true; }
            if (!found) { r.outcome = Outcome::Blocked; return r; }
        }
        work[target].itemId = a.item;
        work[target].quantity += a.qty;
    }
    int64_t g = (int64_t)gold + goldDelta;
    if (g < 0) { r.goldShortfall = -g; g = 0; }
    if (g > (int64_t)0xFFFFFFFFLL) { r.goldOverflow = g - (int64_t)0xFFFFFFFFLL; g = (int64_t)0xFFFFFFFFLL; }
    for (std::size_t i = 0; i < work.size(); ++i) {
        const SlotValue cur = inv.Get(i);
        if (cur.itemId == work[i].itemId && cur.quantity == work[i].quantity) continue;
        inv.Set(i, work[i]);
        r.changedSlots.push_back((int)i);
    }
    gold = (uint32_t)g;
    r.outcome = Outcome::Applied;
    return r;
}

}  // namespace mmo::town::outbox
