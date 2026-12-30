#include "ShopService.h"

namespace mmo::town {

const char* ShopStatusName(ShopStatus s) {
    switch (s) {
    case ShopStatus::Ok: return "Ok";
    case ShopStatus::BadQuantity: return "BadQuantity";
    case ShopStatus::UnknownItem: return "UnknownItem";
    case ShopStatus::NotSoldHere: return "NotSoldHere";
    case ShopStatus::NotEnoughGold: return "NotEnoughGold";
    case ShopStatus::NotEnoughPoints: return "NotEnoughPoints";
    case ShopStatus::NotSellable: return "NotSellable";
    case ShopStatus::PriceOverflow: return "PriceOverflow";
    case ShopStatus::InventoryFull: return "InventoryFull";
    case ShopStatus::EmptySlot: return "EmptySlot";
    case ShopStatus::NotEnoughItems: return "NotEnoughItems";
    case ShopStatus::ItemEquipped: return "ItemEquipped";
    case ShopStatus::GoldCapExceeded: return "GoldCapExceeded";
    case ShopStatus::OnCooldown: return "OnCooldown";
    case ShopStatus::NotAPotion: return "NotAPotion";
    }
    return "?";
}

ShopService::ShopService(const Catalog& catalog) : catalog_(catalog) {}

std::vector<uint32_t> ShopService::Inventory(ShopKind kind) const {
    std::vector<uint32_t> ids;
    for (const auto& [id, it] : catalog_.items) if (it.shop == kind) ids.push_back(id);
    return ids;
}

TxResult ShopService::Buy(ShopKind npc, Wallet& wallet, InventoryPort& inv, uint32_t itemId, int64_t qty) const {
    TxResult r;
    if (qty <= 0 || qty > 9999) { r.status = ShopStatus::BadQuantity; return r; }
    const CatalogItem* it = catalog_.Find(itemId);
    if (!it) { r.status = ShopStatus::UnknownItem; return r; }
    if (it->shop != npc) { r.status = ShopStatus::NotSoldHere; return r; }
    const uint64_t cost = (uint64_t)it->buyPrice * (uint64_t)qty;  // <= 1e8 * 9999 fits in 64 bits
    if (cost > kCurrencyMax) { r.status = ShopStatus::PriceOverflow; return r; }  // unreachable with catalog bounds
    uint64_t& balance = it->currency == Currency::Points ? wallet.points : wallet.gold;
    r.currency = it->currency;
#ifndef P2_MUTANT_NO_GOLD_CHECK
    if (balance > kCurrencyMax) { r.status = ShopStatus::GoldCapExceeded; return r; }  // corrupt balance: refuse
    if (cost > balance) {
        r.status = it->currency == Currency::Points ? ShopStatus::NotEnoughPoints : ShopStatus::NotEnoughGold;
        return r;
    }
#endif
    // Plan on a copy: top up existing stacks first, then fill empty slots.
    const size_t n = inv.SlotCount();
    std::vector<SlotValue> plan(n);
    for (size_t i = 0; i < n; ++i) plan[i] = inv.Get(i);
    uint64_t left = (uint64_t)qty;
    for (size_t i = 0; i < n && left > 0; ++i) {
        if (plan[i].itemId != itemId || plan[i].quantity >= it->maxStack) continue;
        const uint64_t room = it->maxStack - plan[i].quantity;
        const uint64_t add = left < room ? left : room;
        plan[i].quantity += (uint32_t)add;
        left -= add;
    }
    for (size_t i = 0; i < n && left > 0; ++i) {
        if (plan[i].itemId != 0 || plan[i].quantity != 0) continue;
        const uint64_t add = left < it->maxStack ? left : it->maxStack;
        plan[i] = SlotValue{itemId, (uint32_t)add};
        left -= add;
    }
    if (left > 0) { r.status = ShopStatus::InventoryFull; return r; }
    // Commit (nothing below can fail).
    for (size_t i = 0; i < n; ++i) {
        const SlotValue cur = inv.Get(i);
        if (cur.itemId != plan[i].itemId || cur.quantity != plan[i].quantity) inv.Set(i, plan[i]);
    }
    balance -= cost;  // mutant: wraps when balance < cost, the test detects it
    r.amount = cost;
    return r;
}

TxResult ShopService::Sell(Wallet& wallet, InventoryPort& inv, int slot, int64_t qty, bool fromEquipment) const {
    TxResult r;
    if (fromEquipment) { r.status = ShopStatus::ItemEquipped; return r; }
    if (qty <= 0) { r.status = ShopStatus::BadQuantity; return r; }
    if (slot < 0 || (size_t)slot >= inv.SlotCount()) { r.status = ShopStatus::EmptySlot; return r; }
    const SlotValue cur = inv.Get((size_t)slot);
    if (cur.itemId == 0 || cur.quantity == 0) { r.status = ShopStatus::EmptySlot; return r; }
    const CatalogItem* it = catalog_.Find(cur.itemId);
    if (!it) { r.status = ShopStatus::UnknownItem; return r; }
    if (it->sellPrice == 0) { r.status = ShopStatus::NotSellable; return r; }
    if ((uint64_t)qty > cur.quantity) { r.status = ShopStatus::NotEnoughItems; return r; }
    const uint64_t pay = (uint64_t)it->sellPrice * (uint64_t)qty;
    if (wallet.gold > kCurrencyMax || pay > kCurrencyMax - wallet.gold) { r.status = ShopStatus::GoldCapExceeded; return r; }
    const uint32_t remain = cur.quantity - (uint32_t)qty;
    inv.Set((size_t)slot, remain == 0 ? SlotValue{} : SlotValue{cur.itemId, remain});
    wallet.gold += pay;
    r.amount = pay;
    return r;
}

ShopStatus PotionCooldown::TryUse(uint32_t characterId, mmo::items::ItemSubtype t, uint64_t nowMs) {
    using mmo::items::ItemSubtype;
    if (t != ItemSubtype::HpPotion && t != ItemSubtype::MpPotion) return ShopStatus::NotAPotion;
    const uint64_t key = ((uint64_t)characterId << 8) | (uint64_t)t;
    auto f = nextAllowedMs_.find(key);
    if (f != nextAllowedMs_.end() && nowMs < f->second) return ShopStatus::OnCooldown;
    nextAllowedMs_[key] = nowMs + kPotionCooldownMs;
    return ShopStatus::Ok;
}

}  // namespace mmo::town
