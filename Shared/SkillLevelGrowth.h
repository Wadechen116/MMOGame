#pragma once

#include <cmath>
#include <cstdint>

// Authoritative numeric configuration, not permission to hit. Callers still
// validate class/owned skill, alive/local-map targets, safe zones, transfer and
// lease state, unique identities, MP and cooldown before applying any effects.
namespace SkillLevelGrowth {

inline constexpr uint32_t MaxCharacterLevel = 1000;
inline constexpr double MaxBaseCastRange = 1024.0;
inline constexpr int32_t MaxDamageMultiplier = 10000;
inline constexpr int32_t MaxDamage = 1000000000; // Same cap as HitEventRules.

enum class Anchor : uint8_t { None, Caster, Target };

struct Resolved {
    uint32_t skillId = 0;
    uint16_t level = 0; // Authoritative character level, not a learned skill rank.
    double castRange = 0;
    double areaRadius = 0; // Radius, not area in square tiles; zero for singles/support.
    Anchor anchor = Anchor::None;
    bool damaging = false;
};

inline bool ValidLevel(uint32_t level)
{
    return level >= 1 && level <= MaxCharacterLevel;
}

// IDs match GameData's four class catalogs. This resolver does not establish
// that the requesting character owns the skill. Level1 is the exact baseline;
// level1000 gives cast range150%, AoE radius175%, damage200%.
// Invalid input leaves out unchanged, so callers can validate before spending.
inline bool Resolve(uint32_t skillId, uint32_t characterLevel,
                    double baseCastRange, Resolved& out)
{
    if (skillId < 1 || skillId > 16 || !ValidLevel(characterLevel) ||
        !std::isfinite(baseCastRange) || baseCastRange < 0 ||
        baseCastRange > MaxBaseCastRange) return false;

    Resolved resolved;
    resolved.skillId = skillId;
    resolved.level = static_cast<uint16_t>(characterLevel);
    resolved.damaging = skillId != 3 && skillId != 7 && skillId != 11 && skillId != 14;
    double baseRadius = 0;
    switch (skillId) {
    case 2: baseRadius = 3.0; resolved.anchor = Anchor::Caster; break; // Whirlwind
    case 6: baseRadius = 2.5; resolved.anchor = Anchor::Target; break; // Ice Storm
    case 8: baseRadius = 3.5; resolved.anchor = Anchor::Target; break; // Meteor
    case 10: baseRadius = 1.75; resolved.anchor = Anchor::Target; break; // Multi Shot
    case 12: baseRadius = 3.0; resolved.anchor = Anchor::Target; break; // Rain of Arrows
    default: break; // Includes direct single-target Poison Blade15; no DOT.
    }
    const double growth = static_cast<double>(characterLevel - 1) / 999.0;
    resolved.castRange = baseCastRange * (1.0 + 0.5 * growth);
    resolved.areaRadius = baseRadius * (1.0 + 0.75 * growth);
    out = resolved;
    return true;
}

// One exact floor of baseDamage * (baseMultiplier/100) * levelGrowth.
// Promote BEFORE multiplying. Maximum numerator is
// INT32_MAX * 10000 * 1998 = 42,906,723,267,060,000 < INT64_MAX.
// The nonnegative quotient is saturated to the wire's 1e9 damage cap. Zero
// damage/multiplier is valid; invalid input leaves out unchanged. Defense,
// minimum applied damage, critical variance and per-target HP remain callers'
// responsibilities; do not apply this factor again for each arithmetic stage.
inline bool ScaleDamage(int32_t baseDamage, int32_t baseMultiplier,
                        uint32_t characterLevel, int32_t& out)
{
    if (baseDamage < 0 || baseMultiplier < 0 || baseMultiplier > MaxDamageMultiplier ||
        !ValidLevel(characterLevel)) return false;
    const int64_t numerator = static_cast<int64_t>(baseDamage) * baseMultiplier *
        (998 + static_cast<int64_t>(characterLevel));
    const int64_t scaled = numerator / (100 * int64_t{999});
    out = scaled > MaxDamage ? MaxDamage : static_cast<int32_t>(scaled);
    return true;
}

} // namespace SkillLevelGrowth
