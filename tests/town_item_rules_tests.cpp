#include "TownItemRules.h"
#include "Constants.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace {
using namespace TownItemRules;
unsigned checks = 0;
void Check(bool good, int line)
{
    ++checks;
    if (!good) { std::fprintf(stderr, "FAIL town item rules line %d\n", line); std::exit(1); }
}
#define CHECK(value) Check(bool(value), __LINE__)

ItemInstance Item(std::uint64_t uid = 1, std::uint32_t id = 100)
{
    ItemInstance result;
    result.instanceUid = uid; result.itemId = id; result.quantity = 1;
    return result;
}
ItemMetadata Weapon(WeaponClass weapon)
{
    return {weapon == WeaponClass::Shield ? ItemType::Shield : ItemType::Weapon,
            weapon, ExpectedHands(weapon), AllowedClassMask(weapon), 1};
}
ItemMetadata Armor(ItemType type)
{ return {type, WeaponClass::None, 0, kKnownClassMask, 1}; }

void IdentityAndMigration()
{
    CHECK(kActiveSlots == 17 && kStorageSlots == 20 && kLegacySlots == 6);
    CHECK(MAX_EQUIP_SLOTS == 6); // Shared town contract must not silently enlarge legacy arrays.
    CHECK(int(CharacterClass::Warrior) == 0 && int(CharacterClass::Mage) == 1);
    CHECK(int(CharacterClass::Archer) == 2 && int(CharacterClass::Assassin) == 3 && int(CharacterClass::Sniper) == 4);
    CHECK(int(ItemType::Weapon) == 0 && int(ItemType::Armor) == 1 && int(ItemType::Helmet) == 2);
    CHECK(int(ItemType::Shield) == 3 && int(ItemType::Potion) == 4 && int(ItemType::Scroll) == 5 && int(ItemType::Material) == 6);
    CHECK(int(ItemType::Gloves) == 7 && int(ItemType::ProtectionCharm) == 20);
    static constexpr EquipSlotId expected[]{EquipSlotId::MainHand, EquipSlotId::Chest,
                                           EquipSlotId::Helmet, EquipSlotId::OffHand};
    for (std::uint32_t raw = 0; raw < 1024; ++raw) {
        CHECK(ValidSlot(raw) == (raw < 17));
        CHECK(LegacySlotToTown(raw) == (raw < 4 ? expected[raw] : EquipSlotId::Invalid));
    }
    CHECK(!ValidSlot((std::numeric_limits<std::uint32_t>::max)()));
    CHECK(!ValidSlot(EquipSlotId::Invalid));
    CHECK(LegacySlotToTown(4) == EquipSlotId::Invalid && LegacySlotToTown(5) == EquipSlotId::Invalid);
    CHECK(LegacySlotToTown(1) != EquipSlotId::OffHand && LegacySlotToTown(3) != EquipSlotId::Chest);
    CHECK(LegacySlotToTown((std::numeric_limits<std::uint32_t>::max)()) == EquipSlotId::Invalid);
}

void CurrencyBounds()
{
    CHECK(ValidBalance({0, 0}) && ValidBalance({kMaxBalance, kMaxBalance}));
    CHECK(!ValidBalance({kMaxBalance + 1, 0}));
    CHECK(!ValidBalance({0, kMaxBalance + 1}));
    CHECK(!ValidBalance({static_cast<std::uint64_t>(-1), 0}));
    CHECK(!ValidBalance({0, static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::min)())}));
    for (std::uint32_t i = 0; i < 512; ++i) CHECK(ValidCurrency(i) == (i <= 1));
    CHECK(!ValidCurrency((std::numeric_limits<std::uint32_t>::max)()));
    CHECK(static_cast<int>(Currency::Gold) == 0 && static_cast<int>(Currency::Points) == 1);
}

void MetadataAndSlots()
{
    static constexpr std::uint8_t hands[]{0, 1, 2, 1, 1, 2, 1, 2, 1, 2, 2, 2, 2, 1};
    for (std::uint32_t i = 0; i < 256; ++i) {
        CHECK(ValidItemType(i) == (i <= 20));
        CHECK(ValidWeaponClass(i) == (i <= 13));
        if (i >= 14) continue;
        const auto weapon = static_cast<WeaponClass>(i);
        CHECK(ExpectedHands(weapon) == hands[i]);
        if (i == 0) { CHECK(AllowedClassMask(weapon) == 0 && !ValidItemMetadata(Weapon(weapon))); continue; }
        const auto metadata = Weapon(weapon); CHECK(ValidItemMetadata(metadata));
        CHECK(LocksOffHand(metadata) == (hands[i] == 2));
        for (int character = -1; character <= 6; ++character) {
            const auto klass = static_cast<CharacterClass>(character);
            const bool admitted = character >= 0 && character < 5 && (AllowedClassMask(weapon) & ClassMask(klass));
            CHECK(SlotAllowsItem(i == 3 ? EquipSlotId::OffHand : EquipSlotId::MainHand,
                                 metadata, klass, 1) == admitted);
            CHECK(!SlotAllowsItem(EquipSlotId::Chest, metadata, klass, 1));
        }
        auto invalid = metadata; invalid.hands = hands[i] == 1 ? 2 : 1; CHECK(!ValidItemMetadata(invalid));
        invalid = metadata; invalid.classMask = 0; CHECK(!ValidItemMetadata(invalid));
        invalid = metadata; invalid.classMask |= 0x20; CHECK(!ValidItemMetadata(invalid));
        invalid = metadata; invalid.requiredLevel = 0; CHECK(!ValidItemMetadata(invalid));
        invalid = metadata; invalid.requiredLevel = 1001; CHECK(!ValidItemMetadata(invalid));
    }
    CHECK(AllowedClassMask(WeaponClass::SingleGun) == ClassMask(CharacterClass::Sniper));
    CHECK(AllowedClassMask(WeaponClass::DualGuns) == ClassMask(CharacterClass::Sniper));
    CHECK(AllowedClassMask(WeaponClass::TwoHandAxe) == ClassMask(CharacterClass::Warrior));
    CHECK(AllowedClassMask(WeaponClass::Dagger) == ClassMask(CharacterClass::Assassin));
    CHECK(LocksOffHand(Weapon(WeaponClass::TwoHandAxe)));
    CHECK(!LocksOffHand(Weapon(WeaponClass::Dagger)));
    CHECK(!SlotAllowsItem(EquipSlotId::MainHand, Weapon(WeaponClass::Dagger), CharacterClass::Sniper, 1000));
    CHECK(!SlotAllowsItem(EquipSlotId::MainHand, Weapon(WeaponClass::SingleGun), CharacterClass::Archer, 1000));
    CHECK(!SlotAllowsItem(EquipSlotId::OffHand, Weapon(WeaponClass::Shield), CharacterClass::Mage, 1000));
    CHECK(!SlotAllowsItem(EquipSlotId::OffHand, Weapon(WeaponClass::OneHandSword), CharacterClass::Warrior, 1000));
    CHECK(ExpectedHands(static_cast<WeaponClass>(255)) == 0);
    CHECK(!ValidItemType((std::numeric_limits<std::uint32_t>::max)()));
    CHECK(!ValidWeaponClass((std::numeric_limits<std::uint32_t>::max)()));
    CHECK(!ValidClass(static_cast<CharacterClass>(-1)) && !ValidClass(static_cast<CharacterClass>(5)));
    CHECK(ClassMask(static_cast<CharacterClass>(255)) == 0);
    for (std::uint32_t mask = 0; mask < 128; ++mask) CHECK(ValidClassMask(mask) == (mask >= 1 && mask <= 31));

    static constexpr std::array<ItemType, 17> types{{ItemType::Weapon, ItemType::Shield, ItemType::Helmet,
        ItemType::Armor, ItemType::Gloves, ItemType::Legs, ItemType::Boots, ItemType::Belt, ItemType::Necklace,
        ItemType::Earring, ItemType::Earring, ItemType::Bracelet, ItemType::Bracelet,
        ItemType::Ring, ItemType::Ring, ItemType::Wings, ItemType::MountItem}};
    for (std::size_t slot = 0; slot < 20; ++slot) for (int type = 0; type <= 21; ++type) {
        const bool expected = slot < types.size() && types[slot] == static_cast<ItemType>(type);
        CHECK(SlotMatchesType(static_cast<EquipSlotId>(slot), static_cast<ItemType>(type)) == expected);
    }
    const auto ring = Armor(ItemType::Ring);
    CHECK(SlotAllowsItem(EquipSlotId::RingLeft, ring, CharacterClass::Sniper, 1));
    CHECK(SlotAllowsItem(EquipSlotId::RingRight, ring, CharacterClass::Sniper, 1));
    auto level = ring; level.requiredLevel = 20;
    CHECK(!SlotAllowsItem(EquipSlotId::RingLeft, level, CharacterClass::Warrior, 19));
    CHECK(SlotAllowsItem(EquipSlotId::RingLeft, level, CharacterClass::Warrior, 20));
    CHECK(!SlotAllowsItem(EquipSlotId::RingLeft, level, CharacterClass::Warrior, 1001));
    CHECK(ValidItemMetadata(ItemMetadata{}));
    auto badArmor = ring; badArmor.hands = 1; CHECK(!ValidItemMetadata(badArmor));
    badArmor = ring; badArmor.weaponClass = WeaponClass::SingleGun; CHECK(!ValidItemMetadata(badArmor));
    badArmor = ring; badArmor.classMask = 0; CHECK(!ValidItemMetadata(badArmor));
    badArmor = ring; badArmor.type = static_cast<ItemType>(-1); CHECK(!ValidItemMetadata(badArmor));
}

void InstancesAndEquipment()
{
    CHECK(EmptyItemInstance({}) && ValidItemInstance({}));
    CHECK(ValidItemInstance(Item()));
    auto invalid = Item(); invalid.instanceUid = 0; CHECK(!ValidItemInstance(invalid));
    invalid = Item(); invalid.itemId = 0; CHECK(!ValidItemInstance(invalid));
    invalid = Item(); invalid.quantity = 0; CHECK(!ValidItemInstance(invalid));
    invalid = Item(); invalid.enhance = 13; CHECK(!ValidItemInstance(invalid));
    invalid = Item(); invalid.socketCount = 5; CHECK(!ValidItemInstance(invalid));
    invalid = Item(); invalid.expiresAt = kMaxBalance + 1; CHECK(!ValidItemInstance(invalid));
    invalid = {}; invalid.enhance = 1; CHECK(!ValidItemInstance(invalid) && !EmptyItemInstance(invalid));
    invalid = {}; invalid.gems[0] = 1; CHECK(!ValidItemInstance(invalid));
    for (std::uint8_t count = 0; count <= 4; ++count) {
        auto value = Item(); value.enhance = 12; value.socketCount = count; value.expiresAt = kMaxBalance;
        for (std::size_t i = 0; i < count; ++i) value.gems[i] = static_cast<std::uint32_t>(i + 1);
        CHECK(ValidItemInstance(value));
        if (count < 4) { value.gems[count] = 10; CHECK(!ValidItemInstance(value)); }
    }
    auto largest = Item((std::numeric_limits<std::uint64_t>::max)()); CHECK(ValidItemInstance(largest));
    Equipment equipment{}; CHECK(ValidEquipment(equipment));
    for (std::size_t i = 0; i < 17; ++i) equipment[i] = Item(i + 1);
    CHECK(ValidEquipment(equipment)); // Same definition is legal when each instance UID is distinct.
    equipment[14].instanceUid = equipment[13].instanceUid; CHECK(!ValidEquipment(equipment));
    equipment[14].instanceUid = 15; equipment[5].quantity = 2; CHECK(!ValidEquipment(equipment));
    equipment[5].quantity = 1;
    for (std::size_t i = 17; i < 20; ++i) {
        equipment[i] = Item(i + 1); CHECK(!ValidEquipment(equipment)); equipment[i] = {};
    }
    CHECK(ValidEquipment(equipment));

    Equipment hands{}; std::array<ItemMetadata, 20> metadata{};
    hands[0] = Item(1); hands[1] = Item(2);
    metadata[0] = Weapon(WeaponClass::TwoHandSword); metadata[1] = Weapon(WeaponClass::Shield);
    CHECK(ValidEquipment(hands)); // Structural instance validation alone has no catalog authority.
    CHECK(!ValidEquipmentWithMetadata(hands, metadata, CharacterClass::Warrior, 1));
    metadata[0] = Weapon(WeaponClass::OneHandSword);
    CHECK(ValidEquipmentWithMetadata(hands, metadata, CharacterClass::Warrior, 1));
    CHECK(!ValidEquipmentWithMetadata(hands, metadata, CharacterClass::Mage, 1));
    CHECK(!ValidEquipmentWithMetadata(hands, metadata, CharacterClass::Warrior, 0));
    hands[1] = {}; metadata[0] = Weapon(WeaponClass::DualGuns);
    CHECK(ValidEquipmentWithMetadata(hands, metadata, CharacterClass::Sniper, 1));
    hands[13] = Item(3); hands[14] = Item(4); metadata[13] = Armor(ItemType::Ring); metadata[14] = Armor(ItemType::Ring);
    CHECK(ValidEquipmentWithMetadata(hands, metadata, CharacterClass::Sniper, 1));
    hands[14].instanceUid = 3; CHECK(!ValidEquipmentWithMetadata(hands, metadata, CharacterClass::Sniper, 1));
}
} // namespace

int main()
{
    IdentityAndMigration(); CurrencyBounds(); MetadataAndSlots(); InstancesAndEquipment();
    std::printf("PASS town item rules: %u checks\n", checks);
}
