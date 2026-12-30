#pragma once
// Lane p2items: strict parser for Server/Data/item_catalog_town.txt. Any malformed line rejects the whole file.
#include "EquipLayout.h"
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace mmo::items {

enum class ShopKind : uint8_t { WeaponShop = 0, ArmorShop, AccessoryShop, Potion, Count };
bool ParseShopKind(const std::string& s, ShopKind& out);
// Two currencies (user decision 2026-12-30): gold and points (premium).
enum class Currency : uint8_t { Gold = 0, Points };

struct CatalogItem {
    uint32_t id = 0;
    std::string name;
    ItemSubtype subtype = ItemSubtype::None;
    uint32_t levelReq = 0;
    int32_t atk = 0, def = 0, hp = 0, mp = 0;  // hp/mp: bonus for gear, restore amount for potions
    uint32_t buyPrice = 0, sellPrice = 0;
    uint32_t maxStack = 1;
    ShopKind shop = ShopKind::WeaponShop;
    Currency currency = Currency::Gold;  // currency of buyPrice; sellPrice is always paid in gold
};

struct Catalog {
    std::map<uint32_t, CatalogItem> items;
    const CatalogItem* Find(uint32_t id) const { auto it = items.find(id); return it == items.end() ? nullptr : &it->second; }
};

// Format (one item per line, '|' separated, exactly 13 fields; '#' comment lines and blank lines ignored):
//   id|name|subtype|levelReq|atk|def|hp|mp|buy|sell|stack|shop|currency   (currency: Gold or Points)
// Rules: id in [1, 2^31); unique id and name; name 1..31 printable ASCII, no '|'; integers strict decimal in range;
// sell <= buy; buy >= 1; equippable => stack == 1; potion => stack in [2, 999] and hp+mp > 0;
// shop must match the subtype family (weapons->WeaponShop, Helmet..Belt->ArmorShop, Wings+jewelry->AccessoryShop,
// potions->Potion, ProtectionCharm->AccessoryShop); Points items have sell == 0 (no points->gold conversion);
// Wings and ProtectionCharm must be Points; ProtectionCharm stack in [2, 999].
bool ParseCatalog(const std::string& text, Catalog& out, std::string& error);
bool LoadCatalogFile(const std::string& path, Catalog& out, std::string& error);

}  // namespace mmo::items
