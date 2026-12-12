#pragma once
// Area-of-interest (AOI) for multiplayer sync (owner: Claude lane). Portable, game-thread only.
//
// AoiGrid: uniform grid over the map; each entity is in exactly one cell.
// InterestManager: for each observer (player) keeps the set of entities it currently sees and, once per tick,
// produces Enter / Leave / Update lists:
//   enter  = visible now, not before   -> send a full snapshot (reliable)
//   leave  = visible before, not now   -> send an explicit leave (reliable)
//   update = visible before and now and marked dirty this tick -> latest state only (replaceable)
// Cost per tick is O(observers * entities in the 3x3 neighbourhood), independent of the total player count; an
// observer whose neighbourhood cells did not change since its last rebuild only scans its old view for dirty
// entities, and a tick with no grid change and nothing dirty does no per-observer work.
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
    // Cell index of a point (same clamping as Upsert); ForEachNearPoint results depend only on this cell.
    int CellOf(float x, float y) const { return CellIndex(x, y); }
    size_t CellCount() const { return cells_.size(); }
    // Cell index of an entity in the grid, or -1 if it is not in the grid. ForEachNear(key) depends only on it.
    int CellOfKey(EntityKey key) const { auto it = where_.find(key); return it == where_.end() ? -1 : it->second; }

    // Change tracking for InterestManager: every insert / cell change / remove stamps the touched cells with a new
    // grid version. An observer whose (2r+1)^2 neighbourhood has no cell newer than its last view cannot have a
    // different view (moves inside a cell do not change membership, so they do not bump anything).
    uint64_t Version() const { return version_; }
    // Max version over the cells around `key` (UINT64_MAX if the key is not in the grid).
    uint64_t NeighbourhoodVersion(EntityKey key, int radiusCells) const;

private:
    int CellIndex(float x, float y) const;
    int cols_, rows_;
    float cell_;
    std::vector<std::vector<EntityKey>> cells_;
    std::unordered_map<EntityKey, int> where_;  // key -> cell index
    std::vector<uint64_t> cellVersion_;
    uint64_t version_ = 1;
    void Touch(int idx) { cellVersion_[size_t(idx)] = ++version_; }
};

class InterestManager {
public:
    struct Delta {
        std::vector<EntityKey> enter, leave, update;
        bool Empty() const { return enter.empty() && leave.empty() && update.empty(); }
    };

    explicit InterestManager(int radiusCells = 1) : radius_(radiusCells) {}

    // Observers are entities already in the grid (players). A removed observer forgets its view.
    void AddObserver(EntityKey observer) { views_[observer].seen = 0; }
    void RemoveObserver(EntityKey observer) { views_.erase(observer); }
    // The entity's visible state changed this tick (moved, hp, equipment...).
    void MarkDirty(EntityKey key) { dirty_.insert(key); }

    // Computes the per-observer deltas against the grid, calls emit for non-empty ones, then clears dirty.
    // Observers never see themselves.
    void Tick(const AoiGrid& grid, const std::function<void(EntityKey observer, const Delta&)>& emit);
    // Same, but Delta::update is computed only for observers where wantsUpdates(observer) is true; for the others it
    // is always empty (an observer whose only delta would be updates is then not emitted at all). Enter/leave and the
    // stored views are identical to Tick(grid, emit). Used when some observers get positions another way (Motion v1).
    void Tick(const AoiGrid& grid, const std::function<void(EntityKey observer, const Delta&)>& emit,
              const std::function<bool(EntityKey observer)>& wantsUpdates);

    // Entities currently visible to an observer (as of the last Tick), sorted ascending.
    const std::vector<EntityKey>* ViewOf(EntityKey observer) const;
    size_t ObserverCount() const { return views_.size(); }

    // Optional visibility filter (GM /hide). While active, a rebuilt view keeps a neighbour k only if
    // visible(observer, k). Inactive (the default): no call is made and views are exactly as without a filter.
    // Changing the filter's answers requires InvalidateViews() so every view is rebuilt at the next Tick (the
    // unchanged-neighbourhood fast path would otherwise keep a stale membership).
    void SetVisibilityFilter(std::function<bool(EntityKey observer, EntityKey subject)> visible) { visible_ = std::move(visible); }
    void SetVisibilityFilterActive(bool on) { filterActive_ = on && static_cast<bool>(visible_); }
    bool VisibilityFilterActive() const { return filterActive_; }
    void InvalidateViews() { for (auto& kv : views_) kv.second.seen = 0; }

private:
    int radius_;
    std::function<bool(EntityKey, EntityKey)> visible_;
    bool filterActive_ = false;
    struct View { std::vector<EntityKey> keys; uint64_t seen = 0; };  // keys sorted; seen = grid version of last rebuild
    std::unordered_map<EntityKey, View> views_;
    uint64_t lastGridVersion_ = 0;
    const AoiGrid* lastGrid_ = nullptr;
    std::unordered_set<EntityKey> dirty_;
    std::vector<EntityKey> scratch_;
    // Per-Tick cache of the sorted neighbourhood of a cell (observer included): observers sharing a cell share one
    // gather + sort. cellStamp_[cell] == tickStamp_ marks cellNear_[cell] valid for the current Tick.
    std::vector<uint64_t> cellStamp_;
    std::vector<std::vector<EntityKey>> cellNear_;
    uint64_t tickStamp_ = 0;
    std::vector<EntityKey> dirtySorted_;  // per-Tick sorted copy of dirty_ (merge instead of hash lookups)
};

} // namespace mmo::core
