#include "ReplicaState.h"
#include <cstdlib>
#include <iostream>
#include <limits>
#include <map>

using namespace mmo::world;

namespace {
int checks = 0;
void Check(bool condition, const char* message) {
    ++checks;
    if (!condition) { std::cerr << message << '\n'; std::exit(1); }
}

EntityState Monster(uint64_t id = 10, uint64_t generation = 1, uint64_t version = 1, int64_t hp = 100) {
    return {{id, generation}, version, hp, hp != 0, EntityKind::Monster, false};
}
EntityState Item(uint64_t id = 20, uint64_t version = 1, bool available = true) {
    return {{id, 1}, version, 0, false, EntityKind::Item, available};
}
bool Same(const RegionSnapshot& a, const RegionSnapshot& b) {
    return a.region == b.region && a.epoch == b.epoch && a.sequence == b.sequence && a.entities == b.entities;
}

void SnapshotValidationAndAtomicity() {
    const RegionKey region{1, 2, 3};
    ReplicaState replica;
    Check(replica.FindRegion(region) == nullptr && replica.FindEntity(region, 10) == nullptr, "Missing lookups must return null");
    RegionSnapshot initial{region, 1, 0, {Item(), Monster()}};
    Check(replica.ApplySnapshot(initial) == ApplyResult::Applied, "Sequence zero initial snapshot must apply");
    Check(replica.FindRegion(region)->entities[0].key.id == 10, "Snapshot must use canonical entity ordering");
    Check(replica.FindEntity(region, EntityKey{10, 1}) && !replica.FindEntity(region, EntityKey{10, 2}), "Entity generation lookup must be exact");
    RegionSnapshot reordered{region, 1, 0, {Monster(), Item()}};
    Check(replica.ApplySnapshot(reordered) == ApplyResult::Duplicate, "Equivalent reordered snapshot must be Duplicate");
    auto prior = *replica.FindRegion(region);
    auto invalid = initial;
    invalid.entities[0].available = false;
    Check(replica.ApplySnapshot(invalid) == ApplyResult::Invalid, "Conflicting same-sequence snapshot must be invalid");
    Check(Same(prior, *replica.FindRegion(region)), "Conflicting replay must be atomic");
    invalid = initial; invalid.sequence = 5; invalid.entities = {Monster(10, 1, 2), Monster(10, 2, 1)};
    Check(replica.ApplySnapshot(invalid) == ApplyResult::Invalid, "Duplicate stable IDs across generations must be rejected");
    Check(Same(prior, *replica.FindRegion(region)), "Duplicate-ID snapshot cannot partially replace state");
    invalid = initial; invalid.sequence = 5; invalid.entities = {Monster(11), Monster(12, 1, 1, -1)};
    Check(replica.ApplySnapshot(invalid) == ApplyResult::Invalid && !replica.FindEntity(region, 11), "Invalid trailing entity must reject entire snapshot");
    for (int field = 0; field < 7; ++field) {
        invalid = initial; invalid.sequence = 5;
        switch (field) {
        case 0: invalid.region.world = 0; break;
        case 1: invalid.region.map = 0; break;
        case 2: invalid.region.region = 0; break;
        case 3: invalid.epoch = 0; break;
        case 4: invalid.entities[0].key.id = 0; break;
        case 5: invalid.entities[0].key.generation = 0; break;
        case 6: invalid.entities[0].version = 0; break;
        }
        Check(replica.ApplySnapshot(invalid) == ApplyResult::Invalid, "Zero key/epoch/version must be invalid");
        Check(Same(prior, *replica.FindRegion(region)), "Malformed snapshot must not change valid region");
    }
    invalid = initial; invalid.sequence = 5; invalid.entities[0].kind = static_cast<EntityKind>(99);
    Check(replica.ApplySnapshot(invalid) == ApplyResult::Invalid, "Unknown entity kind must be invalid");
}

void OrderingAndResync() {
    const RegionKey region{1, 1, 1};
    ReplicaState replica;
    RegionEvent damage{region, 7, 11, Monster(10, 1, 2, 75)};
    Check(replica.ApplyEvent(damage) == ApplyResult::Gap, "Event without region snapshot needs resynchronization");
    Check(replica.ApplySnapshot({region, 7, 10, {Monster()}}) == ApplyResult::Applied, "Initial journal position must apply");
    auto future = damage; future.sequence = 12;
    Check(replica.ApplyEvent(future) == ApplyResult::Gap && replica.FindRegion(region)->sequence == 10,
          "Sequence gap cannot consume position or state");
    auto newerEpoch = damage; newerEpoch.epoch = 8;
    Check(replica.ApplyEvent(newerEpoch) == ApplyResult::Gap && replica.FindRegion(region)->epoch == 7,
          "New authority epoch requires full snapshot first");
    auto olderEpoch = damage; olderEpoch.epoch = 6;
    Check(replica.ApplyEvent(olderEpoch) == ApplyResult::Stale, "Old authority epoch is stale");
    Check(replica.ApplyEvent(damage) == ApplyResult::Applied, "Next event applies after rejected gap");
    Check(replica.FindEntity(region, 10)->hp == 75, "Damage must appear in replica");
    Check(replica.ApplyEvent(damage) == ApplyResult::Duplicate, "Exact current event replay is duplicate");
    auto conflict = damage; conflict.state.hp = 1;
    const auto prior = *replica.FindRegion(region);
    Check(replica.ApplyEvent(conflict) == ApplyResult::Invalid, "Same-sequence conflicting event is invalid");
    Check(Same(prior, *replica.FindRegion(region)), "Conflicting event must not corrupt state");
    auto previous = damage; previous.sequence = 9;
    Check(replica.ApplyEvent(previous) == ApplyResult::Stale, "Older event sequence is stale without a replay proof");
    Check(replica.ApplySnapshot({region, 6, 99, {Monster(10, 1, 9)}}) == ApplyResult::Stale, "Snapshot cannot roll back epoch even with newer position");
    Check(replica.ApplySnapshot({region, 7, 9, {Monster()}}) == ApplyResult::Stale, "Snapshot cannot roll back sequence");
    Check(replica.ApplySnapshot({region, 8, 0, {Monster(10, 1, 2, 75)}}) == ApplyResult::Stale,
          "Failover must not reset durable journal position");
    Check(replica.ApplySnapshot({region, 8, 11, {Monster(10, 1, 2, 75)}}) == ApplyResult::Applied,
          "Higher epoch can fence unchanged state at the same durable position");
    Check(replica.ApplyEvent(damage) == ApplyResult::Stale, "Previous authority cannot write after fencing");
    Check(replica.ApplySnapshot({region, 8, 12, {Monster(10, 1, 1, 100)}}) == ApplyResult::Invalid,
          "A later snapshot cannot regress entity version");
    Check(replica.ApplySnapshot({region, 8, 14, {Monster(10, 1, 5, 20)}}) == ApplyResult::Applied,
          "Full snapshot must repair a missing event range atomically");
    Check(replica.ApplyEvent({region, 8, 15, Monster(10, 1, 6, 0)}) == ApplyResult::Applied,
          "Stream must resume immediately after repaired position");
    Check(!replica.FindEntity(region, 10)->alive && replica.FindEntity(region, 10)->hp == 0,
          "Monster death must be mirrored");
    Check(replica.ApplySnapshot({region, 9, 15, {Monster(10, 1, 7, 1)}}) == ApplyResult::Invalid,
          "Equal durable position cannot silently introduce different entity state on failover");
}

void GenerationsAndWatermarks() {
    const RegionKey region{2, 3, 4};
    ReplicaState replica;
    Check(replica.ApplySnapshot({region, 1, 0, {Monster(10, 1, 9, 0)}}) == ApplyResult::Applied, "Dead monster snapshot must apply");
    Check(replica.ApplyEvent({region, 1, 1, Monster(10, 2, 1, 100)}) == ApplyResult::Applied,
          "Respawn advances generation and can reset per-generation version");
    const auto prior = *replica.FindRegion(region);
    Check(replica.ApplyEvent({region, 1, 2, Monster(10, 1, 100, 0)}) == ApplyResult::Invalid,
          "Late old-generation event cannot overwrite respawn");
    Check(replica.ApplyEvent({region, 1, 2, Monster(10, 2, 1, 100)}) == ApplyResult::Invalid,
          "New sequence requires strictly newer entity version");
    Check(replica.ApplyEvent({region, 1, 2, Monster(10, 2, 1, 5)}) == ApplyResult::Invalid,
          "Same version cannot introduce new entity contents");
    Check(Same(prior, *replica.FindRegion(region)), "Invalid generation/version cannot consume journal position");
    Check(replica.ApplyEvent({region, 1, 2, Monster(10, 2, 2, 90)}) == ApplyResult::Applied,
          "Valid event can fill position after invalid entity update");
    Check(replica.ApplySnapshot({region, 2, 3, {}}) == ApplyResult::Applied, "Full snapshot can omit removed entity");
    Check(!replica.FindEntity(region, 10), "Removed entity must disappear from visible state");
    Check(replica.ApplyEvent({region, 2, 4, Monster(10, 1, 999)}) == ApplyResult::Invalid,
          "Watermark survives removal and epoch change");
    Check(replica.ApplySnapshot({region, 2, 4, {Monster(10, 2, 2, 90)}}) == ApplyResult::Invalid,
          "Removed ID cannot reappear from equal version snapshot");
    Check(replica.ApplyEvent({region, 2, 4, Monster(10, 3, 1)}) == ApplyResult::Applied,
          "New respawn generation can restore removed entity");
    Check(replica.ApplySnapshot({region, 3, 5, {Monster(10, 2, 100)}}) == ApplyResult::Invalid,
          "Higher epoch cannot reset entity generation watermark");
    auto changedKind = Monster(10, 4, 1);
    changedKind.kind = EntityKind::Item;
    Check(replica.ApplyEvent({region, 2, 5, changedKind}) == ApplyResult::Invalid,
          "Stable entity ID cannot change monster/item kind even on a newer generation");
    Check(replica.ApplySnapshot({region, 3, 5, {changedKind}}) == ApplyResult::Invalid,
          "A full resync cannot change the kind attached to a stable ID");
    Check(replica.FindRegion(region)->sequence == 4 && replica.FindEntity(region, 10)->kind == EntityKind::Monster,
          "Rejected kind changes must leave the region intact");
    Check(replica.ApplySnapshot({region, 2, 5, {}}) == ApplyResult::Applied,
          "Removing a kind-protected entity still applies");
    Check(replica.ApplyEvent({region, 2, 6, changedKind}) == ApplyResult::Invalid,
          "Kind watermark must survive removal as well as respawn");
}

void LifecycleTombstones() {
    const RegionKey region{3, 4, 5};
    const RegionSnapshot initial{region, 1, 10, {Monster(10, 1, 1, 0), Item(20, 1, false)}};
    ReplicaState replica;
    Check(replica.ApplySnapshot(initial) == ApplyResult::Applied, "Initial dead/picked-up lifecycle snapshot must apply");
    const auto prior = *replica.FindRegion(region);
    Check(replica.ApplyEvent({region, 1, 11, Monster(10, 1, 2, 100)}) == ApplyResult::Invalid,
          "Higher version cannot respawn a monster within its old generation");
    Check(replica.ApplyEvent({region, 1, 11, Item(20, 2, true)}) == ApplyResult::Invalid,
          "Higher version cannot restore a picked-up item within its old generation");
    Check(Same(prior, *replica.FindRegion(region)), "Invalid lifecycle events must not consume journal position");
    Check(replica.ApplySnapshot({region, 1, 11, {Monster(10, 1, 2, 100), Item(20, 1, false)}}) == ApplyResult::Invalid,
          "Same-generation monster resurrection snapshot must be rejected");
    Check(replica.ApplySnapshot({region, 2, 11, {Monster(10, 1, 2, 0), Item(20, 2, true)}}) == ApplyResult::Invalid,
          "Failover snapshot cannot restore a picked-up item under a higher version");
    Check(Same(prior, *replica.FindRegion(region)), "Invalid lifecycle snapshot must not partially update another entity or epoch");
    Check(replica.ApplyEvent({region, 1, 11, Monster(10, 2, 1, 100)}) == ApplyResult::Applied,
          "New-generation monster respawn can fill the rejected event's journal position");
    auto replacementItem = Item(20, 1, true);
    replacementItem.key.generation = 2;
    Check(replica.ApplyEvent({region, 1, 12, replacementItem}) == ApplyResult::Applied,
          "New item generation may become available again");
    Check(replica.FindEntity(region, 10)->alive && replica.FindEntity(region, 20)->available,
          "Accepted new generations must expose restored lifecycle states");

    ReplicaState fullResync;
    Check(fullResync.ApplySnapshot(initial) == ApplyResult::Applied, "Resync lifecycle fixture must apply");
    Check(fullResync.ApplySnapshot({region, 2, 11, {Monster(10, 2, 1, 100), replacementItem}}) == ApplyResult::Applied,
          "Full resync can restore lifecycle states by increasing generations");
    Check(fullResync.FindEntity(region, 10)->key.generation == 2 && fullResync.FindEntity(region, 20)->key.generation == 2,
          "Full resync must publish both new generations atomically");

    ReplicaState removed;
    Check(removed.ApplySnapshot(initial) == ApplyResult::Applied &&
          removed.ApplySnapshot({region, 2, 11, {}}) == ApplyResult::Applied,
          "Lifecycle tombstones can be omitted by a newer full snapshot");
    Check(removed.ApplyEvent({region, 2, 12, Monster(10, 1, 999, 100)}) == ApplyResult::Invalid,
          "Removed monster's lifecycle watermark must still forbid same-generation resurrection");
    Check(removed.ApplySnapshot({region, 3, 12, {Item(20, 999, true)}}) == ApplyResult::Invalid,
          "Removed item's lifecycle watermark must still forbid same-generation availability");
    Check(removed.FindRegion(region)->epoch == 2 && removed.FindRegion(region)->sequence == 11 &&
          !removed.FindEntity(region, 10) && !removed.FindEntity(region, 20),
          "Rejected resurrection of omitted IDs must leave state, epoch and sequence intact");
    Check(removed.ApplySnapshot({region, 3, 12, {Monster(10, 2, 1, 100), replacementItem}}) == ApplyResult::Applied,
          "Increasing generations allows a full resync to restore previously omitted lifecycle states");
}

void ItemsAndRegionIsolation() {
    const RegionKey first{1, 1, 1}, second{1, 1, 2}, otherMap{1, 2, 1};
    ReplicaState left, right;
    RegionSnapshot drop{first, 1, 0, {Item()}};
    Check(left.ApplySnapshot(drop) == ApplyResult::Applied && right.ApplySnapshot(drop) == ApplyResult::Applied,
          "Two replicas must accept the same initial item state");
    RegionEvent pickup{first, 1, 1, Item(20, 2, false)};
    Check(left.ApplyEvent(pickup) == ApplyResult::Applied && right.ApplyEvent(pickup) == ApplyResult::Applied,
          "Item pickup must mirror through ordered event");
    Check(!left.FindEntity(first, 20)->available && *left.FindEntity(first, 20) == *right.FindEntity(first, 20),
          "Both replicas must expose identical unavailable item");
    Check(left.ApplyEvent(pickup) == ApplyResult::Duplicate, "Item pickup replay must be idempotent");
    auto forged = pickup; forged.state.available = true;
    Check(left.ApplyEvent(forged) == ApplyResult::Invalid && !left.FindEntity(first, 20)->available,
          "Conflicting replay cannot recreate a picked-up item");
    Check(left.ApplySnapshot({second, 1, 0, {Item(21)}}) == ApplyResult::Applied &&
          left.ApplySnapshot({otherMap, 1, 0, {Item(22)}}) == ApplyResult::Applied,
          "Distinct globally allocated IDs can occupy separate regions and maps");
    Check(left.FindEntity(second, 21)->available && left.FindEntity(otherMap, 22)->available,
          "Pickup cannot affect distinct globally identified items in another region/map");
    auto malformed = pickup; malformed.sequence = 2; malformed.state.hp = -1;
    Check(left.ApplyEvent(malformed) == ApplyResult::Invalid && left.FindRegion(first)->sequence == 1,
          "Malformed event cannot advance journal");
    std::map<RegionKey, int> regions{{second, 2}, {first, 1}, {otherMap, 3}};
    std::map<EntityKey, int> entities{{{20, 2}, 2}, {{20, 1}, 1}};
    Check(regions.begin()->first == first && entities.begin()->first == EntityKey{20, 1}, "Keys need lexicographic ordering");
    ReplicaState terminal;
    const auto maximum = std::numeric_limits<uint64_t>::max();
    Check(terminal.ApplySnapshot({first, 1, maximum, {Item()}}) == ApplyResult::Applied,
          "Maximum journal position can be represented");
    Check(terminal.ApplyEvent({first, 1, 1, Item(20, 2, false)}) == ApplyResult::Stale,
          "Journal exhaustion cannot wrap around");
}
} // namespace

int main() {
    SnapshotValidationAndAtomicity();
    OrderingAndResync();
    GenerationsAndWatermarks();
    LifecycleTombstones();
    ItemsAndRegionIsolation();
    std::cout << "World replica consistency tests passed: " << checks << " checks\n";
}
