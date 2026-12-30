#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

// Catalog/ownership syntax only. These descriptors neither activate bonuses nor
// roll combat, loot, pickup, regeneration or skill procs. The server owns tuning,
// catalog lookup, item ownership, eligibility and the complete effect lifecycle.
namespace CompanionEffects {
inline constexpr std::uint32_t kBasisPointsPerWhole = 10000;
inline constexpr std::size_t kMaximumEffects = 16, kMaximumCatalogEntries = 4096;
inline constexpr std::uint64_t kMaximumValue = (std::numeric_limits<std::uint32_t>::max)();
inline constexpr std::uint64_t kMaximumEpochMs =
    static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)());
inline constexpr std::uint64_t kDayMs = 86400000;

enum class CompanionKind : std::uint8_t { Mount = 1, Pet = 2 };
enum class EffectKind : std::uint8_t {
    RunSpeedBonus = 1, Defense = 2, BlockChance = 3, DodgeChance = 4,
    CriticalChanceBonus = 5, LootBonus = 6, HpPerSecond = 7, ComboSkill = 8,
    AutoLoot = 9, ExperienceBonus = 10, AssistAttack = 11, AssistHeal = 12,
    ArmorPenetration = 13, MagicProc = 14
};
// These values deliberately match the owner's existing MountDef.durationDays.
enum class Tenure : std::uint8_t { Permanent = 0, SevenDays = 7, ThirtyDays = 30 };

struct Effect {
    EffectKind kind = EffectKind::Defense;
    // RunSpeedBonus/LootBonus/ExperienceBonus: bonus basis
    // points (10000=+100%). AutoLoot: radius in milli-tiles. Other amount effects:
    // nonnegative integer units. All values are server-supplied, uint32-bounded
    // representation, NOT an approved gameplay cap or a default balance table.
    std::uint64_t value = 0;
    std::uint16_t chanceBasisPoints = 0;
    std::uint32_t skillId = 0;
};
struct CatalogEntry {
    std::uint32_t id = 0;
    CompanionKind kind = CompanionKind::Mount;
    std::vector<Effect> effects;
};
using Catalog = std::vector<CatalogEntry>;
struct OwnedCompanion {
    std::uint64_t instanceUid = 0;
    std::uint32_t catalogId = 0;
    CompanionKind kind = CompanionKind::Mount;
    Tenure tenure = Tenure::Permanent;
    std::uint64_t expiresAtMs = 0;
};

constexpr bool Valid(CompanionKind kind) noexcept
{ return kind == CompanionKind::Mount || kind == CompanionKind::Pet; }
constexpr bool Valid(Tenure tenure) noexcept
{ return tenure == Tenure::Permanent || tenure == Tenure::SevenDays || tenure == Tenure::ThirtyDays; }
constexpr bool Valid(EffectKind kind) noexcept
{ return static_cast<std::uint8_t>(kind) >= 1 && static_cast<std::uint8_t>(kind) <= 14; }
constexpr bool Applicable(CompanionKind companion, EffectKind effect) noexcept
{
    if (!Valid(companion) || !Valid(effect)) return false;
    return companion == CompanionKind::Mount ? static_cast<std::uint8_t>(effect) <= 8
                                             : static_cast<std::uint8_t>(effect) >= 9;
}
constexpr bool ValidEffect(CompanionKind companion, const Effect& effect) noexcept
{
    if (!Applicable(companion, effect.kind) || effect.value > kMaximumValue ||
        effect.chanceBasisPoints > kBasisPointsPerWhole) return false;
    switch (effect.kind) {
    case EffectKind::BlockChance: case EffectKind::DodgeChance: case EffectKind::CriticalChanceBonus:
        return effect.value == 0 && effect.chanceBasisPoints != 0 && effect.skillId == 0;
    case EffectKind::ComboSkill:
        return effect.value == 0 && effect.chanceBasisPoints == 0 && effect.skillId != 0;
    case EffectKind::MagicProc:
        return effect.value == 0 && effect.chanceBasisPoints != 0 && effect.skillId != 0;
    default:
        return effect.value != 0 && effect.chanceBasisPoints == 0 && effect.skillId == 0;
    }
}
inline bool ValidEntry(const CatalogEntry& entry) noexcept
{
    if (!entry.id || !Valid(entry.kind) || entry.effects.size() > kMaximumEffects) return false;
    std::uint32_t seen = 0;
    for (const auto& effect : entry.effects) {
        if (!ValidEffect(entry.kind, effect)) return false;
        const auto bit = std::uint32_t{1} << static_cast<std::uint8_t>(effect.kind);
        if (seen & bit) return false;
        seen |= bit;
    }
    return true;
}
inline bool ValidCatalog(const Catalog& catalog) noexcept
{
    if (catalog.size() > kMaximumCatalogEntries) return false;
    for (std::size_t i = 0; i < catalog.size(); ++i) {
        if (!ValidEntry(catalog[i])) return false;
        for (std::size_t j = 0; j < i; ++j) if (catalog[j].id == catalog[i].id) return false;
    }
    return true;
}
constexpr bool ValidOwnership(const OwnedCompanion& owned) noexcept
{
    return owned.instanceUid && owned.catalogId && Valid(owned.kind) && Valid(owned.tenure) &&
        owned.expiresAtMs <= kMaximumEpochMs &&
        (owned.tenure == Tenure::Permanent ? owned.expiresAtMs == 0 : owned.expiresAtMs != 0);
}
inline bool MatchesCatalog(const OwnedCompanion& owned, const CatalogEntry& entry) noexcept
{ return ValidOwnership(owned) && ValidEntry(entry) && owned.catalogId == entry.id && owned.kind == entry.kind; }
constexpr bool IsActive(const OwnedCompanion& owned, std::uint64_t nowMs) noexcept
{
    return ValidOwnership(owned) && nowMs <= kMaximumEpochMs &&
        (owned.tenure == Tenure::Permanent || nowMs < owned.expiresAtMs);
}
inline bool TryCreateRentalExpiry(Tenure tenure, std::uint64_t nowMs, std::uint64_t& out) noexcept
{
    if (!Valid(tenure) || tenure == Tenure::Permanent || nowMs > kMaximumEpochMs) return false;
    const auto duration = static_cast<std::uint64_t>(tenure) * kDayMs;
    if (duration > kMaximumEpochMs - nowMs) return false;
    out = nowMs + duration;
    return true;
}
inline bool TryRenewRentalExpiry(Tenure tenure, std::uint64_t nowMs,
                                 std::uint64_t existingExpiryMs, std::uint64_t& out) noexcept
{
    // Zero denotes permanent in the owner model, so never reinterpret it as a
    // rental. New purchases use TryCreateRentalExpiry explicitly instead.
    if (!existingExpiryMs || existingExpiryMs > kMaximumEpochMs || nowMs > kMaximumEpochMs) return false;
    return TryCreateRentalExpiry(tenure, existingExpiryMs > nowMs ? existingExpiryMs : nowMs, out);
}
} // namespace CompanionEffects
