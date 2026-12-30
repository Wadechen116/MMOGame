#include "EquipLayout.h"

namespace mmo::items {
namespace {
struct SubInfo { ItemSubtype t; const char* name; uint8_t classes; };
constexpr uint8_t W = ClassBit(ClassId::Warrior), M = ClassBit(ClassId::Mage), A = ClassBit(ClassId::Archer),
                  S = ClassBit(ClassId::Assassin), N = ClassBit(ClassId::Sniper);
const SubInfo kSubs[] = {
    {ItemSubtype::OneHandSword, "OneHandSword", (uint8_t)(W | S)},
    {ItemSubtype::TwoHandSword, "TwoHandSword", W},
    {ItemSubtype::TwoHandAxe, "TwoHandAxe", W},
    {ItemSubtype::Shield, "Shield", W},
    {ItemSubtype::OneHandStaff, "OneHandStaff", M},
    {ItemSubtype::TwoHandStaff, "TwoHandStaff", M},
    {ItemSubtype::OneHandBow, "OneHandBow", A},
    {ItemSubtype::TwoHandCrossbow, "TwoHandCrossbow", A},
    {ItemSubtype::SingleGun, "SingleGun", N},
    {ItemSubtype::DualGuns, "DualGuns", N},
    {ItemSubtype::Dagger, "Dagger", S},
    {ItemSubtype::DualBlades, "DualBlades", S},
    {ItemSubtype::Claws, "Claws", S},
    {ItemSubtype::Helmet, "Helmet", kAllClasses},
    {ItemSubtype::ChestArmor, "ChestArmor", kAllClasses},
    {ItemSubtype::LegArmor, "LegArmor", kAllClasses},
    {ItemSubtype::Gloves, "Gloves", kAllClasses},
    {ItemSubtype::Boots, "Boots", kAllClasses},
    {ItemSubtype::Belt, "Belt", kAllClasses},
    {ItemSubtype::Wings, "Wings", kAllClasses},
    {ItemSubtype::Necklace, "Necklace", kAllClasses},
    {ItemSubtype::Bracelet, "Bracelet", kAllClasses},
    {ItemSubtype::Earring, "Earring", kAllClasses},
    {ItemSubtype::Ring, "Ring", kAllClasses},
    {ItemSubtype::MountItem, "MountItem", kAllClasses},
    {ItemSubtype::HpPotion, "HpPotion", kAllClasses},
    {ItemSubtype::MpPotion, "MpPotion", kAllClasses},
    {ItemSubtype::ProtectionCharm, "ProtectionCharm", kAllClasses},
};
const SubInfo* Find(ItemSubtype t) {
    for (const auto& s : kSubs) if (s.t == t) return &s;
    return nullptr;
}
EquipSlotId Primary(ItemSubtype t) {
    switch (t) {
    case ItemSubtype::Shield: return EquipSlotId::OffHand;
    case ItemSubtype::Helmet: return EquipSlotId::Head;
    case ItemSubtype::ChestArmor: return EquipSlotId::Chest;
    case ItemSubtype::LegArmor: return EquipSlotId::Legs;
    case ItemSubtype::Gloves: return EquipSlotId::Hands;
    case ItemSubtype::Boots: return EquipSlotId::Feet;
    case ItemSubtype::Belt: return EquipSlotId::Belt;
    case ItemSubtype::Wings: return EquipSlotId::Wings;
    case ItemSubtype::Necklace: return EquipSlotId::Necklace;
    case ItemSubtype::Bracelet: return EquipSlotId::Bracelet1;
    case ItemSubtype::Earring: return EquipSlotId::Earring1;
    case ItemSubtype::Ring: return EquipSlotId::Ring1;
    case ItemSubtype::MountItem: return EquipSlotId::Mount;
    default: return EquipSlotId::MainHand;  // every weapon except Shield
    }
}
}  // namespace

bool ParseSubtype(const std::string& s, ItemSubtype& out) {
    for (const auto& i : kSubs) if (s == i.name) { out = i.t; return true; }
    return false;
}
const char* SubtypeName(ItemSubtype t) { const auto* i = Find(t); return i ? i->name : "None"; }
bool IsWeapon(ItemSubtype t) { return t >= ItemSubtype::OneHandSword && t <= ItemSubtype::Claws; }
bool IsTwoHanded(ItemSubtype t) {
    return t == ItemSubtype::TwoHandSword || t == ItemSubtype::TwoHandAxe || t == ItemSubtype::TwoHandStaff ||
           t == ItemSubtype::TwoHandCrossbow || t == ItemSubtype::DualGuns || t == ItemSubtype::Claws ||
           t == ItemSubtype::DualBlades;
}
AttackCategory CategoryOf(ClassId c) {
    return (c == ClassId::Warrior || c == ClassId::Assassin) ? AttackCategory::Melee : AttackCategory::Ranged;
}
bool IsMeleeWeapon(ItemSubtype t) {
    return t == ItemSubtype::OneHandSword || t == ItemSubtype::TwoHandSword || t == ItemSubtype::TwoHandAxe ||
           t == ItemSubtype::Shield || t == ItemSubtype::Dagger || t == ItemSubtype::Claws ||
           t == ItemSubtype::DualBlades;
}
bool IsRangedWeapon(ItemSubtype t) { return IsWeapon(t) && !IsMeleeWeapon(t); }
bool IsOffHandOnly(ItemSubtype t) { return t == ItemSubtype::Shield; }
bool IsPaired(ItemSubtype t) {
    return t == ItemSubtype::Bracelet || t == ItemSubtype::Earring || t == ItemSubtype::Ring;
}
bool IsEquippable(ItemSubtype t) { return t >= ItemSubtype::OneHandSword && t <= ItemSubtype::MountItem; }
uint8_t AllowedClasses(ItemSubtype t) { const auto* i = Find(t); return i ? i->classes : 0; }

bool CanEquip(ItemSubtype t, EquipSlotId slot) {
    if (!IsEquippable(t) || slot >= EquipSlotId::Count) return false;
    const EquipSlotId p = Primary(t);
    if (slot == p) return true;
    return IsPaired(t) && slot == (EquipSlotId)((uint8_t)p + 1);
}

const char* EquipStatusName(EquipStatus s) {
    switch (s) {
    case EquipStatus::Ok: return "Ok";
    case EquipStatus::NotEquippable: return "NotEquippable";
    case EquipStatus::WrongSlot: return "WrongSlot";
    case EquipStatus::ClassRestricted: return "ClassRestricted";
    case EquipStatus::LevelTooLow: return "LevelTooLow";
    case EquipStatus::TwoHandBlockedByOffHand: return "TwoHandBlockedByOffHand: unequip the off-hand item first";
    case EquipStatus::OffHandBlockedByTwoHand: return "OffHandBlockedByTwoHand: a two-handed weapon is equipped";
    case EquipStatus::PairFull: return "PairFull";
    case EquipStatus::InventoryFullForAutoUnequip: return "InventoryFullForAutoUnequip: no room for the off-hand item";
    }
    return "?";
}

EquipResult Equip(EquipState& state, const EquipRequest& req) {
    EquipResult r;
    if (!IsEquippable(req.subtype) || req.itemId == 0) { r.status = EquipStatus::NotEquippable; return r; }
    if ((AllowedClasses(req.subtype) & ClassBit(req.cls)) == 0) { r.status = EquipStatus::ClassRestricted; return r; }
    if (req.level < req.levelReq) { r.status = EquipStatus::LevelTooLow; return r; }

    int slot = req.explicitSlot;
    if (slot < 0) {
        const EquipSlotId p = Primary(req.subtype);
        slot = (int)p;
        if (IsPaired(req.subtype)) {
            if (state[slot].itemId != 0) {
                if (state[slot + 1].itemId == 0) slot = slot + 1;
                else { r.status = EquipStatus::PairFull; return r; }
            }
        }
    }
    if (slot >= kEquipSlotCount || !CanEquip(req.subtype, (EquipSlotId)slot)) { r.status = EquipStatus::WrongSlot; return r; }

    const auto& main = state[(int)EquipSlotId::MainHand];
    const auto& off = state[(int)EquipSlotId::OffHand];
    bool unequipOff = false;
#ifndef P2_MUTANT_2H_ALLOWS_SHIELD
    // Policy (design doc §3.1): a 2H weapon auto-unequips the off-hand item into the inventory; refused only when the
    // inventory has no free slot for it. A shield onto a 2H main hand is refused.
    if (IsTwoHanded(req.subtype) && off.itemId != 0) {
        if (req.freeInventorySlots < 1) { r.status = EquipStatus::InventoryFullForAutoUnequip; return r; }
        unequipOff = true;
    }
    if (slot == (int)EquipSlotId::OffHand && main.itemId != 0 && IsTwoHanded(main.subtype)) {
        r.status = EquipStatus::OffHandBlockedByTwoHand; return r;
    }
#else
    (void)main; (void)off;
#endif
    if (unequipOff) {
        r.autoUnequippedOffHandItemId = state[(int)EquipSlotId::OffHand].itemId;
        state[(int)EquipSlotId::OffHand] = EquippedItem{};
    }
    r.displacedItemId = state[slot].itemId;
    state[slot] = EquippedItem{req.itemId, req.subtype};
    r.slot = slot;
    r.status = EquipStatus::Ok;
    return r;
}

int LegacySlotToNew(int legacySlot) {
    switch (legacySlot) {
    case 0: return (int)EquipSlotId::MainHand;
    case 1: return (int)EquipSlotId::Chest;
    case 2: return (int)EquipSlotId::Head;
    case 3: return (int)EquipSlotId::OffHand;
    default: return -1;
    }
}

MigrationResult MigrateLegacyEquipment(const uint32_t (&legacy)[kLegacyEquipSlots]) {
    MigrationResult m;
    for (int i = 0; i < kLegacyEquipSlots; ++i) {
        if (legacy[i] == 0) continue;
        const int n = LegacySlotToNew(i);
        if (n < 0) m.overflow.push_back(LegacyOverflow{i, legacy[i]});  // 4/5: unverified meaning, kept losslessly
        else m.equipment[n] = legacy[i];
    }
    return m;
}

// Shared ids are spelled out as literals on purpose (no casts): a reorder on either side breaks the pin test.
uint8_t ToSharedSlotId(EquipSlotId s) {
    switch (s) {
    case EquipSlotId::MainHand: return 0;  case EquipSlotId::OffHand: return 1;   case EquipSlotId::Head: return 2;
    case EquipSlotId::Chest: return 3;     case EquipSlotId::Hands: return 4;     case EquipSlotId::Legs: return 5;
    case EquipSlotId::Feet: return 6;      case EquipSlotId::Belt: return 7;      case EquipSlotId::Necklace: return 8;
    case EquipSlotId::Earring1: return 9;  case EquipSlotId::Earring2: return 10; case EquipSlotId::Bracelet1: return 11;
    case EquipSlotId::Bracelet2: return 12; case EquipSlotId::Ring1: return 13;   case EquipSlotId::Ring2: return 14;
    case EquipSlotId::Wings: return 15;    case EquipSlotId::Mount: return 16;    default: return 0xFF;
    }
}
bool FromSharedSlotId(uint8_t id, EquipSlotId& out) {
    for (int i = 0; i < kEquipSlotCount; ++i)
        if (ToSharedSlotId((EquipSlotId)i) == id) { out = (EquipSlotId)i; return true; }
    return false;
}
uint8_t ToSharedWeaponClass(ItemSubtype t) {
    switch (t) {
    case ItemSubtype::OneHandSword: return 1;  case ItemSubtype::TwoHandSword: return 2; case ItemSubtype::Shield: return 3;
    case ItemSubtype::OneHandStaff: return 4;  case ItemSubtype::TwoHandStaff: return 5; case ItemSubtype::OneHandBow: return 6;
    case ItemSubtype::TwoHandCrossbow: return 7; case ItemSubtype::SingleGun: return 8; case ItemSubtype::DualGuns: return 9;
    case ItemSubtype::DualBlades: return 10;   case ItemSubtype::Claws: return 11;      case ItemSubtype::TwoHandAxe: return 12;
    case ItemSubtype::Dagger: return 13;       default: return 0;
    }
}
uint8_t ToSharedItemType(ItemSubtype t) {
    if (IsWeapon(t)) return t == ItemSubtype::Shield ? 3 : 0;  // Weapon0, Shield3
    switch (t) {
    case ItemSubtype::ChestArmor: return 1; case ItemSubtype::Helmet: return 2;
    case ItemSubtype::HpPotion: case ItemSubtype::MpPotion: return 4;
    case ItemSubtype::Gloves: return 7;   case ItemSubtype::LegArmor: return 8; case ItemSubtype::Boots: return 9;
    case ItemSubtype::Belt: return 10;    case ItemSubtype::Necklace: return 11; case ItemSubtype::Earring: return 12;
    case ItemSubtype::Bracelet: return 13; case ItemSubtype::Ring: return 14;   case ItemSubtype::Wings: return 15;
    case ItemSubtype::MountItem: return 16; case ItemSubtype::ProtectionCharm: return 20;
    default: return 0xFF;
    }
}
uint8_t ToSharedClass(ClassId c) {
    switch (c) {
    case ClassId::Warrior: return 0; case ClassId::Mage: return 1; case ClassId::Archer: return 2;
    case ClassId::Assassin: return 3; case ClassId::Sniper: return 4;
    }
    return 0xFF;
}

}  // namespace mmo::items
