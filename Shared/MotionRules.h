#pragma once

#include "Protocol.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>

namespace MotionRules {
inline constexpr uint16_t MaxParts = 64,MaxEntitiesPerPart = 200;
inline bool Position(float x,float y)
{ return std::isfinite(x) && std::isfinite(y) && std::abs(x) <= 1e7f && std::abs(y) <= 1e7f; }
inline bool Valid(const C2S_MotionCapabilities& p) { return p.version == 1; }
inline bool Valid(const C2S_MoveInput& p) { return p.seq && p.direction <= 3 && Position(p.x,p.y); }
inline bool Valid(const C2S_ActionV1& p)
{
    return p.castSeq && Position(p.tx,p.ty) && ((p.kind == 1 && p.skillId == 0 && p.targetId) || (p.kind == 2 && p.skillId));
}
inline bool Valid(const S2C_MotionReady& p)
{
    return p.version == 1 ? p.tickHz >= 1 && p.tickHz <= 120 :
                           p.version == 0 && !p.tickHz && !p.serverTick && !p.serverTimeMs;
}
inline bool Valid(const S2C_SelfAck& p) { return p.flags <= 3 && Position(p.x,p.y); }
inline bool Valid(const S2C_ActionResult& p) { return p.castSeq && p.result <= 6; }
inline bool Valid(const S2C_CombatEvent& p)
{ return p.attackerId && p.targetId && p.damage >= 0 && p.targetHp >= 0 && p.flags <= 3; }
inline bool Valid(const MotionEntity& p)
{
    return p.id && p.kind >= 1 && p.kind <= 2 && p.direction <= 3 && p.state <= 3 &&
           p.qx >= -640000000 && p.qx <= 640000000 && p.qy >= -640000000 && p.qy <= 640000000;
}
inline bool Snapshot(const char* bytes,size_t size)
{
    if (!bytes || size < sizeof(S2C_WorldSnapshot)) return false;
    S2C_WorldSnapshot p{}; std::memcpy(&p,bytes,sizeof p);
    if (p.flags > 1 || p.count > MaxEntitiesPerPart || !p.partCount || p.partCount > MaxParts || p.partIndex >= p.partCount ||
        size != sizeof p+size_t(p.count)*sizeof(MotionEntity)) return false;
    std::array<uint64_t,MaxEntitiesPerPart> identities{};
    for (size_t i = 0; i < p.count; ++i) {
        MotionEntity entity{};
        std::memcpy(&entity,bytes+sizeof p+i*sizeof(MotionEntity),sizeof(MotionEntity));
        if (!Valid(entity)) return false;
        identities[i] = uint64_t(entity.kind)<<32 | entity.id;
    }
    const auto end = identities.begin()+p.count;
    std::sort(identities.begin(),end);
    return std::adjacent_find(identities.begin(),end) == end;
}
} // namespace MotionRules
