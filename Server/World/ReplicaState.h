#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

namespace mmo::world {

struct RegionKey {
    uint64_t world = 0;
    uint64_t map = 0;
    uint64_t region = 0;
    friend bool operator==(const RegionKey& a, const RegionKey& b) {
        return std::tie(a.world, a.map, a.region) == std::tie(b.world, b.map, b.region);
    }
    friend bool operator!=(const RegionKey& a, const RegionKey& b) { return !(a == b); }
    friend bool operator<(const RegionKey& a, const RegionKey& b) {
        return std::tie(a.world, a.map, a.region) < std::tie(b.world, b.map, b.region);
    }
};

struct EntityKey {
    uint64_t id = 0;
    uint64_t generation = 0;
    friend bool operator==(const EntityKey& a, const EntityKey& b) {
        return std::tie(a.id, a.generation) == std::tie(b.id, b.generation);
    }
    friend bool operator!=(const EntityKey& a, const EntityKey& b) { return !(a == b); }
    friend bool operator<(const EntityKey& a, const EntityKey& b) {
        return std::tie(a.id, a.generation) < std::tie(b.id, b.generation);
    }
};

enum class EntityKind { Monster, Item };

struct EntityState {
    using Kind = EntityKind;
    EntityKey key;
    uint64_t version = 0;
    int64_t hp = 0;
    bool alive = false;
    EntityKind kind = EntityKind::Monster;
    bool available = false;
    friend bool operator==(const EntityState& a, const EntityState& b) {
        return a.key == b.key && a.version == b.version && a.hp == b.hp &&
               a.alive == b.alive && a.kind == b.kind && a.available == b.available;
    }
    friend bool operator!=(const EntityState& a, const EntityState& b) { return !(a == b); }
};

struct RegionSnapshot {
    RegionKey region;
    uint64_t epoch = 0;
    uint64_t sequence = 0;
    std::vector<EntityState> entities;
};

struct RegionEvent {
    RegionKey region;
    uint64_t epoch = 0;
    uint64_t sequence = 0;
    EntityState state;
};

enum class ApplyResult { Applied, Duplicate, Stale, Gap, Invalid };

// In-memory replica ordering and full-resynchronization foundation only. This
// class provides no authority election, durable commit, network or HA protocol.
// IDs are allocated globally by authority/DAL and remain stable across maps
// and migration. This per-region cache neither allocates IDs nor enforces
// cross-region ownership; the coordinator must enforce one owner and handoff.
// Access must be serialized by the owner. Lookup pointers remain valid only
// until the next successful mutation of the corresponding region.
class ReplicaState {
public:
    using Result = ApplyResult;

    const RegionSnapshot* FindRegion(const RegionKey& region) const {
        const auto found = regions_.find(region);
        return found == regions_.end() ? nullptr : &found->second.snapshot;
    }

    const EntityState* FindEntity(const RegionKey& region, uint64_t id) const {
        const auto* snapshot = FindRegion(region);
        if (!snapshot) return nullptr;
        const auto found = std::lower_bound(snapshot->entities.begin(), snapshot->entities.end(), id,
            [](const EntityState& state, uint64_t wanted) { return state.key.id < wanted; });
        return found != snapshot->entities.end() && found->key.id == id ? &*found : nullptr;
    }

    const EntityState* FindEntity(const RegionKey& region, const EntityKey& entity) const {
        const auto* found = FindEntity(region, entity.id);
        return found && found->key == entity ? found : nullptr;
    }

    ApplyResult ApplySnapshot(const RegionSnapshot& incoming) {
        if (!ValidRegion(incoming.region) || incoming.epoch == 0) return ApplyResult::Invalid;
        RegionSnapshot canonical = incoming;
        std::sort(canonical.entities.begin(), canonical.entities.end(),
            [](const EntityState& a, const EntityState& b) { return a.key.id < b.key.id; });
        uint64_t lastId = 0;
        for (const auto& entity : canonical.entities) {
            if (!ValidEntity(entity) || entity.key.id == lastId) return ApplyResult::Invalid;
            lastId = entity.key.id;
        }

        const auto old = regions_.find(incoming.region);
        if (old != regions_.end()) {
            const auto& current = old->second.snapshot;
            if (incoming.epoch < current.epoch) return ApplyResult::Stale;
            // Sequence is the durable journal position and never resets when
            // authority epoch changes. Equal position cannot describe new state.
            if (incoming.sequence < current.sequence) return ApplyResult::Stale;
            if (incoming.sequence == current.sequence) {
                if (canonical.entities != current.entities) return ApplyResult::Invalid;
                if (incoming.epoch == current.epoch) return ApplyResult::Duplicate;
            }
            for (const auto& entity : canonical.entities) {
                const auto known = old->second.watermarks.find(entity.key.id);
                if (known != old->second.watermarks.end()) {
                    if (!SnapshotAdvances(known->second, entity)) return ApplyResult::Invalid;
                    if (!FindEntity(incoming.region, entity.key.id) && entity == known->second)
                        return ApplyResult::Invalid;  // removed IDs require a genuinely newer state
                }
            }
        }

        // Build the entire candidate before publishing any part of it. Retain
        // watermarks for omitted IDs so a later snapshot/event cannot resurrect
        // an older generation after a full replacement removed its visible state.
        StoredRegion candidate;
        if (old != regions_.end()) candidate.watermarks = old->second.watermarks;
        for (const auto& entity : canonical.entities) candidate.watermarks[entity.key.id] = entity;
        candidate.snapshot = std::move(canonical);
        // Epoch fences authority; sequence remains the region's durable journal
        // position across epochs. Entity generation/version watermarks also survive.
        regions_.insert_or_assign(incoming.region, std::move(candidate));
        return ApplyResult::Applied;
    }

    ApplyResult ApplyEvent(const RegionEvent& incoming) {
        if (!ValidRegion(incoming.region) || incoming.epoch == 0 || incoming.sequence == 0 ||
            !ValidEntity(incoming.state)) return ApplyResult::Invalid;
        const auto old = regions_.find(incoming.region);
        if (old == regions_.end()) return ApplyResult::Gap;
        const auto& current = old->second.snapshot;
        if (incoming.epoch < current.epoch) return ApplyResult::Stale;
        if (incoming.epoch > current.epoch) return ApplyResult::Gap;
        if (incoming.sequence < current.sequence) return ApplyResult::Stale;
        if (incoming.sequence == current.sequence) {
            // A full snapshot does not identify which single event produced its
            // boundary sequence. Only a recorded exact event can prove replay.
            if (!old->second.lastEvent) return ApplyResult::Invalid;
            return SameEvent(*old->second.lastEvent, incoming) ? ApplyResult::Duplicate : ApplyResult::Invalid;
        }
        // Subtraction avoids overflow when the current sequence is UINT64_MAX.
        if (incoming.sequence - current.sequence != 1) return ApplyResult::Gap;
        const auto known = old->second.watermarks.find(incoming.state.key.id);
        if (known != old->second.watermarks.end() && !EventAdvances(known->second, incoming.state))
            return ApplyResult::Invalid;

        StoredRegion candidate = old->second;
        auto& entities = candidate.snapshot.entities;
        auto found = std::lower_bound(entities.begin(), entities.end(), incoming.state.key.id,
            [](const EntityState& state, uint64_t id) { return state.key.id < id; });
        if (found != entities.end() && found->key.id == incoming.state.key.id) *found = incoming.state;
        else entities.insert(found, incoming.state);
        candidate.snapshot.sequence = incoming.sequence;
        candidate.watermarks[incoming.state.key.id] = incoming.state;
        candidate.lastEvent = incoming;
        old->second = std::move(candidate);
        return ApplyResult::Applied;
    }

private:
    struct StoredRegion {
        RegionSnapshot snapshot;
        std::map<uint64_t, EntityState> watermarks;
        std::optional<RegionEvent> lastEvent;
    };
    std::map<RegionKey, StoredRegion> regions_;

    static bool ValidRegion(const RegionKey& key) {
        return key.world != 0 && key.map != 0 && key.region != 0;
    }
    static bool ValidEntity(const EntityState& entity) {
        return entity.key.id != 0 && entity.key.generation != 0 && entity.version != 0 && entity.hp >= 0 &&
               (entity.kind == EntityKind::Monster || entity.kind == EntityKind::Item);
    }
    // Defensive checks against authority/schema bugs; these do not replace
    // transactional lifecycle validation in the authoritative DAL.
    static bool LifecycleCompatible(const EntityState& previous, const EntityState& next) {
        if (next.kind != previous.kind) return false;
        if (next.key.generation != previous.key.generation) return true;
        if (next.kind == EntityKind::Monster && !previous.alive && next.alive) return false;
        if (next.kind == EntityKind::Item && !previous.available && next.available) return false;
        return true;
    }
    static bool SnapshotAdvances(const EntityState& previous, const EntityState& next) {
        if (!LifecycleCompatible(previous, next)) return false;
        if (next.key.generation != previous.key.generation) return next.key.generation > previous.key.generation;
        if (next.version != previous.version) return next.version > previous.version;
        return next == previous;
    }
    static bool EventAdvances(const EntityState& previous, const EntityState& next) {
        if (!LifecycleCompatible(previous, next)) return false;
        return next.key.generation > previous.key.generation ||
               (next.key.generation == previous.key.generation && next.version > previous.version);
    }
    static bool SameEvent(const RegionEvent& a, const RegionEvent& b) {
        return a.region == b.region && a.epoch == b.epoch && a.sequence == b.sequence && a.state == b.state;
    }
};

} // namespace mmo::world
