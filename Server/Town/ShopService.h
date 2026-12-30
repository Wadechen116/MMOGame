#pragma once
// Lane p2items: pure server-side shop logic (no wire protocol, no persistence). Operates on an inventory port so
// GameData.h InventorySlot arrays (or a DB-backed view) can be wired later.
#include "../Items/ItemCatalog.h"
#include "TownTypes.h"  // Wallet, SlotValue, InventoryPort (split out so GameServer.h need not see ItemCatalog.h)
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace mmo::town {

using mmo::items::Catalog;
using mmo::items::CatalogItem;
using mmo::items::ShopKind;
using mmo::items::Currency;

enum class ShopStatus : uint8_t {
    Ok, BadQuantity, UnknownItem, NotSoldHere, NotEnoughGold, NotEnoughPoints, NotSellable, PriceOverflow, InventoryFull, EmptySlot,
    NotEnoughItems, ItemEquipped, GoldCapExceeded, OnCooldown, NotAPotion,
};
const char* ShopStatusName(ShopStatus s);

inline constexpr uint64_t kPotionCooldownMs = 1000;        // TUNABLE; HP and MP potions have separate groups

struct TxResult { ShopStatus status = ShopStatus::Ok; Currency currency = Currency::Gold; uint64_t amount = 0; };

class ShopService {
public:
    explicit ShopService(const Catalog& catalog);

    std::vector<uint32_t> Inventory(ShopKind kind) const;  // item ids sold by that NPC kind, ascending

    // Atomic: either gold and every touched slot change, or nothing does. qty is signed so negative input is refused.
    TxResult Buy(ShopKind npc, Wallet& wallet, InventoryPort& inv, uint32_t itemId, int64_t qty) const;
    // Sells from an inventory slot. fromEquipment=true (an equipped item) is always refused.
    TxResult Sell(Wallet& wallet, InventoryPort& inv, int slot, int64_t qty, bool fromEquipment = false) const;

private:
    const Catalog& catalog_;
};

// Potion use cooldown: one shared cooldown per group (HP potions, MP potions), per character.
class PotionCooldown {
public:
    ShopStatus TryUse(uint32_t characterId, mmo::items::ItemSubtype t, uint64_t nowMs);
private:
    std::unordered_map<uint64_t, uint64_t> nextAllowedMs_;
};

}  // namespace mmo::town
