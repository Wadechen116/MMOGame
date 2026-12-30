#pragma once

#include "GameTypes.h"
#include <array>
#include <cstdint>

// Identity and presentation metadata only. Importing this header does not
// admit Sniper to a released client, change packet framing, or grant gameplay
// authority. The server still owns catalog tuning, costs and combat validation.
namespace CharacterClassMetadata {
inline constexpr std::uint32_t LegacyCount = 4;
inline constexpr std::uint32_t Count = 5;
inline constexpr std::uint32_t SkillsPerClass = 4;
inline constexpr std::uint32_t KnownClassMask = 0x1fu;

enum class AttackCategory : std::uint8_t { Unknown = 0, Melee = 1, Ranged = 2 };

static_assert(static_cast<int>(CharacterClass::Warrior) == 0 &&
              static_cast<int>(CharacterClass::Mage) == 1 &&
              static_cast<int>(CharacterClass::Archer) == 2 &&
              static_cast<int>(CharacterClass::Assassin) == 3 &&
              static_cast<int>(CharacterClass::Sniper) == 4,
              "Character class identity is append-only");

constexpr bool Valid(std::uint32_t rawClass) noexcept { return rawClass < Count; }
constexpr bool IsLegacy(std::uint32_t rawClass) noexcept { return rawClass < LegacyCount; }

// The caller supplies an exact, accepted Town profile decision, not a claimed
// client build. Existing profiles continue to recognize only the four classes.
constexpr bool SupportsClass(std::uint32_t rawClass, bool exactTownAccepted) noexcept
{ return Valid(rawClass) && (IsLegacy(rawClass) || exactTownAccepted); }

constexpr std::uint32_t Mask(std::uint32_t rawClass) noexcept
{ return Valid(rawClass) ? (std::uint32_t{1} << rawClass) : 0; }
constexpr bool ValidClassMask(std::uint32_t mask) noexcept
{ return (mask & ~KnownClassMask) == 0; }
constexpr bool MaskAllows(std::uint32_t mask, std::uint32_t rawClass) noexcept
{ return ValidClassMask(mask) && Valid(rawClass) && (mask & Mask(rawClass)) != 0; }

constexpr const char* Name(std::uint32_t rawClass) noexcept
{
    constexpr std::array<const char*, Count> names{{"Warrior", "Mage", "Archer", "Assassin", "Sniper"}};
    return Valid(rawClass) ? names[rawClass] : nullptr;
}

constexpr AttackCategory Category(std::uint32_t rawClass) noexcept
{
    if (!Valid(rawClass)) return AttackCategory::Unknown;
    return rawClass == static_cast<std::uint32_t>(CharacterClass::Warrior) ||
           rawClass == static_cast<std::uint32_t>(CharacterClass::Assassin)
        ? AttackCategory::Melee : AttackCategory::Ranged;
}

// Existing IDs 1..16 retain their class/slot meaning. Sniper identities are
// reserved as 17..20; their authoritative MP/CD/damage/range remain catalog data.
constexpr std::uint32_t SkillId(std::uint32_t rawClass, std::uint32_t slot) noexcept
{ return Valid(rawClass) && slot < SkillsPerClass ? rawClass * SkillsPerClass + slot + 1 : 0; }

constexpr const char* SkillName(std::uint32_t rawClass, std::uint32_t slot) noexcept
{
    constexpr std::array<std::array<const char*, SkillsPerClass>, Count> names{{
        {{"Slash", "Whirlwind", "War Cry", "Execute"}},
        {{"Fireball", "Ice Storm", "Heal", "Meteor"}},
        {{"Arrow Shot", "Multi Shot", "Eagle Eye", "Rain of Arrows"}},
        {{"Backstab", "Shadow Step", "Poison Blade", "Death Mark"}},
        {{"Precision Shot", "Burst Fire", "Steady Aim", "Piercing Barrage"}}
    }};
    return Valid(rawClass) && slot < SkillsPerClass ? names[rawClass][slot] : nullptr;
}

struct BaseStats {
    std::int32_t maxHp = 0, maxMp = 0, attack = 0, defense = 0;
    float critChance = 0, critDamage = 0;
};

// This is the existing universal PlayerStats initialization baseline, including
// Sniper until the server catalog provides class-specific tuning. It is not a
// newly invented Sniper balance table or a replacement for level progression.
inline constexpr BaseStats UniversalBaseStats{100, 50, 10, 5, 0.05f, 2.0f};
inline bool TryGetBaseStats(std::uint32_t rawClass, BaseStats& out) noexcept
{
    if (!Valid(rawClass)) return false;
    out = UniversalBaseStats;
    return true;
}
} // namespace CharacterClassMetadata
