#pragma once
// Area-of-interest (AOI) for multiplayer sync (owner: Claude lane). Portable, game-thread only.
//
// AoiGrid: uniform grid over the map; each entity is in exactly one cell.
// InterestManager: for each observer (player) keeps the set of entities it currently sees and, once per tick,
// produces Enter / Leave / Update lists:
//   enter  = visible now, not before   -> send a full snapshot (reliable)
//   leave  = visible before, not now   -> send an explicit leave (reliable)
//   update = visible before and now and marked dirty this tick -> latest state only (replaceable)
// Cost per tick is O(observers * entities in the 3x3 neighbourhood), independent of the total player count.
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mmo::core {

enum class EntityKind : uint8_t { Player = 1, Monster = 2, Item = 3 };

// 64-bit key: kind in the high byte, game id in the low 32 bits.
using EntityKey = uint64_t;
inline EntityKey MakeKey(EntityKind kind, uint32_t id) { return (uint64_t(kind) << 56) | id; }
inline EntityKind KindOf(EntityKey k) { return EntityKind(uint8_t(k >> 56)); }
inline uint32_t IdOf(EntityKey k) { return uint32_t(k & 0xffffffffu); }

class AoiGrid {
public:
    AoiGrid(float worldWidth, float worldHeight, float cellSize);

    // Inserts or moves. Non-finite coordinates are clamped to the map edge (never trusted blindly).
    void Upsert(EntityKey key, float x, float y);
    void Remove(EntityKey key);
    bool Contains(EntityKey key) const { return where_.count(key) != 0; }
    size_t Size() const { return where_.size(); }

    // Calls f(key) for every entity in the (2r+1)^2 cells around the cell containing `key`.
    void ForEachNear(EntityKey key, int radiusCells, const std::function<void(EntityKey)>& f) const;
    void ForEachNearPoint(float x, float y, int radiusCells, const std::function<void(EntityKey)>& f) const;

    float CellSize() const { return cell_; }

private:
    int CellIndex(float x, float y) const;
    int cols_, rows_;
    float cell_;
    std::vector<std::vector<EntityKey>> cells_;
    std::unordered_map<EntityKey, int> where_;  // key -> cell index
};

class InterestManager {
public:
    struct Delta {
        std::vector<EntityKey> enter, leave, update;
        bool Empty() const { return enter.empty() && leave.empty() && update.empty(); }
    };

    explicit InterestManager(int radiusCells = 1) : radius_(radiusCells) {}

    // Observers are entities already in the grid (players). A removed observer forgets its view.
    void AddObserver(EntityKey observer) { views_[observer]; }
    void RemoveObserver(EntityKey observer) { views_.erase(observer); }
    // The entity's visible state changed this tick (moved, hp, equipment...).
    void MarkDirty(EntityKey key) { dirty_.insert(key); }

    // Computes the per-observer deltas against the grid, calls emit for non-empty ones, then clears dirty.
    // Observers never see themselves.
    void Tick(const AoiGrid& grid, const std::function<void(EntityKey observer, const Delta&)>& emit);

    // Entities currently visible to an observer (as of the last Tick), sorted ascending.
    const std::vector<EntityKey>* ViewOf(EntityKey observer) const;
    size_t ObserverCount() const { return views_.size(); }

private:
    int radius_;
    std::unordered_map<EntityKey, std::vector<EntityKey>> views_;  // sorted
    std::unordered_set<EntityKey> dirty_;
    std::vector<EntityKey> scratch_;
};

} // namespace mmo::core
