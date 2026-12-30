#pragma once

#include <EquipLayout.h>
#include <ShopService.h>
#include <TownItemRules.h>
#include <CharacterClassMetadata.h>
#include <array>
#include <cstdint>
#include <functional>
#include <limits>

// Candidate integration boundary for the frozen p2items model. No transaction,
// persistence, service admission, unequip mutation, or UID allocation is here.
// Link the owner's EquipLayout.cpp; its existing explicit adapters are reused.
namespace TownSharedAdapter {
namespace local = mmo::items;
namespace rules = TownItemRules;

static_assert(local::kEquipSlotCount == 17, "Re-review a changed owner equipment schema before adoption");
static_assert(mmo::town::kCurrencyMax == rules::kMaxBalance, "Currency caps must agree explicitly");

inline constexpr std::array<::EquipSlotId, 17> kCanonicalSlots{{
    ::EquipSlotId::MainHand, ::EquipSlotId::OffHand, ::EquipSlotId::Helmet, ::EquipSlotId::Chest,
    ::EquipSlotId::Gloves, ::EquipSlotId::Legs, ::EquipSlotId::Boots, ::EquipSlotId::Belt,
    ::EquipSlotId::Necklace, ::EquipSlotId::EarringLeft, ::EquipSlotId::EarringRight,
    ::EquipSlotId::BraceletLeft, ::EquipSlotId::BraceletRight, ::EquipSlotId::RingLeft,
    ::EquipSlotId::RingRight, ::EquipSlotId::Wings, ::EquipSlotId::Mount
}};
inline constexpr std::array<local::EquipSlotId, 17> kOwnerSlots{{
    local::EquipSlotId::MainHand, local::EquipSlotId::OffHand, local::EquipSlotId::Head,
    local::EquipSlotId::Chest, local::EquipSlotId::Hands, local::EquipSlotId::Legs,
    local::EquipSlotId::Feet, local::EquipSlotId::Belt, local::EquipSlotId::Necklace,
    local::EquipSlotId::Earring1, local::EquipSlotId::Earring2,
    local::EquipSlotId::Bracelet1, local::EquipSlotId::Bracelet2,
    local::EquipSlotId::Ring1, local::EquipSlotId::Ring2, local::EquipSlotId::Wings,
    local::EquipSlotId::Mount
}};

inline bool TryMapSlot(local::EquipSlotId value, ::EquipSlotId& out)
{
    const auto mapped = local::ToSharedSlotId(value);
    if (!rules::ValidSlot(mapped)) return false;
    out = kCanonicalSlots[mapped];
    return true;
}
inline bool TryMapSlotBack(::EquipSlotId value, local::EquipSlotId& out)
{
    if (!rules::ValidSlot(value)) return false;
    local::EquipSlotId candidate = local::EquipSlotId::MainHand;
    if (!local::FromSharedSlotId(static_cast<std::uint8_t>(value), candidate)) return false;
    out = candidate;
    return true;
}

inline bool TryMapClass(local::ClassId value, CharacterClass& out)
{
    constexpr std::array<CharacterClass, 5> known{{CharacterClass::Warrior, CharacterClass::Mage,
        CharacterClass::Archer, CharacterClass::Assassin, CharacterClass::Sniper}};
    const auto mapped = local::ToSharedClass(value);
    if (!CharacterClassMetadata::Valid(mapped)) return false;
    out = known[mapped];
    return true;
}
inline bool TryMapCategory(local::AttackCategory value, CharacterClassMetadata::AttackCategory& out) noexcept
{
    switch (value) {
    case local::AttackCategory::Melee: out = CharacterClassMetadata::AttackCategory::Melee; return true;
    case local::AttackCategory::Ranged: out = CharacterClassMetadata::AttackCategory::Ranged; return true;
    default: return false;
    }
}
inline bool TryClassCategory(local::ClassId value, CharacterClassMetadata::AttackCategory& out)
{
    CharacterClass mapped = CharacterClass::Warrior;
    // CategoryOf currently treats an unknown local class as Ranged. Guard its
    // input instead of turning an invalid class into a permitted category.
    return TryMapClass(value, mapped) && TryMapCategory(local::CategoryOf(value), out);
}

inline bool TryMapSubtype(local::ItemSubtype value, ItemType& itemType, WeaponClass& weaponClass)
{
    constexpr std::array<ItemType, 21> types{{ItemType::Weapon, ItemType::Armor, ItemType::Helmet,
        ItemType::Shield, ItemType::Potion, ItemType::Scroll, ItemType::Material, ItemType::Gloves,
        ItemType::Legs, ItemType::Boots, ItemType::Belt, ItemType::Necklace, ItemType::Earring,
        ItemType::Bracelet, ItemType::Ring, ItemType::Wings, ItemType::MountItem, ItemType::Gem,
        ItemType::DrillTool, ItemType::EnhanceStone, ItemType::ProtectionCharm}};
    constexpr std::array<WeaponClass, 14> weapons{{WeaponClass::None, WeaponClass::OneHandSword,
        WeaponClass::TwoHandSword, WeaponClass::Shield, WeaponClass::OneHandStaff, WeaponClass::TwoHandStaff,
        WeaponClass::OneHandBow, WeaponClass::TwoHandCrossbow, WeaponClass::SingleGun, WeaponClass::DualGuns,
        WeaponClass::DualBlades, WeaponClass::Claws, WeaponClass::TwoHandAxe, WeaponClass::Dagger}};
    const auto type = local::ToSharedItemType(value), weapon = local::ToSharedWeaponClass(value);
    if (!rules::ValidItemType(type) || !rules::ValidWeaponClass(weapon)) return false;
    const auto candidateType = types[type];
    const auto candidateWeapon = weapons[weapon];
    if (candidateType == ItemType::Weapon) {
        if (candidateWeapon == WeaponClass::None || candidateWeapon == WeaponClass::Shield) return false;
    } else if (candidateType == ItemType::Shield) {
        if (candidateWeapon != WeaponClass::Shield) return false;
    } else if (candidateWeapon != WeaponClass::None) return false;
    itemType = candidateType; weaponClass = candidateWeapon;
    return true;
}

inline bool TryMapCurrency(local::Currency value, rules::Currency& out) noexcept
{
    switch (value) {
    case local::Currency::Gold: out = rules::Currency::Gold; return true;
    case local::Currency::Points: out = rules::Currency::Points; return true;
    default: return false;
    }
}
inline bool TryMapCurrencyBack(rules::Currency value, local::Currency& out) noexcept
{
    switch (value) {
    case rules::Currency::Gold: out = local::Currency::Gold; return true;
    case rules::Currency::Points: out = local::Currency::Points; return true;
    default: return false;
    }
}
inline bool TryExportWallet(const mmo::town::Wallet& value, rules::CurrencyBalance& out) noexcept
{
    const rules::CurrencyBalance candidate{value.gold, value.points};
    if (!rules::ValidBalance(candidate)) return false;
    out = candidate;
    return true;
}
inline bool TryImportWallet(const rules::CurrencyBalance& value, mmo::town::Wallet& out) noexcept
{
    if (!rules::ValidBalance(value)) return false;
    out = mmo::town::Wallet{value.gold, value.points};
    return true;
}

// Explicit old-width compatibility types. Current Wallet is 64-bit and must
// never be constrained to these limits or silently narrowed through them.
struct LegacyWallet32 { std::uint32_t gold = 0, points = 0; };
inline bool TryExportLegacyWallet32(const LegacyWallet32& value, rules::CurrencyBalance& out) noexcept
{
    out = rules::CurrencyBalance{value.gold, value.points};
    return true;
}
inline bool TryImportLegacyWallet32(const rules::CurrencyBalance& value, LegacyWallet32& out,
                                   std::uint32_t goldCap = (std::numeric_limits<std::uint32_t>::max)()) noexcept
{
    if (!rules::ValidBalance(value) || value.gold > goldCap ||
        value.points > (std::numeric_limits<std::uint32_t>::max)()) return false;
    out = LegacyWallet32{static_cast<std::uint32_t>(value.gold), static_cast<std::uint32_t>(value.points)};
    return true;
}
inline bool TryExportLegacyGold32(std::uint32_t gold, rules::CurrencyBalance& out) noexcept
{
    out = rules::CurrencyBalance{gold, 0};
    return true;
}
inline bool TryImportLegacyGold32(const rules::CurrencyBalance& value, std::uint32_t& gold,
                                 std::uint32_t goldCap = (std::numeric_limits<std::uint32_t>::max)()) noexcept
{
    if (!rules::ValidBalance(value) || value.gold > goldCap || value.points != 0) return false;
    gold = static_cast<std::uint32_t>(value.gold);
    return true;
}

using InstanceResolver = std::function<bool(local::EquipSlotId, std::uint32_t, rules::ItemInstance&)>;

// The callback must resolve an actual owned instance from one authoritative
// snapshot. Catalog IDs are never converted into UIDs here. A false callback or
// invalid complete snapshot leaves out unchanged; callback exceptions propagate
// with out unchanged. Callers serialize/fence their resolver and game state.
inline bool TryExportEquipment(const local::EquipState& value, const InstanceResolver& resolver,
                                rules::Equipment& out)
{
    if (!resolver) return false;
    const auto source = value;
    const auto& main = source[static_cast<std::size_t>(local::EquipSlotId::MainHand)];
    const auto& off = source[static_cast<std::size_t>(local::EquipSlotId::OffHand)];
    if (main.itemId && off.itemId && local::IsTwoHanded(main.subtype)) return false;
    rules::Equipment candidate{};
    for (const auto slot : kOwnerSlots) {
        const auto& item = source[static_cast<std::size_t>(slot)];
        if (!item.itemId) { if (item.subtype != local::ItemSubtype::None) return false; continue; }
        ::EquipSlotId target = ::EquipSlotId::Invalid;
        ItemType type = ItemType::Material; WeaponClass weapon = WeaponClass::None;
        if (!TryMapSlot(slot, target) || !TryMapSubtype(item.subtype, type, weapon) ||
            !rules::SlotMatchesType(target, type)) return false;
        rules::ItemInstance resolved{};
        if (!resolver(slot, item.itemId, resolved) || resolved.itemId != item.itemId ||
            resolved.quantity != 1 || !rules::ValidItemInstance(resolved)) return false;
        candidate[static_cast<std::size_t>(target)] = resolved;
    }
    if (!rules::ValidEquipment(candidate)) return false;
    out = candidate;
    return true;
}
inline bool TryExportEquipment(const local::EquipState&, rules::Equipment&) noexcept
{ return false; } // No resolver means no fabricated instance identity, including an empty export.
} // namespace TownSharedAdapter
