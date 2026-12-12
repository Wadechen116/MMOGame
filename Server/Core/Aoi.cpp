#include "Aoi.h"

#include <algorithm>
#include <cmath>

namespace mmo::core {

AoiGrid::AoiGrid(float worldWidth, float worldHeight, float cellSize)
    : cell_(cellSize > 0.0f ? cellSize : 1.0f)
{
    cols_ = std::max(1, int(std::ceil(std::max(worldWidth, 1.0f) / cell_)));
    rows_ = std::max(1, int(std::ceil(std::max(worldHeight, 1.0f) / cell_)));
    cells_.resize(size_t(cols_) * size_t(rows_));
    cellVersion_.assign(cells_.size(), 0);
}

uint64_t AoiGrid::NeighbourhoodVersion(EntityKey key, int radiusCells) const
{
    auto it = where_.find(key);
    if (it == where_.end()) return UINT64_MAX;  // not in the grid: always rebuild (the view must empty)
    const int cx = it->second % cols_, cy = it->second / cols_;
    uint64_t v = 0;
    for (int y = std::max(0, cy - radiusCells); y <= std::min(rows_ - 1, cy + radiusCells); ++y)
        for (int x = std::max(0, cx - radiusCells); x <= std::min(cols_ - 1, cx + radiusCells); ++x)
            v = std::max(v, cellVersion_[size_t(y * cols_ + x)]);
    return v;
}

int AoiGrid::CellIndex(float x, float y) const
{
    auto clampCell = [](float v, float cell, int n) {
        if (!std::isfinite(v)) return 0;
        int c = int(std::floor(v / cell));
        return std::min(std::max(c, 0), n - 1);
    };
    return clampCell(y, cell_, rows_) * cols_ + clampCell(x, cell_, cols_);
}

void AoiGrid::Upsert(EntityKey key, float x, float y)
{
    const int idx = CellIndex(x, y);
    auto it = where_.find(key);
    if (it != where_.end()) {
        if (it->second == idx) return;
        auto& old = cells_[size_t(it->second)];
        old.erase(std::find(old.begin(), old.end(), key));
        Touch(it->second);
        it->second = idx;
    } else {
        where_.emplace(key, idx);
    }
    cells_[size_t(idx)].push_back(key);
    Touch(idx);
}

void AoiGrid::Remove(EntityKey key)
{
    auto it = where_.find(key);
    if (it == where_.end()) return;
    auto& cell = cells_[size_t(it->second)];
    cell.erase(std::find(cell.begin(), cell.end(), key));
    Touch(it->second);
    where_.erase(it);
}

void AoiGrid::ForEachNear(EntityKey key, int radiusCells, const std::function<void(EntityKey)>& f) const
{
    auto it = where_.find(key);
    if (it == where_.end()) return;
    const int cx = it->second % cols_, cy = it->second / cols_;
    for (int y = std::max(0, cy - radiusCells); y <= std::min(rows_ - 1, cy + radiusCells); ++y)
        for (int x = std::max(0, cx - radiusCells); x <= std::min(cols_ - 1, cx + radiusCells); ++x)
            for (EntityKey k : cells_[size_t(y * cols_ + x)]) f(k);
}

void AoiGrid::ForEachNearPoint(float px, float py, int radiusCells, const std::function<void(EntityKey)>& f) const
{
    const int idx = CellIndex(px, py);
    const int cx = idx % cols_, cy = idx / cols_;
    for (int y = std::max(0, cy - radiusCells); y <= std::min(rows_ - 1, cy + radiusCells); ++y)
        for (int x = std::max(0, cx - radiusCells); x <= std::min(cols_ - 1, cx + radiusCells); ++x)
            for (EntityKey k : cells_[size_t(y * cols_ + x)]) f(k);
}

void InterestManager::Tick(const AoiGrid& grid, const std::function<void(EntityKey, const Delta&)>& emit)
{
    Tick(grid, emit, nullptr);
}

void InterestManager::Tick(const AoiGrid& grid, const std::function<void(EntityKey, const Delta&)>& emit,
                           const std::function<bool(EntityKey)>& wantsUpdates)
{
    // A different grid object (or one rebuilt with a fresh version counter) invalidates every cached view.
    if (&grid != lastGrid_ || grid.Version() < lastGridVersion_) {
        for (auto& kv : views_) kv.second.seen = 0;
        lastGrid_ = &grid;
    }
    const bool gridChanged = grid.Version() != lastGridVersion_;
    lastGridVersion_ = grid.Version();
    if (cellStamp_.size() != grid.CellCount()) {
        cellStamp_.assign(grid.CellCount(), 0);
        cellNear_.assign(grid.CellCount(), {});
    }
    ++tickStamp_;  // invalidates every cached cell neighbourhood of an earlier Tick
    // Dirty membership by sorted merge (views are sorted): O(view + dirty) per observer, no hashing per entry.
    dirtySorted_.assign(dirty_.begin(), dirty_.end());
    std::sort(dirtySorted_.begin(), dirtySorted_.end());
    const EntityKey* const dBegin = dirtySorted_.data();
    const EntityKey* const dEnd = dBegin + dirtySorted_.size();
    // Sorted-vector merge instead of hash sets: one pass over prev and now per observer.
    Delta d;
    for (auto& kv : views_) {
        const EntityKey observer = kv.first;
        View& view = kv.second;
        std::vector<EntityKey>& prev = view.keys;
        const bool updates = dBegin != dEnd && (!wantsUpdates || wantsUpdates(observer));
        // Unchanged neighbourhood: membership is identical, only dirty entities of the old view are updates.
        if (view.seen != 0 && (!gridChanged || grid.NeighbourhoodVersion(observer, radius_) <= view.seen)) {
            if (!updates) continue;
            d.enter.clear();
            d.leave.clear();
            d.update.clear();
            const EntityKey* dp = dBegin;
            for (EntityKey k : prev) {
                while (dp != dEnd && *dp < k) ++dp;
                if (dp == dEnd) break;
                if (*dp == k) d.update.push_back(k);
            }
            if (!d.Empty()) emit(observer, d);
            continue;
        }
        std::vector<EntityKey>& now = scratch_;
        now.clear();
        const int cell = grid.CellOfKey(observer);
        if (cell >= 0) {  // not in the grid: empty view (ForEachNear visits nothing)
            std::vector<EntityKey>& near = cellNear_[size_t(cell)];
            if (cellStamp_[size_t(cell)] != tickStamp_) {
                cellStamp_[size_t(cell)] = tickStamp_;
                near.clear();
                grid.ForEachNear(observer, radius_, [&](EntityKey k) { near.push_back(k); });
                std::sort(near.begin(), near.end());
            }
            now.reserve(near.size());
            if (!filterActive_) {
                for (EntityKey k : near)
                    if (k != observer) now.push_back(k);
            } else {
                for (EntityKey k : near)
                    if (k != observer && visible_(observer, k)) now.push_back(k);
            }
        }
        d.enter.clear();
        d.leave.clear();
        d.update.clear();
        const EntityKey* dp = dBegin;
        size_t i = 0, j = 0;
        while (i < prev.size() || j < now.size()) {
            if (j == now.size() || (i < prev.size() && prev[i] < now[j])) {
                d.leave.push_back(prev[i++]);
            } else if (i == prev.size() || now[j] < prev[i]) {
                d.enter.push_back(now[j++]);
            } else {
                if (updates) {
                    while (dp != dEnd && *dp < now[j]) ++dp;
                    if (dp != dEnd && *dp == now[j]) d.update.push_back(now[j]);
                }
                ++i;
                ++j;
            }
        }
        prev.swap(now);
        view.seen = grid.Version();
        if (!d.Empty()) emit(observer, d);
    }
    dirty_.clear();
}

const std::vector<EntityKey>* InterestManager::ViewOf(EntityKey observer) const
{
    auto it = views_.find(observer);
    return it == views_.end() ? nullptr : &it->second.keys;
}

} // namespace mmo::core
