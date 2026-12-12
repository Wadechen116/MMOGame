#pragma once
#include "Protocol.h"

namespace HitEventRules {
inline constexpr uint8_t Critical = 1;
inline constexpr uint8_t Skill = 2;
inline constexpr int32_t MaxDamage = 1000000000;
inline bool Kind(uint8_t value)
{ return value == uint8_t(HitEntityKind::Player) || value == uint8_t(HitEntityKind::Monster); }
inline bool Valid(const S2C_HitEvent& event)
{
    return Kind(event.attackerKind) && Kind(event.targetKind) && event.targetId != 0 &&
        (event.attackerId != 0 || event.attackerKind == uint8_t(HitEntityKind::Player)) &&
        event.damage >= 0 && event.damage <= MaxDamage && !(event.flags & ~(Critical | Skill));
}
} // namespace HitEventRules
