#pragma once
// Lane p2items (2026-12-30): server-side full equipment layout. Shared/GameTypes.h (ItemType) and the wire protocol are
// Codex-owned, so this is a server model that can be mapped onto Shared later (see build-reports/p2items/RESULT.md).
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace mmo::items {

// Canonical server equipment layout: 17 slots, same order as docs/design/town-npc-services.md §3.1 (commit 6225084).
// Never raw-cast to/from Shared ids: use ToSharedSlotId / FromSharedSlotId (explicit tables, pinned by tests).
enum class EquipSlotId : uint8_t {
    MainHand = 0, OffHand = 1, Head = 2, Chest = 3, Hands = 4, Legs = 5, Feet = 6, Belt = 7, Necklace = 8,
    Earring1 = 9, Earring2 = 10, Bracelet1 = 11, Bracelet2 = 12, Ring1 = 13, Ring2 = 14, Wings = 15, Mount = 16,
    Count
};
inline constexpr int kEquipSlotCount = (int)EquipSlotId::Count;  // 17 (Shared MAX_EQUIP_SLOTS planned 20)

enum class ItemSubtype : uint8_t {
    None = 0,
    // weapons (hands column = 1 or 2)
    OneHandSword, TwoHandSword, TwoHandAxe, Shield, OneHandStaff, TwoHandStaff, OneHandBow, TwoHandCrossbow,
    SingleGun, DualGuns, Dagger, DualBlades, Claws,
    // armor
    Helmet, ChestArmor, LegArmor, Gloves, Boots, Belt, Wings,
    // accessories (Bracelet/Earring/Ring are paired)
    Necklace, Bracelet, Earring, Ring,
    MountItem,
    // consumables (not equippable)
    HpPotion, MpPotion,
    ProtectionCharm,  // consumed by the enhancement lane to prevent +8 break; premium (points)
    Count
};

// Character classes mirror Shared/GameTypes.h CharacterClass (Warrior=0, Mage, Archer, Assassin).
// Sniper = 4 matches Shared CharacterClass id 4 fixed by Codex (user decision 2026-12-30: guns belong to Sniper).
enum class ClassId : uint8_t { Warrior = 0, Mage = 1, Archer = 2, Assassin = 3, Sniper = 4 };
inline constexpr int kClassCount = 5;
inline constexpr uint8_t ClassBit(ClassId c) { return (uint8_t)(1u << (uint8_t)c); }
inline constexpr uint8_t kAllClasses = 0x1F;

// Attack category (user decision 2026-12-30): Melee = Warrior, Assassin; Ranged = Archer, Mage, Sniper.
enum class AttackCategory : uint8_t { Melee, Ranged };
AttackCategory CategoryOf(ClassId c);
// Weapon families: melee blades/axes/daggers/claws/shield vs ranged bows/crossbows, staves, guns.
bool IsMeleeWeapon(ItemSubtype t);
bool IsRangedWeapon(ItemSubtype t);

bool ParseSubtype(const std::string& s, ItemSubtype& out);
const char* SubtypeName(ItemSubtype t);
bool IsWeapon(ItemSubtype t);
bool IsTwoHanded(ItemSubtype t);       // occupies MainHand and blocks OffHand
bool IsOffHandOnly(ItemSubtype t);     // Shield
bool IsPaired(ItemSubtype t);          // Bracelet / Earring / Ring
bool IsEquippable(ItemSubtype t);
uint8_t AllowedClasses(ItemSubtype t); // class bitmask
bool CanEquip(ItemSubtype t, EquipSlotId slot);  // pure slot geometry, no state

struct EquippedItem { uint32_t itemId = 0; ItemSubtype subtype = ItemSubtype::None; };
using EquipState = std::array<EquippedItem, kEquipSlotCount>;

enum class EquipStatus : uint8_t {
    Ok, NotEquippable, WrongSlot, ClassRestricted, LevelTooLow,
    TwoHandBlockedByOffHand,   // equipping a 2H while OffHand holds an item: refused (no auto-unequip)
    OffHandBlockedByTwoHand,   // equipping a shield while MainHand holds a 2H: refused
    PairFull,                  // both paired slots taken and no explicit slot given
    InventoryFullForAutoUnequip, // 2H needs to move the off-hand item to the inventory and there is no room
};
const char* EquipStatusName(EquipStatus s);

struct EquipRequest {
    uint32_t itemId = 0;
    ItemSubtype subtype = ItemSubtype::None;
    uint32_t levelReq = 0;
    ClassId cls = ClassId::Warrior;
    uint32_t level = 1;
    int explicitSlot = -1;  // -1 = auto (primary slot; first free of a pair)
    // Free inventory slots AFTER the source item leaves its slot. The displaced same-slot item goes back into the
    // source slot; an auto-unequipped off-hand item needs one more free slot.
    int freeInventorySlots = 0;
};
struct EquipResult {
    EquipStatus status = EquipStatus::NotEquippable;
    int slot = -1;
    uint32_t displacedItemId = 0;  // same-slot swap: caller returns this item to the inventory (source slot)
    uint32_t autoUnequippedOffHandItemId = 0;  // 2H equip moved the off-hand item out: caller puts it in a free slot
};
// Mutates `state` only on Ok.
EquipResult Equip(EquipState& state, const EquipRequest& req);

// ---- legacy layout migration -------------------------------------------------------------------------------------
// Legacy MAX_EQUIP_SLOTS = 6 (Shared/Constants.h); HandleEquipItem used 0=Weapon 1=Armor 2=Helmet 3=Shield.
// Slots 4/5 have no verified meaning: they are NOT guessed; any item there is preserved losslessly in `overflow`
// with its legacy slot index, for the caller to keep (DB overflow area / inventory / mail).
inline constexpr int kLegacyEquipSlots = 6;
int LegacySlotToNew(int legacySlot);  // -1 = no mapping
struct LegacyOverflow { int legacySlot; uint32_t itemId; };
struct MigrationResult {
    std::array<uint32_t, kEquipSlotCount> equipment{};  // item ids in the new layout
    std::vector<LegacyOverflow> overflow;              // unmapped legacy slots, lossless
};

// ---- explicit adapters to Shared ids (fixed by Codex 2026-12-30); 0xFF = no mapping ---------------------------------
uint8_t ToSharedSlotId(EquipSlotId s);
bool FromSharedSlotId(uint8_t id, EquipSlotId& out);
uint8_t ToSharedWeaponClass(ItemSubtype t);   // None0 OneHandSword1 ... Dagger13; non-weapon -> 0
uint8_t ToSharedItemType(ItemSubtype t);      // Weapon0 Armor1 Helmet2 Shield3 Potion4 ... ProtectionCharm20
uint8_t ToSharedClass(ClassId c);
MigrationResult MigrateLegacyEquipment(const uint32_t (&legacy)[kLegacyEquipSlots]);

}  // namespace mmo::items
