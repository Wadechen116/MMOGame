#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <vector>

// These mutations run on the game thread. Callers must serialize access if zones
// are moved to worker threads in a later milestone.
namespace ItemRules
{
struct GroundItem
{
    uint32_t entityId;
    uint32_t itemId;
    float x;
    float y;
    uint64_t createdAt;
    uint64_t lifetimeOverride = 0;  // restored item only; zero uses the configured lifetime
};

// Convert remaining durable reservation to a local lifetime without comparing different clocks.
// Snapshot dbNow is sampled before restore, so elapsed load/restore time only extends this minimum.
// This preserves the existing full-lifetime-on-restore policy; it is not a durable expiry timestamp.
inline bool RestoreLifetime(uint64_t configured, int64_t publicAtDbMs, int64_t snapshotDbNowMs,
                            uint64_t publicLifetime, uint64_t& out)
{
    if (publicAtDbMs < 0 || (publicAtDbMs > 0 && snapshotDbNowMs <= 0)) return false;
    const uint64_t remaining = publicAtDbMs > snapshotDbNowMs && publicAtDbMs > 0
        ? uint64_t(publicAtDbMs) - uint64_t(snapshotDbNowMs) : 0;
    if (remaining > std::numeric_limits<uint64_t>::max() - publicLifetime) return false;
    const uint64_t minimum = remaining + publicLifetime;
    out = configured > minimum ? configured : minimum;
    return true;
}

class GroundItems
{
public:
    explicit GroundItems(std::size_t capacity, uint64_t lifetime)
        : capacity_(capacity), lifetime_(lifetime) {}

    // Configure before spawning/restoring a map. Preserve items and the never-reused process-local ID sequence.
    void SetLifetime(uint64_t lifetime) { lifetime_ = lifetime; }

    uint32_t Spawn(uint32_t itemId, float x, float y, uint64_t now, uint64_t lifetimeOverride = 0)
    {
        if (itemId == 0 || !std::isfinite(x) || !std::isfinite(y) ||
            items_.size() >= capacity_ || nextId_ > std::numeric_limits<uint32_t>::max())
            return 0;
        // Never reuse an entity ID during this process, including after expiry.
        const auto id = static_cast<uint32_t>(nextId_++);
        items_.emplace(id, GroundItem{id, itemId, x, y, now, lifetimeOverride});
        return id;
    }

    const GroundItem* Find(uint32_t entityId) const
    {
        const auto it = items_.find(entityId);
        return it == items_.end() ? nullptr : &it->second;
    }

    // Range / liveness / lifetime checks of a pickup, without changing anything.
    bool InReach(uint32_t entityId, float x, float y, int32_t hp, float range, uint64_t now) const
    {
        const auto* drop = Find(entityId);
        if (!drop || hp <= 0 || !std::isfinite(x) || !std::isfinite(y) ||
            !std::isfinite(range) || range < 0 || now < drop->createdAt ||
            now - drop->createdAt >= (drop->lifetimeOverride ? drop->lifetimeOverride : lifetime_))
            return false;
        const double dx = static_cast<double>(x) - drop->x;
        const double dy = static_cast<double>(y) - drop->y;
        return dx * dx + dy * dy <= static_cast<double>(range) * range;
    }

    // Removes an item from the view (e.g. after an authoritative pickup committed elsewhere).
    bool Remove(uint32_t entityId) { return items_.erase(entityId) != 0; }

    template <class Slot, std::size_t N>
    int Pickup(uint32_t entityId, float x, float y, int32_t hp, float range,
               uint64_t now, Slot (&inventory)[N])
    {
        if (!InReach(entityId, x, y, hp, range, now)) return -1;
        const auto* drop = Find(entityId);
        for (std::size_t i = 0; i < N; ++i)
        {
            if (inventory[i].itemId != 0 || inventory[i].quantity != 0) continue;
            inventory[i].itemId = drop->itemId;
            inventory[i].quantity = 1;
            items_.erase(entityId);
            return static_cast<int>(i);
        }
        return -1;
    }

    std::vector<uint32_t> Expire(uint64_t now)
    {
        std::vector<uint32_t> expired;
        for (auto it = items_.begin(); it != items_.end(); )
        {
            if (now >= it->second.createdAt && now - it->second.createdAt >= (it->second.lifetimeOverride ? it->second.lifetimeOverride : lifetime_))
            {
                expired.push_back(it->first);
                it = items_.erase(it);
            }
            else ++it;
        }
        return expired;
    }

private:
    std::size_t capacity_;
    uint64_t lifetime_;
    uint64_t nextId_ = 1;
    std::unordered_map<uint32_t, GroundItem> items_;
};

template <class Slot, std::size_t N>
int FindOwned(uint32_t itemId, const Slot (&inventory)[N])
{
    if (itemId == 0) return -1;
    for (std::size_t i = 0; i < N; ++i)
        if (inventory[i].itemId == itemId && inventory[i].quantity > 0)
            return static_cast<int>(i);
    return -1;
}

template <class Slot, std::size_t N>
int Consume(uint32_t itemId, Slot (&inventory)[N])
{
    const int slot = FindOwned(itemId, inventory);
    if (slot < 0) return -1;
    if (--inventory[slot].quantity == 0) inventory[slot].itemId = 0;
    return slot;
}

// Return both changed inventory slots so callers can publish authoritative state.
struct EquipResult { int source = -1; int returned = -1; };

template <class Slot, std::size_t N, class Equipment, std::size_t M>
EquipResult Equip(uint32_t itemId, int equipmentSlot, Slot (&inventory)[N], Equipment (&equipment)[M])
{
    const int source = FindOwned(itemId, inventory);
    if (source < 0 || equipmentSlot < 0 || static_cast<std::size_t>(equipmentSlot) >= M)
        return {};
    const uint32_t oldItem = equipment[equipmentSlot].itemId;
    int returned = -1;
    if (oldItem != 0)
    {
        // Consuming a singleton frees its slot, even in a completely full bag.
        if (inventory[source].quantity == 1) returned = source;
        else
        {
            for (std::size_t i = 0; i < N; ++i)
                if (inventory[i].itemId == 0 && inventory[i].quantity == 0)
                { returned = static_cast<int>(i); break; }
            if (returned < 0) return {};
        }
    }
    Consume(itemId, inventory);
    if (returned >= 0)
    {
        inventory[returned].itemId = oldItem;
        inventory[returned].quantity = 1;
    }
    equipment[equipmentSlot].itemId = itemId;
    return {source, returned};
}
}
