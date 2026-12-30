#pragma once

#include "GameTypes.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

// Versioned town data rules only. These helpers grant no service access and do
// not mutate inventory, balances, persistence, or the six-slot legacy model.
namespace TownItemRules {
inline constexpr std::size_t kActiveSlots = 17;
inline constexpr std::size_t kStorageSlots = 20;
inline constexpr std::size_t kLegacySlots = 6;
inline constexpr std::uint32_t kKnownClassMask = 0x1fu;
inline constexpr std::uint16_t kMaxCharacterLevel = 1000;
inline constexpr std::uint64_t kMaxBalance =
    static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)());

enum class Currency : std::uint8_t { Gold = 0, Points = 1 };
struct CurrencyBalance { std::uint64_t gold = 0, points = 0; };
constexpr bool ValidCurrency(std::uint32_t value) noexcept { return value <= 1; }
constexpr bool ValidBalance(const CurrencyBalance& value) noexcept
{ return value.gold <= kMaxBalance && value.points <= kMaxBalance; }

constexpr bool ValidSlot(std::uint32_t value) noexcept { return value < kActiveSlots; }
constexpr bool ValidSlot(EquipSlotId value) noexcept
{ return ValidSlot(static_cast<std::uint32_t>(value)); }

// The old server maps Armor to slot 1 and Shield to slot 3. They must not be
// copied by index into town's OffHand=1/Chest=3. Legacy 4/5 have no implemented
// meaning, so migration must resolve them explicitly rather than invent one.
constexpr EquipSlotId LegacySlotToTown(std::uint32_t value) noexcept
{
    switch (value) {
    case 0: return EquipSlotId::MainHand;
    case 1: return EquipSlotId::Chest;
    case 2: return EquipSlotId::Helmet;
    case 3: return EquipSlotId::OffHand;
    default: return EquipSlotId::Invalid;
    }
}

constexpr bool ValidClass(CharacterClass value) noexcept
{ return static_cast<int>(value) >= 0 && static_cast<int>(value) <= 4; }
constexpr std::uint32_t ClassMask(CharacterClass value) noexcept
{ return ValidClass(value) ? (1u << static_cast<unsigned>(value)) : 0u; }
constexpr bool ValidClassMask(std::uint32_t value) noexcept
{ return value != 0 && (value & ~kKnownClassMask) == 0; }
constexpr bool ValidItemType(std::uint32_t value) noexcept { return value <= 20; }
constexpr bool ValidWeaponClass(std::uint32_t value) noexcept { return value <= 13; }

constexpr std::uint8_t ExpectedHands(WeaponClass value) noexcept
{
    switch (value) {
    case WeaponClass::OneHandSword: case WeaponClass::Shield:
    case WeaponClass::OneHandStaff: case WeaponClass::OneHandBow:
    case WeaponClass::SingleGun: case WeaponClass::Dagger: return 1;
    case WeaponClass::TwoHandSword: case WeaponClass::TwoHandStaff:
    case WeaponClass::TwoHandCrossbow: case WeaponClass::DualGuns:
    case WeaponClass::DualBlades: case WeaponClass::Claws: case WeaponClass::TwoHandAxe: return 2;
    default: return 0;
    }
}

constexpr std::uint32_t AllowedClassMask(WeaponClass value) noexcept
{
    switch (value) {
    case WeaponClass::OneHandSword:
        return ClassMask(CharacterClass::Warrior) | ClassMask(CharacterClass::Assassin);
    case WeaponClass::TwoHandSword: case WeaponClass::Shield: case WeaponClass::TwoHandAxe:
        return ClassMask(CharacterClass::Warrior);
    case WeaponClass::OneHandStaff: case WeaponClass::TwoHandStaff:
        return ClassMask(CharacterClass::Mage);
    case WeaponClass::OneHandBow: case WeaponClass::TwoHandCrossbow:
        return ClassMask(CharacterClass::Archer);
    case WeaponClass::SingleGun: case WeaponClass::DualGuns:
        return ClassMask(CharacterClass::Sniper);
    case WeaponClass::DualBlades: case WeaponClass::Claws: case WeaponClass::Dagger:
        return ClassMask(CharacterClass::Assassin);
    default: return 0;
    }
}

constexpr bool IsEquippable(ItemType value) noexcept
{
    switch (value) {
    case ItemType::Weapon: case ItemType::Armor: case ItemType::Helmet:
    case ItemType::Shield: case ItemType::Gloves: case ItemType::Legs:
    case ItemType::Boots: case ItemType::Belt: case ItemType::Necklace:
    case ItemType::Earring: case ItemType::Bracelet: case ItemType::Ring:
    case ItemType::Wings: case ItemType::MountItem: return true;
    default: return false;
    }
}

struct ItemMetadata {
    ItemType type = ItemType::Material;
    WeaponClass weaponClass = WeaponClass::None;
    std::uint8_t hands = 0;
    std::uint32_t classMask = 0;
    std::uint16_t requiredLevel = 1;
};

constexpr bool ValidItemMetadata(const ItemMetadata& value) noexcept
{
    if (!ValidItemType(static_cast<std::uint32_t>(value.type)) ||
        !ValidWeaponClass(static_cast<std::uint32_t>(value.weaponClass)) ||
        value.requiredLevel == 0 || value.requiredLevel > kMaxCharacterLevel ||
        (value.classMask & ~kKnownClassMask) != 0) return false;
    if (value.type == ItemType::Weapon || value.type == ItemType::Shield) {
        const auto allowed = AllowedClassMask(value.weaponClass);
        const bool shield = value.weaponClass == WeaponClass::Shield;
        return (value.type == ItemType::Shield) == shield && allowed != 0 &&
            value.hands == ExpectedHands(value.weaponClass) &&
            ValidClassMask(value.classMask) && (value.classMask & ~allowed) == 0;
    }
    return value.weaponClass == WeaponClass::None && value.hands == 0 &&
        (!IsEquippable(value.type) || ValidClassMask(value.classMask));
}

constexpr bool LocksOffHand(const ItemMetadata& mainHand) noexcept
{
    return ValidItemMetadata(mainHand) && mainHand.type == ItemType::Weapon &&
        mainHand.hands == 2;
}

constexpr bool SlotMatchesType(EquipSlotId slot, ItemType type) noexcept
{
    switch (slot) {
    case EquipSlotId::MainHand: return type == ItemType::Weapon;
    // Separate two-item dual wield is not admitted by this contract. DualGuns
    // and DualBlades are single two-handed instances in MainHand.
    case EquipSlotId::OffHand: return type == ItemType::Shield;
    case EquipSlotId::Helmet: return type == ItemType::Helmet;
    case EquipSlotId::Chest: return type == ItemType::Armor;
    case EquipSlotId::Gloves: return type == ItemType::Gloves;
    case EquipSlotId::Legs: return type == ItemType::Legs;
    case EquipSlotId::Boots: return type == ItemType::Boots;
    case EquipSlotId::Belt: return type == ItemType::Belt;
    case EquipSlotId::Necklace: return type == ItemType::Necklace;
    case EquipSlotId::EarringLeft: case EquipSlotId::EarringRight: return type == ItemType::Earring;
    case EquipSlotId::BraceletLeft: case EquipSlotId::BraceletRight: return type == ItemType::Bracelet;
    case EquipSlotId::RingLeft: case EquipSlotId::RingRight: return type == ItemType::Ring;
    case EquipSlotId::Wings: return type == ItemType::Wings;
    case EquipSlotId::Mount: return type == ItemType::MountItem;
    default: return false;
    }
}

constexpr bool SlotAllowsItem(EquipSlotId slot, const ItemMetadata& item,
                              CharacterClass characterClass, std::uint16_t level) noexcept
{
    return ValidSlot(slot) && ValidItemMetadata(item) && ValidClass(characterClass) &&
        level >= item.requiredLevel && level <= kMaxCharacterLevel &&
        (item.classMask & ClassMask(characterClass)) != 0 && SlotMatchesType(slot, item.type);
}

struct ItemInstance {
    std::uint64_t instanceUid = 0;
    std::uint32_t itemId = 0, quantity = 0;
    std::uint8_t enhance = 0, socketCount = 0;
    std::array<std::uint32_t, 4> gems{};
    std::uint64_t expiresAt = 0;
};

constexpr bool EmptyItemInstance(const ItemInstance& value) noexcept
{
    return value.instanceUid == 0 && value.itemId == 0 && value.quantity == 0 &&
        value.enhance == 0 && value.socketCount == 0 && value.expiresAt == 0 &&
        value.gems[0] == 0 && value.gems[1] == 0 && value.gems[2] == 0 && value.gems[3] == 0;
}
constexpr bool ValidItemInstance(const ItemInstance& value) noexcept
{
    if (EmptyItemInstance(value)) return true;
    if (!value.instanceUid || !value.itemId || !value.quantity || value.enhance > 12 ||
        value.socketCount > value.gems.size() || value.expiresAt > kMaxBalance) return false;
    for (std::size_t i = value.socketCount; i < value.gems.size(); ++i)
        if (value.gems[i] != 0) return false;
    return true;
}

using Equipment = std::array<ItemInstance, kStorageSlots>;
inline bool ValidEquipment(const Equipment& value) noexcept
{
    for (std::size_t i = 0; i < value.size(); ++i) {
        const auto& item = value[i];
        if (i >= kActiveSlots) { if (!EmptyItemInstance(item)) return false; continue; }
        if (!ValidItemInstance(item)) return false;
        if (EmptyItemInstance(item)) continue;
        if (item.quantity != 1) return false;
        for (std::size_t j = 0; j < i; ++j)
            if (value[j].instanceUid == item.instanceUid) return false;
    }
    return true;
}

// Metadata must come from the authoritative catalog, not item-instance guesses.
inline bool ValidEquipmentWithMetadata(const Equipment& value,
                                       const std::array<ItemMetadata, kStorageSlots>& metadata,
                                       CharacterClass characterClass, std::uint16_t level) noexcept
{
    if (!ValidEquipment(value) || !ValidClass(characterClass) || !level || level > kMaxCharacterLevel)
        return false;
    for (std::size_t i = 0; i < kActiveSlots; ++i)
        if (!EmptyItemInstance(value[i]) &&
            !SlotAllowsItem(static_cast<EquipSlotId>(i), metadata[i], characterClass, level)) return false;
    return EmptyItemInstance(value[0]) || !LocksOffHand(metadata[0]) || EmptyItemInstance(value[1]);
}
} // namespace TownItemRules
