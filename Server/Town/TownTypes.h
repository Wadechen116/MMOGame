#pragma once
// Town value types shared by ShopService and TownWireService (lane twire split them out of ShopService.h unchanged,
// so a translation unit that also includes Server/Items/Mounts.h (which declares its own mmo::items::Currency)
// can use them without ItemCatalog.h).
#include <cstddef>
#include <cstdint>

namespace mmo::town {

// Character balances: uint64 like the wire, canonical max INT64_MAX (fits signed DB columns). DB storage is still
// uint32 gold / no points: widening is a persistence lane (RESULT.md). All arithmetic below is checked.
struct Wallet { uint64_t gold = 0; uint64_t points = 0; };
inline constexpr uint64_t kCurrencyMax = 0x7FFFFFFFFFFFFFFFull;  // INT64_MAX

struct SlotValue { uint32_t itemId = 0; uint32_t quantity = 0; };

// Inventory abstraction. Adapter for any array of structs with itemId/quantity (e.g. InventorySlot) below.
class InventoryPort {
public:
    virtual ~InventoryPort() = default;
    virtual size_t SlotCount() const = 0;
    virtual SlotValue Get(size_t i) const = 0;
    virtual void Set(size_t i, SlotValue v) = 0;
};
template <class Slot>
class ArrayInventoryPort final : public InventoryPort {
public:
    ArrayInventoryPort(Slot* slots, size_t n) : s_(slots), n_(n) {}
    size_t SlotCount() const override { return n_; }
    SlotValue Get(size_t i) const override { return {s_[i].itemId, s_[i].quantity}; }
    void Set(size_t i, SlotValue v) override { s_[i].itemId = v.itemId; s_[i].quantity = v.quantity; }
private:
    Slot* s_;
    size_t n_;
};

}  // namespace mmo::town
