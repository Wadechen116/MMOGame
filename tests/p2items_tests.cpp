// Lane p2items tests: equip layout rules, legacy migration, catalog parser, shop buy/sell, potion cooldown.
// argv[1] = path of Server/Data/item_catalog_town.txt.
#include "Items/EquipLayout.h"
#include "Items/ItemCatalog.h"
#include "Town/ShopService.h"
#include <cstdio>
#include <string>

using namespace mmo::items;
using namespace mmo::town;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

struct LegacyInvSlot { uint32_t itemId = 0; uint32_t quantity = 0; };  // same shape as GameData.h InventorySlot

static EquipRequest Req(uint32_t id, ItemSubtype t, ClassId c, int slot = -1) {
    EquipRequest r; r.itemId = id; r.subtype = t; r.cls = c; r.level = 50; r.levelReq = 1; r.explicitSlot = slot; return r;
}

static void TestSlotRules() {
    const struct { ItemSubtype t; EquipSlotId a; EquipSlotId b; } exp[] = {
        {ItemSubtype::OneHandSword, EquipSlotId::MainHand, EquipSlotId::Count},
        {ItemSubtype::TwoHandSword, EquipSlotId::MainHand, EquipSlotId::Count},
        {ItemSubtype::TwoHandAxe, EquipSlotId::MainHand, EquipSlotId::Count},
        {ItemSubtype::Shield, EquipSlotId::OffHand, EquipSlotId::Count},
        {ItemSubtype::OneHandStaff, EquipSlotId::MainHand, EquipSlotId::Count},
        {ItemSubtype::TwoHandStaff, EquipSlotId::MainHand, EquipSlotId::Count},
        {ItemSubtype::OneHandBow, EquipSlotId::MainHand, EquipSlotId::Count},
        {ItemSubtype::TwoHandCrossbow, EquipSlotId::MainHand, EquipSlotId::Count},
        {ItemSubtype::SingleGun, EquipSlotId::MainHand, EquipSlotId::Count},
        {ItemSubtype::DualGuns, EquipSlotId::MainHand, EquipSlotId::Count},
        {ItemSubtype::Dagger, EquipSlotId::MainHand, EquipSlotId::Count},
        {ItemSubtype::DualBlades, EquipSlotId::MainHand, EquipSlotId::Count},
        {ItemSubtype::Claws, EquipSlotId::MainHand, EquipSlotId::Count},
        {ItemSubtype::Helmet, EquipSlotId::Head, EquipSlotId::Count},
        {ItemSubtype::ChestArmor, EquipSlotId::Chest, EquipSlotId::Count},
        {ItemSubtype::LegArmor, EquipSlotId::Legs, EquipSlotId::Count},
        {ItemSubtype::Gloves, EquipSlotId::Hands, EquipSlotId::Count},
        {ItemSubtype::Boots, EquipSlotId::Feet, EquipSlotId::Count},
        {ItemSubtype::Belt, EquipSlotId::Belt, EquipSlotId::Count},
        {ItemSubtype::Wings, EquipSlotId::Wings, EquipSlotId::Count},
        {ItemSubtype::Necklace, EquipSlotId::Necklace, EquipSlotId::Count},
        {ItemSubtype::Bracelet, EquipSlotId::Bracelet1, EquipSlotId::Bracelet2},
        {ItemSubtype::Earring, EquipSlotId::Earring1, EquipSlotId::Earring2},
        {ItemSubtype::Ring, EquipSlotId::Ring1, EquipSlotId::Ring2},
        {ItemSubtype::MountItem, EquipSlotId::Mount, EquipSlotId::Count},
        {ItemSubtype::HpPotion, EquipSlotId::Count, EquipSlotId::Count},
        {ItemSubtype::MpPotion, EquipSlotId::Count, EquipSlotId::Count},
        {ItemSubtype::ProtectionCharm, EquipSlotId::Count, EquipSlotId::Count},
    };
    int covered = 0;
    for (const auto& e : exp) {
        ++covered;
        for (int s = 0; s < kEquipSlotCount; ++s) {
            const bool want = (s == (int)e.a) || (s == (int)e.b);
            if (CanEquip(e.t, (EquipSlotId)s) != want) { ++g_fail; std::printf("FAIL slot rule %s slot %d\n", SubtypeName(e.t), s); }
            else ++g_pass;
        }
    }
    CHECK(covered == (int)ItemSubtype::Count - 1);  // every subtype except None
    CHECK(!CanEquip(ItemSubtype::None, EquipSlotId::MainHand));
    const ItemSubtype twoH[] = {ItemSubtype::TwoHandSword, ItemSubtype::TwoHandAxe, ItemSubtype::TwoHandStaff,
                                ItemSubtype::TwoHandCrossbow, ItemSubtype::DualGuns, ItemSubtype::Claws, ItemSubtype::DualBlades};
    for (auto t : twoH) CHECK(IsTwoHanded(t));
    CHECK(!IsTwoHanded(ItemSubtype::OneHandSword) && !IsTwoHanded(ItemSubtype::SingleGun) && !IsTwoHanded(ItemSubtype::Shield));
    for (int i = 1; i < (int)ItemSubtype::Count; ++i) {
        ItemSubtype back;
        CHECK(ParseSubtype(SubtypeName((ItemSubtype)i), back) && back == (ItemSubtype)i);
    }
}

static void TestTwoHandShield() {
    EquipState s{};
    CHECK(Equip(s, Req(10, ItemSubtype::Shield, ClassId::Warrior)).status == EquipStatus::Ok);
    CHECK(Equip(s, Req(12, ItemSubtype::OneHandSword, ClassId::Warrior)).status == EquipStatus::Ok);  // 1H + shield ok
    // 2H with a shield on and a full inventory: refused, nothing changes
    auto r = Equip(s, Req(11, ItemSubtype::TwoHandSword, ClassId::Warrior));  // freeInventorySlots = 0
    CHECK(r.status == EquipStatus::InventoryFullForAutoUnequip);
    CHECK(s[(int)EquipSlotId::MainHand].itemId == 12 && s[(int)EquipSlotId::OffHand].itemId == 10);
    // with room: shield auto-unequipped, 1H displaced back to the source slot
    auto q = Req(11, ItemSubtype::TwoHandSword, ClassId::Warrior); q.freeInventorySlots = 1;
    r = Equip(s, q);
    CHECK(r.status == EquipStatus::Ok && r.autoUnequippedOffHandItemId == 10 && r.displacedItemId == 12);
    CHECK(s[(int)EquipSlotId::MainHand].itemId == 11 && s[(int)EquipSlotId::OffHand].itemId == 0);
    EquipState t{};
    CHECK(Equip(t, Req(20, ItemSubtype::TwoHandAxe, ClassId::Warrior)).status == EquipStatus::Ok);
    CHECK(Equip(t, Req(21, ItemSubtype::Shield, ClassId::Warrior)).status == EquipStatus::OffHandBlockedByTwoHand);
    CHECK(t[(int)EquipSlotId::OffHand].itemId == 0);
    EquipState g{};
    CHECK(Equip(g, Req(30, ItemSubtype::DualGuns, ClassId::Sniper)).status == EquipStatus::Ok);
    auto sw = Equip(g, Req(31, ItemSubtype::SingleGun, ClassId::Sniper));  // swap 2H -> 1H returns the old one
    CHECK(sw.status == EquipStatus::Ok && sw.displacedItemId == 30);
    // class / level restrictions; guns are Sniper-only (Sniper is server-local, pending Shared)
    for (int c = 0; c < kClassCount; ++c) {
        const ClassId cl = (ClassId)c;
        EquipState e{};
        const bool sniper = cl == ClassId::Sniper;
        CHECK((Equip(e, Req(50, ItemSubtype::SingleGun, cl)).status == EquipStatus::Ok) == sniper);
        EquipState e2{};
        CHECK((Equip(e2, Req(51, ItemSubtype::DualGuns, cl)).status == EquipStatus::Ok) == sniper);
        // category table: melee classes use only melee weapons, ranged classes only ranged weapons
        const bool melee = cl == ClassId::Warrior || cl == ClassId::Assassin;
        CHECK((CategoryOf(cl) == AttackCategory::Melee) == melee);
        for (int ti = 1; ti < (int)ItemSubtype::Count; ++ti) {
            const ItemSubtype st = (ItemSubtype)ti;
            if (!IsWeapon(st) || !(AllowedClasses(st) & ClassBit(cl))) continue;
            CHECK(melee ? IsMeleeWeapon(st) : IsRangedWeapon(st));
        }
    }
    CHECK(AllowedClasses(ItemSubtype::Shield) == ClassBit(ClassId::Warrior));
    CHECK(AllowedClasses(ItemSubtype::OneHandBow) == ClassBit(ClassId::Archer));
    CHECK(AllowedClasses(ItemSubtype::TwoHandCrossbow) == ClassBit(ClassId::Archer));
    EquipState c{};
    CHECK(Equip(c, Req(40, ItemSubtype::TwoHandStaff, ClassId::Warrior)).status == EquipStatus::ClassRestricted);
    CHECK(Equip(c, Req(41, ItemSubtype::TwoHandCrossbow, ClassId::Archer)).status == EquipStatus::Ok);
    auto lr = Req(42, ItemSubtype::Helmet, ClassId::Mage); lr.level = 4; lr.levelReq = 5;
    CHECK(Equip(c, lr).status == EquipStatus::LevelTooLow);
    CHECK(Equip(c, Req(43, ItemSubtype::HpPotion, ClassId::Mage)).status == EquipStatus::NotEquippable);
    CHECK(Equip(c, Req(44, ItemSubtype::Helmet, ClassId::Mage, (int)EquipSlotId::Chest)).status == EquipStatus::WrongSlot);
}

static void TestPaired() {
    const struct { ItemSubtype t; EquipSlotId a, b; } p[] = {
        {ItemSubtype::Bracelet, EquipSlotId::Bracelet1, EquipSlotId::Bracelet2},
        {ItemSubtype::Earring, EquipSlotId::Earring1, EquipSlotId::Earring2},
        {ItemSubtype::Ring, EquipSlotId::Ring1, EquipSlotId::Ring2}};
    for (const auto& e : p) {
        EquipState s{};
        auto r1 = Equip(s, Req(1, e.t, ClassId::Mage));
        auto r2 = Equip(s, Req(2, e.t, ClassId::Mage));
        CHECK(r1.status == EquipStatus::Ok && r1.slot == (int)e.a);
        CHECK(r2.status == EquipStatus::Ok && r2.slot == (int)e.b);
        CHECK(Equip(s, Req(3, e.t, ClassId::Mage)).status == EquipStatus::PairFull);
        s[(int)e.a] = EquippedItem{};  // first slot freed -> next goes there
        auto r4 = Equip(s, Req(4, e.t, ClassId::Mage));
        CHECK(r4.status == EquipStatus::Ok && r4.slot == (int)e.a);
        auto r5 = Equip(s, Req(5, e.t, ClassId::Mage, (int)e.b));  // explicit replace
        CHECK(r5.status == EquipStatus::Ok && r5.displacedItemId == 2);
    }
}

static void TestMigration() {
    const uint32_t legacy[kLegacyEquipSlots] = {1, 6, 0, 10, 0, 0};
    auto m = MigrateLegacyEquipment(legacy);
    CHECK(m.equipment[(int)EquipSlotId::MainHand] == 1);
    CHECK(m.equipment[(int)EquipSlotId::Chest] == 6);
    CHECK(m.equipment[(int)EquipSlotId::OffHand] == 10);
    CHECK(m.equipment[(int)EquipSlotId::Head] == 0);
    CHECK(m.overflow.empty());
    const uint32_t legacy2[kLegacyEquipSlots] = {0, 0, 7, 0, 99, 98};
    auto m2 = MigrateLegacyEquipment(legacy2);
    CHECK(m2.equipment[(int)EquipSlotId::Head] == 7);
    CHECK(m2.overflow.size() == 2 && m2.overflow[0].legacySlot == 4 && m2.overflow[0].itemId == 99 &&
          m2.overflow[1].legacySlot == 5 && m2.overflow[1].itemId == 98);  // lossless: slot + item kept
    int count = 0;
    for (auto id : m2.equipment) if (id) ++count;
    CHECK(count == 1);
    CHECK(LegacySlotToNew(0) == (int)EquipSlotId::MainHand && LegacySlotToNew(1) == (int)EquipSlotId::Chest &&
          LegacySlotToNew(2) == (int)EquipSlotId::Head && LegacySlotToNew(3) == (int)EquipSlotId::OffHand);
    CHECK(LegacySlotToNew(4) == -1 && LegacySlotToNew(5) == -1 && LegacySlotToNew(-1) == -1);
}

static const char* kGood = "2001|A Blade|OneHandSword|1|10|0|0|0|120|30|1|WeaponShop|Gold\n";
static bool Rejects(const std::string& t) { Catalog c; std::string e; return !ParseCatalog(t, c, e) && !e.empty(); }

static void TestParser(const Catalog& real) {
    Catalog c; std::string e;
    CHECK(ParseCatalog(std::string("# c\n\n") + kGood + "\r\n", c, e) && c.items.size() == 1);
    CHECK(Rejects(""));
    CHECK(Rejects("2001|A Blade|OneHandSword|1|10|0|0|0|120|30|1\n"));                // 11 fields
    CHECK(Rejects("2001|A Blade|OneHandSword|1|10|0|0|0|120|30|1|WeaponShop|x|Gold\n"));   // 13
    CHECK(Rejects(std::string(kGood) + kGood));                                       // dup id
    CHECK(Rejects(std::string(kGood) + "2002|A Blade|OneHandSword|1|10|0|0|0|120|30|1|WeaponShop|Gold\n"));  // dup name
    CHECK(Rejects("2001|A Blade|Spork|1|10|0|0|0|120|30|1|WeaponShop|Gold\n"));
    CHECK(Rejects("2001|A Blade|OneHandSword|1|10|0|0|0|120|30|1|Bakery|Gold\n"));
    CHECK(Rejects("2001|A Blade|OneHandSword|1|10|0|0|0|120|30|1|ArmorShop|Gold\n"));      // shop mismatch
    CHECK(Rejects("2001|A Blade|OneHandSword|1|10|0|0|0|120|130|1|WeaponShop|Gold\n"));    // sell > buy
    CHECK(Rejects("2001|A Blade|OneHandSword|1|10|0|0|0|120|30|5|WeaponShop|Gold\n"));     // stacked gear
    CHECK(Rejects("2001|A Blade|OneHandSword|0|10|0|0|0|120|30|1|WeaponShop|Gold\n"));     // level 0
    CHECK(Rejects("2001|A Blade|OneHandSword|1|-1|0|0|0|120|30|1|WeaponShop|Gold\n"));     // negative stat
    CHECK(Rejects("2001|A Blade|OneHandSword|1|1x|0|0|0|120|30|1|WeaponShop|Gold\n"));     // junk int
    CHECK(Rejects("2001|A Blade|OneHandSword|1| 1|0|0|0|120|30|1|WeaponShop|Gold\n"));     // space
    CHECK(Rejects("0|A Blade|OneHandSword|1|1|0|0|0|120|30|1|WeaponShop|Gold\n"));         // id 0
    CHECK(Rejects("2001||OneHandSword|1|1|0|0|0|120|30|1|WeaponShop|Gold\n"));             // empty name
    CHECK(Rejects("2001|A Blade|OneHandSword|1|1|0|0|0|0|0|1|WeaponShop|Gold\n"));         // buy 0
    CHECK(Rejects("2301|Tonic|HpPotion|1|0|0|0|0|10|2|99|Potion|Gold\n"));                // potion restores nothing
    CHECK(Rejects("2301|Tonic|HpPotion|1|0|0|50|0|10|2|1|Potion|Gold\n"));                // potion stack 1
    CHECK(Rejects("99999999999|A|OneHandSword|1|1|0|0|0|1|0|1|WeaponShop|Gold\n"));       // id overflow
    // the shipped catalog: every equippable subtype present, and 3 tiers each of HP and MP potions
    for (int i = 1; i < (int)ItemSubtype::Count; ++i) {
        int n = 0;
        for (const auto& [id, it] : real.items) if ((int)it.subtype == i) ++n;
        if ((ItemSubtype)i == ItemSubtype::MountItem) continue;  // sold by the mount lane
        if (IsEquippable((ItemSubtype)i) || (ItemSubtype)i == ItemSubtype::ProtectionCharm) CHECK(n >= 1); else CHECK(n == 3);
    }
}

static void TestShop(const Catalog& cat) {
    ShopService shop(cat);
    LegacyInvSlot slots[4];
    ArrayInventoryPort<LegacyInvSlot> inv(slots, 4);
    Wallet w;
    uint64_t& gold = w.gold;
    // no gold
    auto r = shop.Buy(ShopKind::Potion, w, inv, 2301, 1);
    CHECK(r.status == ShopStatus::NotEnoughGold && gold == 0 && slots[0].itemId == 0);
    gold = 1000;
    CHECK(shop.Buy(ShopKind::Potion, w, inv, 2301, 0).status == ShopStatus::BadQuantity);
    CHECK(shop.Buy(ShopKind::Potion, w, inv, 2301, -5).status == ShopStatus::BadQuantity);
    CHECK(shop.Buy(ShopKind::WeaponShop, w, inv, 2301, 1).status == ShopStatus::NotSoldHere);
    CHECK(shop.Buy(ShopKind::Potion, w, inv, 424242, 1).status == ShopStatus::UnknownItem);
    CHECK(gold == 1000);
    // stacking: 150 potions -> 99 + 51 across two slots, 1500 gold needed -> refused, then afford
    CHECK(shop.Buy(ShopKind::Potion, w, inv, 2301, 150).status == ShopStatus::NotEnoughGold);
    gold = 5000;
    r = shop.Buy(ShopKind::Potion, w, inv, 2301, 150);
    CHECK(r.status == ShopStatus::Ok && gold == 3500 && slots[0].quantity == 99 && slots[1].quantity == 51);
    // exact gold boundary
    gold = 120;
    CHECK(shop.Buy(ShopKind::WeaponShop, w, inv, 2001, 1).status == ShopStatus::Ok && gold == 0);
    // full inventory: 1 free slot left, buy 2 swords -> refused atomically
    gold = 10000;
    const LegacyInvSlot before[4] = {slots[0], slots[1], slots[2], slots[3]};
    CHECK(shop.Buy(ShopKind::WeaponShop, w, inv, 2002, 2).status == ShopStatus::InventoryFull);
    bool same = gold == 10000;
    for (int i = 0; i < 4; ++i) same = same && slots[i].itemId == before[i].itemId && slots[i].quantity == before[i].quantity;
    CHECK(same);
    // overflow: price * qty beyond uint32 / beyond what fits
    CHECK(shop.Buy(ShopKind::Potion, w, inv, 2301, 100000).status == ShopStatus::BadQuantity);
    // uint64 wallet: large balances are not narrowed; a corrupt balance above INT64_MAX is refused untouched
    Wallet big; big.points = 5000000000ull;  // > uint32
    LegacyInvSlot bs[1]; ArrayInventoryPort<LegacyInvSlot> binv(bs, 1);
    CHECK(shop.Buy(ShopKind::AccessoryShop, big, binv, 2201, 1).status == ShopStatus::Ok && big.points == 5000000000ull - 300);
    Wallet bad; bad.gold = kCurrencyMax + 1;
    CHECK(shop.Buy(ShopKind::Potion, bad, binv, 2301, 1).status == ShopStatus::GoldCapExceeded && bad.gold == kCurrencyMax + 1);
    // top up existing stack fills partial slot first
    gold = 1000;
    CHECK(shop.Buy(ShopKind::Potion, w, inv, 2301, 48).status == ShopStatus::Ok && slots[1].quantity == 99);
    // sell
    gold = 0;
    CHECK(shop.Sell(w, inv, 2, 1, /*fromEquipment=*/true).status == ShopStatus::ItemEquipped && gold == 0);
    CHECK(shop.Sell(w, inv, 3, 1).status == ShopStatus::EmptySlot);
    CHECK(shop.Sell(w, inv, 9, 1).status == ShopStatus::EmptySlot);
    CHECK(shop.Sell(w, inv, 0, 0).status == ShopStatus::BadQuantity);
    CHECK(shop.Sell(w, inv, 0, -1).status == ShopStatus::BadQuantity);
    CHECK(shop.Sell(w, inv, 0, 100).status == ShopStatus::NotEnoughItems);
    r = shop.Sell(w, inv, 0, 9);
    CHECK(r.status == ShopStatus::Ok && gold == 18 && slots[0].quantity == 90);
    r = shop.Sell(w, inv, 2, 1);
    CHECK(r.status == ShopStatus::Ok && gold == 48 && slots[2].itemId == 0 && slots[2].quantity == 0);
    gold = kCurrencyMax - 1;  // +2 gold would exceed INT64_MAX
    CHECK(shop.Sell(w, inv, 0, 1).status == ShopStatus::GoldCapExceeded && slots[0].quantity == 90);
    // points currency: wings cost points, gold is never touched; not sellable for gold
    LegacyInvSlot ps2[2];
    ArrayInventoryPort<LegacyInvSlot> inv2(ps2, 2);
    Wallet pw; pw.gold = 100000; pw.points = 299;
    r = shop.Buy(ShopKind::AccessoryShop, pw, inv2, 2201, 1);
    CHECK(r.status == ShopStatus::NotEnoughPoints && pw.gold == 100000 && pw.points == 299 && ps2[0].itemId == 0);
    pw.points = 350;
    r = shop.Buy(ShopKind::AccessoryShop, pw, inv2, 2201, 1);
    CHECK(r.status == ShopStatus::Ok && r.currency == Currency::Points && pw.points == 50 && pw.gold == 100000);
    r = shop.Buy(ShopKind::AccessoryShop, pw, inv2, 2206, 1);
    CHECK(r.status == ShopStatus::Ok && pw.points == 0 && ps2[1].itemId == 2206);
    CHECK(shop.Sell(pw, inv2, 0, 1).status == ShopStatus::NotSellable && ps2[0].itemId == 2201 && pw.gold == 100000);
    Wallet gw; gw.points = 100000;  // points do not pay for gold items
    CHECK(shop.Buy(ShopKind::WeaponShop, gw, inv2, 2001, 1).status == ShopStatus::NotEnoughGold && gw.points == 100000);
    CHECK(Rejects("2201|M|Wings|1|0|0|0|0|300|0|1|AccessoryShop|Gold\n"));      // premium must be points
    CHECK(Rejects("2201|M|Wings|1|0|0|0|0|300|10|1|AccessoryShop|Points\n"));   // points item sell != 0
    CHECK(Rejects("2001|A Blade|OneHandSword|1|10|0|0|0|120|30|1|WeaponShop|Gems\n"));
    // per-NPC inventories are non-empty and disjoint by construction
    for (int k = 0; k < (int)ShopKind::Count; ++k) CHECK(!shop.Inventory((ShopKind)k).empty());
}

static void TestAdapters() {
    // every server slot id pinned to design doc §3.1 / Shared EquipSlotId
    const EquipSlotId order[] = {EquipSlotId::MainHand, EquipSlotId::OffHand, EquipSlotId::Head, EquipSlotId::Chest,
        EquipSlotId::Hands, EquipSlotId::Legs, EquipSlotId::Feet, EquipSlotId::Belt, EquipSlotId::Necklace,
        EquipSlotId::Earring1, EquipSlotId::Earring2, EquipSlotId::Bracelet1, EquipSlotId::Bracelet2,
        EquipSlotId::Ring1, EquipSlotId::Ring2, EquipSlotId::Wings, EquipSlotId::Mount};
    CHECK(kEquipSlotCount == 17);
    for (int i = 0; i < 17; ++i) {
        CHECK(ToSharedSlotId(order[i]) == i);
        EquipSlotId back; CHECK(FromSharedSlotId((uint8_t)i, back) && back == order[i]);
    }
    EquipSlotId x; CHECK(!FromSharedSlotId(17, x) && !FromSharedSlotId(255, x));
    const struct { ItemSubtype t; int wc; } wc[] = {{ItemSubtype::OneHandSword, 1}, {ItemSubtype::TwoHandSword, 2},
        {ItemSubtype::Shield, 3}, {ItemSubtype::OneHandStaff, 4}, {ItemSubtype::TwoHandStaff, 5}, {ItemSubtype::OneHandBow, 6},
        {ItemSubtype::TwoHandCrossbow, 7}, {ItemSubtype::SingleGun, 8}, {ItemSubtype::DualGuns, 9},
        {ItemSubtype::DualBlades, 10}, {ItemSubtype::Claws, 11}, {ItemSubtype::TwoHandAxe, 12}, {ItemSubtype::Dagger, 13},
        {ItemSubtype::Ring, 0}, {ItemSubtype::HpPotion, 0}};
    for (const auto& e : wc) CHECK(ToSharedWeaponClass(e.t) == e.wc);
    const struct { ItemSubtype t; int it; } ty[] = {{ItemSubtype::OneHandSword, 0}, {ItemSubtype::DualGuns, 0},
        {ItemSubtype::ChestArmor, 1}, {ItemSubtype::Helmet, 2}, {ItemSubtype::Shield, 3}, {ItemSubtype::HpPotion, 4},
        {ItemSubtype::MpPotion, 4}, {ItemSubtype::Gloves, 7}, {ItemSubtype::LegArmor, 8}, {ItemSubtype::Boots, 9},
        {ItemSubtype::Belt, 10}, {ItemSubtype::Necklace, 11}, {ItemSubtype::Earring, 12}, {ItemSubtype::Bracelet, 13},
        {ItemSubtype::Ring, 14}, {ItemSubtype::Wings, 15}, {ItemSubtype::MountItem, 16}, {ItemSubtype::ProtectionCharm, 20}};
    for (const auto& e : ty) CHECK(ToSharedItemType(e.t) == e.it);
    for (int i = 1; i < (int)ItemSubtype::Count; ++i) CHECK(ToSharedItemType((ItemSubtype)i) != 0xFF);
    CHECK(ToSharedClass(ClassId::Warrior) == 0 && ToSharedClass(ClassId::Mage) == 1 && ToSharedClass(ClassId::Archer) == 2 &&
          ToSharedClass(ClassId::Assassin) == 3 && ToSharedClass(ClassId::Sniper) == 4);
}

static void TestCooldown() {
    PotionCooldown cd;
    CHECK(cd.TryUse(1, ItemSubtype::HpPotion, 1000) == ShopStatus::Ok);
    CHECK(cd.TryUse(1, ItemSubtype::HpPotion, 1999) == ShopStatus::OnCooldown);
    CHECK(cd.TryUse(1, ItemSubtype::MpPotion, 1500) == ShopStatus::Ok);  // separate group
    CHECK(cd.TryUse(2, ItemSubtype::HpPotion, 1500) == ShopStatus::Ok);  // separate character
    CHECK(cd.TryUse(1, ItemSubtype::HpPotion, 2000) == ShopStatus::Ok);
    CHECK(cd.TryUse(1, ItemSubtype::Ring, 9000) == ShopStatus::NotAPotion);
}

int main(int argc, char** argv) {
    if (argc < 2) { std::printf("usage: p2items_tests <catalog path>\n"); return 2; }
    Catalog cat; std::string err;
    if (!LoadCatalogFile(argv[1], cat, err)) { std::printf("FAIL catalog: %s\n", err.c_str()); return 1; }
    TestSlotRules();
    TestTwoHandShield();
    TestPaired();
    TestMigration();
    TestParser(cat);
    TestShop(cat);
    TestCooldown();
    TestAdapters();
    std::printf("p2items: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
