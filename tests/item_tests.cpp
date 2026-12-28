#include "ItemRules.h"
#include <cstdlib>
#include <iostream>
#include <limits>

struct Slot { uint32_t itemId = 0; uint32_t quantity = 0; };
struct Equipment { uint32_t itemId = 0; };

void Check(bool condition, const char* message)
{
    if (!condition) { std::cerr << message << '\n'; std::exit(1); }
}

int main()
{
    ItemRules::GroundItems drops(2, 30000);
    Slot bag[2];
    const auto first = drops.Spawn(101, 5, 5, 100);
    const auto second = drops.Spawn(202, 5, 5, 100);
    Check(first && second && first != second, "All kill paths must share unique entity IDs");
    Check(drops.Spawn(303, 5, 5, 100) == 0, "Ground item cap must hold");
    Check(drops.Pickup(101, 5, 5, 100, 2, 100, bag) == -1, "Item definition IDs cannot mint a drop");
    Check(drops.Pickup(first, 8, 5, 100, 2, 100, bag) == -1, "Remote pickup denied");
    Check(drops.Pickup(first, 5, 5, 0, 2, 100, bag) == -1, "Dead pickup denied");
    Check(drops.Pickup(first, std::numeric_limits<float>::quiet_NaN(), 5, 100, 2, 100, bag) == -1,
          "NaN must not bypass pickup distance");
    Check(drops.Pickup(first, 5, 5, 100, 2, 99, bag) == -1, "Clock reversal denied");
    Check(drops.Pickup(first, 7, 5, 100, 2, 100, bag) == 0 && bag[0].itemId == 101,
          "Pickup at range boundary grants server definition ID");
    Check(drops.Pickup(first, 5, 5, 100, 2, 100, bag) == -1, "A drop can be consumed only once");
    bag[1] = {999, 1};
    Check(drops.Pickup(second, 5, 5, 100, 2, 100, bag) == -1 && drops.Find(second),
          "Full bags preserve ground item");
    bag[1] = {};
    Check(drops.Pickup(second, 5, 5, 100, 2, 30100, bag) == -1, "Expired pickup denied before cleanup");
    const auto expired = drops.Expire(30100);
    Check(expired.size() == 1 && expired[0] == second && !drops.Find(second), "Expiry removes authoritative entity");
    const auto third = drops.Spawn(303, 5, 5, 30100);
    Check(third > second, "Expired IDs must not be reused");
    Check(drops.Spawn(0, 5, 5, 30100) == 0, "Zero item definition denied");
    Check(drops.Spawn(101, std::numeric_limits<float>::infinity(), 5, 30100) == 0,
          "Nonfinite drop coordinates denied");

    Equipment equipment[2];
    equipment[0].itemId = 909;
    bag[0] = {101, 1}; bag[1] = {202, 1};
    auto result = ItemRules::Equip(777, 0, bag, equipment);
    Check(result.source == -1 && equipment[0].itemId == 909 && bag[0].itemId == 101,
          "Unowned equipment cannot be created");
    Check(ItemRules::Equip(101, -1, bag, equipment).source == -1,
          "Invalid equipment slot denied");
    result = ItemRules::Equip(101, 0, bag, equipment);
    Check(result.source == 0 && result.returned == 0 && bag[0].itemId == 909 &&
          bag[0].quantity == 1 && equipment[0].itemId == 101, "Singleton swaps preserve old gear in full bag");
    bag[0] = {202, 2};
    result = ItemRules::Equip(202, 0, bag, equipment);
    Check(result.source == -1 && bag[0].quantity == 2 && equipment[0].itemId == 101,
          "Stack equip with full bag cannot destroy old gear");
    bag[1] = {};
    result = ItemRules::Equip(202, 0, bag, equipment);
    Check(result.source == 0 && result.returned == 1 && bag[0].quantity == 1 &&
          bag[1].itemId == 101 && equipment[0].itemId == 202, "Stack equip consumes one and returns old gear");
    Check(ItemRules::Consume(202, bag) == 0 && bag[0].itemId == 0 && bag[0].quantity == 0,
          "Consuming last item clears slot");
    Check(ItemRules::Consume(202, bag) == -1 && bag[0].quantity == 0, "Repeated consume cannot underflow");
    bag[0] = {202, 0};
    Check(ItemRules::Consume(202, bag) == -1, "Zero-count items are not owned");
    uint64_t restoredLifetime = 0;
    Check(ItemRules::RestoreLifetime(30000, 4600000, 1001000, 30000, restoredLifetime) && restoredLifetime == 3629000,
          "Restored old reservation must retain a public pickup interval after a shorter configuration");
    ItemRules::GroundItems restoredItems(4, 30000);
    const auto reserved = restoredItems.Spawn(12, 1, 1, 700, restoredLifetime);
    const auto freshItem = restoredItems.Spawn(12, 1, 1, 700);
    const auto freshExpired = restoredItems.Expire(30700);
    Check(freshExpired.size() == 1 && freshExpired[0] == freshItem && restoredItems.Find(reserved),
          "Restored lifetime override must not extend new items");
    Check(restoredItems.InReach(reserved, 1, 1, 1, 1, 3629699) &&
          !restoredItems.InReach(reserved, 1, 1, 1, 1, 3629700), "Restored expiry boundary is exclusive");
    Check(restoredItems.Expire(3629700).size() == 1, "Restored expiry must use the same override as reach");
    Check(!ItemRules::RestoreLifetime(30000, -1, 1, 30000, restoredLifetime) &&
          !ItemRules::RestoreLifetime(30000, 1, 0, 30000, restoredLifetime), "Invalid durable clock metadata must refuse restore");
    Check(ItemRules::RestoreLifetime(60000, 0, 0, 30000, restoredLifetime) && restoredLifetime == 60000 &&
          ItemRules::RestoreLifetime(60000, 10, 11, 30000, restoredLifetime) && restoredLifetime == 60000,
          "Public legacy and elapsed reservations retain configured lifetime");
    Check(ItemRules::RestoreLifetime(30000, INT64_MAX, 1, 30000, restoredLifetime) &&
          restoredLifetime == uint64_t(INT64_MAX) - 1 + 30000,
          "Remaining reservation arithmetic is unsigned and exact");
    Check(!ItemRules::RestoreLifetime(30000, INT64_MAX, 1, UINT64_MAX, restoredLifetime),
          "Restore lifetime addition overflow must refuse restore");
    ItemRules::GroundItems clockGuard(4, 60000);
    const auto overrideItem = clockGuard.Spawn(12, 1, 1, 100, 100000);
    const auto ordinaryItem = clockGuard.Spawn(12, 1, 1, 100);
    clockGuard.SetLifetime(30000);
    Check(clockGuard.InReach(overrideItem, 1, 1, 1, 1, 30100) &&
          !clockGuard.InReach(ordinaryItem, 1, 1, 1, 1, 30100), "Only restored lifetime ignores later global changes");
    Check(!clockGuard.InReach(overrideItem, 1, 1, 1, 1, 99), "Monotonic rollback still rejects reach");
    const auto nearOverflow = clockGuard.Spawn(12, 1, 1, UINT64_MAX - 100, 100000);
    Check(clockGuard.InReach(nearOverflow, 1, 1, 1, 1, UINT64_MAX), "Override expiry must subtract rather than add timestamp");
    std::cout << "Item integrity tests passed\n";
}
