#pragma once

#include "CharacterClassMetadata.h"
#include "Constants.h"
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

// Catalog data only. No import enables a class, changes a realm profile, applies
// combat, rolls a proc, or changes existing server range checks. The caller must
// separately enforce accepted profile, ownership, MP/CD, target and skill policy.
namespace CharacterCombatCatalog {
enum class Policy : std::uint8_t { Legacy = 0, DevelopmentProposal = 1 };

struct SkillRecord {
    std::uint32_t classId = 0, slot = 0, id = 0;
    const char* name = nullptr;
    SkillType type = SkillType::Attack;
    std::uint32_t mpCost = 0, cooldownMs = 0, damagePercent = 0, rangeMilliTiles = 0;
    bool developmentProposal = false;
};
struct Ranges {
    std::uint32_t attackMilliTiles = 0, castMilliTiles = 0;
    bool developmentProposal = false;
};

inline constexpr std::uint32_t LegacySkillCount = 16, SkillCount = 20;
static_assert(CharacterClassMetadata::Count == 5 && CharacterClassMetadata::LegacyCount == 4 &&
              CharacterClassMetadata::SkillsPerClass == 4,
              "Combat catalog identities require explicit review when classes change");
static_assert(static_cast<int>(SkillType::Attack) == 0 && static_cast<int>(SkillType::Heal) == 1 &&
              static_cast<int>(SkillType::Buff) == 2 && static_cast<int>(SkillType::Debuff) == 3 &&
              static_cast<int>(SkillType::Ultimate) == 4,
              "Existing SkillData type identities are append-only");
inline constexpr std::array<SkillRecord, SkillCount> Records{{
    {0,0,1,"Slash",SkillType::Attack,5,1000,120,2000,false},
    {0,1,2,"Whirlwind",SkillType::Attack,15,5000,180,3000,false},
    {0,2,3,"War Cry",SkillType::Buff,20,10000,0,0,false},
    {0,3,4,"Execute",SkillType::Ultimate,50,30000,350,2500,false},
    {1,0,5,"Fireball",SkillType::Attack,10,1500,150,5000,false},
    {1,1,6,"Ice Storm",SkillType::Attack,25,8000,200,6000,false},
    {1,2,7,"Heal",SkillType::Heal,15,3000,0,0,false},
    {1,3,8,"Meteor",SkillType::Ultimate,80,45000,500,8000,false},
    {2,0,9,"Arrow Shot",SkillType::Attack,5,800,110,6000,false},
    {2,1,10,"Multi Shot",SkillType::Attack,15,4000,150,6000,false},
    {2,2,11,"Eagle Eye",SkillType::Buff,10,15000,0,0,false},
    {2,3,12,"Rain of Arrows",SkillType::Ultimate,40,25000,300,10000,false},
    {3,0,13,"Backstab",SkillType::Attack,8,1200,180,1500,false},
    {3,1,14,"Shadow Step",SkillType::Buff,15,8000,0,0,false},
    {3,2,15,"Poison Blade",SkillType::Debuff,12,6000,100,1500,false},
    {3,3,16,"Death Mark",SkillType::Ultimate,60,40000,400,2000,false},
    // DEVELOPMENT PROPOSALS: initial tuning, not user-approved final balance.
    {4,0,17,"Precision Shot",SkillType::Attack,8,1200,140,7000,true},
    {4,1,18,"Burst Fire",SkillType::Attack,20,6000,220,7000,true},
    {4,2,19,"Steady Aim",SkillType::Buff,15,15000,0,0,true},
    {4,3,20,"Piercing Barrage",SkillType::Ultimate,60,35000,380,10000,true}
}};

constexpr bool ValidPolicy(Policy policy) noexcept
{ return policy == Policy::Legacy || policy == Policy::DevelopmentProposal; }
constexpr bool ValidSkillType(SkillType type) noexcept
{ return static_cast<int>(type) >= 0 && static_cast<int>(type) <= static_cast<int>(SkillType::Ultimate); }
inline bool ValidRecord(const SkillRecord& record) noexcept
{
    if (!CharacterClassMetadata::Valid(record.classId) || record.slot >= 4 ||
        record.id != CharacterClassMetadata::SkillId(record.classId,record.slot) ||
        !record.name || std::strcmp(record.name,CharacterClassMetadata::SkillName(record.classId,record.slot)) != 0 ||
        !ValidSkillType(record.type) || !record.cooldownMs ||
        record.damagePercent > static_cast<std::uint32_t>((std::numeric_limits<std::int32_t>::max)()) ||
        record.developmentProposal != (record.classId == 4)) return false;
    if (record.type == SkillType::Buff || record.type == SkillType::Heal)
        return record.damagePercent == 0 && record.rangeMilliTiles == 0;
    return record.damagePercent != 0 && record.rangeMilliTiles != 0;
}
inline bool TryGetSkill(std::uint32_t classId,std::uint32_t slot,Policy policy,SkillRecord& out) noexcept
{
    if (!ValidPolicy(policy) || !CharacterClassMetadata::Valid(classId) || slot >= 4 ||
        (classId == 4 && policy != Policy::DevelopmentProposal)) return false;
    const auto& candidate = Records[classId*4+slot];
    if (!ValidRecord(candidate)) return false;
    out = candidate; return true;
}
inline bool TryGetSkillById(std::uint32_t id,Policy policy,SkillRecord& out) noexcept
{
    if (!id || id > SkillCount) return false;
    return TryGetSkill((id-1)/4,(id-1)%4,policy,out);
}

namespace detail {
// Constants are legacy float globals. Convert only finite positive exact
// milli-tile values; never truncate a future fractional or invalid baseline.
inline bool ExactMilliTiles(float tiles,std::uint32_t& out) noexcept
{
    const double scaled = static_cast<double>(tiles)*1000.0;
    if (!std::isfinite(scaled) || scaled <= 0 ||
        scaled > static_cast<double>((std::numeric_limits<std::uint32_t>::max)()) ||
        std::floor(scaled) != scaled) return false;
    out = static_cast<std::uint32_t>(scaled); return true;
}
inline bool Ratio(std::uint32_t base,std::uint32_t numerator,std::uint32_t denominator,std::uint32_t& out) noexcept
{
    if (!denominator) return false;
    const std::uint64_t scaled = std::uint64_t(base)*numerator;
    if (scaled % denominator || scaled/denominator > (std::numeric_limits<std::uint32_t>::max)()) return false;
    out = static_cast<std::uint32_t>(scaled/denominator); return true;
}
}

inline bool TryGetRanges(std::uint32_t classId,Policy policy,Ranges& out) noexcept
{
    if (!CharacterClassMetadata::Valid(classId) || !ValidPolicy(policy)) return false;
    Ranges candidate;
    if (!detail::ExactMilliTiles(ATTACK_RANGE,candidate.attackMilliTiles) ||
        !detail::ExactMilliTiles(SKILL_CAST_RANGE,candidate.castMilliTiles)) return false;
    // Legacy keeps the exact globals for every valid identity. It does not
    // imply that the legacy realm admits Sniper; profile admission is separate.
    if (policy == Policy::DevelopmentProposal && classId != 0 && classId != 3) {
        const auto attackNumerator = classId == 1 ? 5u : classId == 2 ? 6u : 7u;
        const auto castNumerator = classId == 4 ? 7u : 6u;
        if (!detail::Ratio(candidate.attackMilliTiles,attackNumerator,2,candidate.attackMilliTiles) ||
            !detail::Ratio(candidate.castMilliTiles,castNumerator,5,candidate.castMilliTiles)) return false;
        candidate.developmentProposal = true;
    }
    out = candidate; return true;
}
} // namespace CharacterCombatCatalog
