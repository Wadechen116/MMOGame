#pragma once

#include "GameTypes.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <limits>

namespace MonsterAttackRules {

inline constexpr double ConeDegrees = 120.0;
inline constexpr double HalfAngleDegrees = 60.0;
inline constexpr double BodyReachFactor = 0.5;

// World tiles, indexed by the existing MonsterType wire/data enum:
// Slime, Goblin, Skeleton, Orc, Demon, Dragon, Boss.
static_assert(static_cast<unsigned>(MonsterType::Slime) == 0 &&
              static_cast<unsigned>(MonsterType::Goblin) == 1 &&
              static_cast<unsigned>(MonsterType::Skeleton) == 2 &&
              static_cast<unsigned>(MonsterType::Orc) == 3 &&
              static_cast<unsigned>(MonsterType::Demon) == 4 &&
              static_cast<unsigned>(MonsterType::Dragon) == 5 &&
              static_cast<unsigned>(MonsterType::Boss) == 6, "Update monster body lengths when enum indices change");
inline constexpr std::array<double, 7> BodyLengths{{2, 3, 3, 4, 5, 8, 10}};
inline constexpr double BodyLength(uint8_t monsterType)
{
    return monsterType < BodyLengths.size() ? BodyLengths[monsterType] : 0;
}

// The monster centre is the cone origin. Body length and coordinates must use
// the same world units; reach is half the FULL body length, not its radius.
// A radius which underflows to zero is an invalid configuration.
inline double Reach(double bodyLength)
{
    if (!std::isfinite(bodyLength) || bodyLength <= 0) return 0;
    const double radius = bodyLength * BodyReachFactor;
    return radius > 0 ? radius : 0;
}

inline bool InCone(double monsterX, double monsterY, double facingX, double facingY,
                   double bodyLength, double targetX, double targetY)
{
    if (!std::isfinite(monsterX) || !std::isfinite(monsterY) ||
        !std::isfinite(facingX) || !std::isfinite(facingY) ||
        !std::isfinite(targetX) || !std::isfinite(targetY)) return false;
    const double radius = Reach(bodyLength);
    const double facingScale = (std::max)(std::abs(facingX), std::abs(facingY));
    if (radius <= 0 || facingScale <= 0) return false;

    const double dx = targetX - monsterX;
    const double dy = targetY - monsterY;
    // An overflowing finite-coordinate difference is necessarily outside:
    // reach cannot exceed DBL_MAX/2. Never normalize that infinite result.
    if (!std::isfinite(dx) || !std::isfinite(dy)) return false;
    const double offsetScale = (std::max)(std::abs(dx), std::abs(dy));
    if (offsetScale == 0) return true;
    if (offsetScale > radius) return false;

    // Max-component scaling keeps every hypot input bounded and avoids the
    // subnormal-normalization error of dividing directly by hypot(dx,dy).
    const double sx = dx / offsetScale, sy = dy / offsetScale;
    const double offsetNorm = std::hypot(sx, sy);
    if (radius * 0.5 < offsetScale) {
        // Here radius/offsetScale is in [1,2], so it cannot overflow.
        // The radial comparison is strict: no world-unit epsilon or ULP
        // enlargement. It includes equality of the computed scaled lengths.
        if (offsetNorm > radius / offsetScale) return false;
    }

    const double fx = facingX / facingScale, fy = facingY / facingScale;
    const double facingNorm = std::hypot(fx, fy);
    const double cosine = (fx / facingNorm) * (sx / offsetNorm) +
                          (fy / facingNorm) * (sy / offsetNorm);
    // cos(60 degrees)==1/2 exactly. Eight double epsilons account only for
    // the scaled normalization and dot-product rounding at the inclusive
    // angular edge; no angle measured in gameplay degrees is added.
    constexpr double rounding = 8 * std::numeric_limits<double>::epsilon();
    return cosine >= 0.5 - rounding;
}

} // namespace MonsterAttackRules
