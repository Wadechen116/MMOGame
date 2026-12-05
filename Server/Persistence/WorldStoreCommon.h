#pragma once
// Shared validation + canonical request fingerprints for every WorldStore backend (owner: Claude lane).
// Both backends MUST use these so a RequestId replays identically whichever engine stores it.
#include "IWorldStore.h"

#include <cstdint>
#include <cstring>
#include <string>

namespace mmo::store::detail {

constexpr size_t kMaxPayload = 64 * 1024, kMaxState = 64 * 1024;
constexpr int64_t kMaxCharValue = 0xffffffffLL;  // exp/gold are uint32 in the game
constexpr int64_t kMaxStack = 0x7fffffffLL;
constexpr int kMaxSlots = 256;                   // same bound as CharacterRepo::Save
constexpr uint32_t kMaxTtlMs = 600000;
enum : int { kReqPickup = 1, kReqKill = 2, kReqAppend = 3 };

inline int64_t S(uint64_t v) { int64_t r; std::memcpy(&r, &v, sizeof r); return r; }
inline uint64_t U(int64_t v) { uint64_t r; std::memcpy(&r, &v, sizeof r); return r; }

struct Fp {
    std::string b;
    Fp& U64(uint64_t v) { for (int i = 0; i < 8; i++) b.push_back(char((v >> (8 * i)) & 0xff)); return *this; }
    Fp& I64(int64_t v) { return U64(uint64_t(v)); }
    Fp& Str(const std::string& s) { U64(s.size()); b += s; return *this; }
    Fp& Region(const RegionKey& r) { return U64(r.world).U64(r.map).U64(r.region); }
};

// Validates and fingerprints. Return InvalidInput or Ok.
inline WErr AppendFp(const Fence& f, uint64_t expectedSeq, const std::vector<Event>& events,
                     const std::vector<EntityState>& upserts, std::string& out)
{
    if (events.empty() || events.size() > 4096 || upserts.size() > 4096) return WErr::InvalidInput;
    if (expectedSeq > UINT64_MAX / 2) return WErr::InvalidInput;
    Fp fp;
    fp.Region(f.region).U64(expectedSeq).U64(events.size());
    for (const auto& e : events) {
        if (e.type == 0 || e.payload.size() > kMaxPayload) return WErr::InvalidInput;
        fp.U64(e.type).Str(e.payload);
    }
    for (const auto& u : upserts) {
        if (u.entityId == 0 || u.kind == 0 || u.generation == 0 || u.version == 0 || u.state.size() > kMaxState)
            return WErr::InvalidInput;
        fp.U64(u.entityId).U64(u.kind).U64(u.generation).U64(u.version).U64(u.alive).Str(u.state);
    }
    out = std::move(fp.b);
    return WErr::Ok;
}

inline WErr KillFp(const Fence& f, const KillRequest& k, std::string& out)
{
    if (k.entityId == 0 || k.generation == 0 || k.killerCharacterId <= 0 || k.expReward < 0 || k.goldReward < 0 ||
        k.expReward > kMaxCharValue || k.goldReward > kMaxCharValue || k.drops.size() > 64 ||
        k.eventPayload.size() > kMaxPayload || k.finalState.empty() || k.finalState.size() > kMaxState)
        return WErr::InvalidInput;
    Fp fp;
    fp.Region(f.region).U64(k.entityId).U64(k.generation).I64(k.killerCharacterId).I64(k.expReward).I64(k.goldReward)
        .Str(k.eventPayload).Str(k.finalState).U64(k.drops.size());
    for (const auto& d : k.drops) {
        if (d.entityId == 0 || d.generation == 0 || d.itemId <= 0 || d.count <= 0) return WErr::InvalidInput;
        fp.U64(d.entityId).U64(d.generation).I64(d.itemId).I64(d.count);
    }
    out = std::move(fp.b);
    return WErr::Ok;
}

inline WErr PickupFp(const Fence& f, const PickupRequest& p, std::string& out)
{
    if (p.entityId == 0 || p.generation == 0 || p.characterId <= 0 || p.maxSlots <= 0 || p.maxSlots > kMaxSlots ||
        p.eventPayload.size() > kMaxPayload)
        return WErr::InvalidInput;
    Fp fp;
    fp.Region(f.region).U64(p.entityId).U64(p.generation).I64(p.characterId).I64(p.maxSlots).Str(p.eventPayload);
    out = std::move(fp.b);
    return WErr::Ok;
}

} // namespace mmo::store::detail
