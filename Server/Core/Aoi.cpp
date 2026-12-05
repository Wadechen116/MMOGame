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
        it->second = idx;
    } else {
        where_.emplace(key, idx);
    }
    cells_[size_t(idx)].push_back(key);
}

void AoiGrid::Remove(EntityKey key)
{
    auto it = where_.find(key);
    if (it == where_.end()) return;
    auto& cell = cells_[size_t(it->second)];
    cell.erase(std::find(cell.begin(), cell.end(), key));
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
    // Sorted-vector merge instead of hash sets: one pass over prev and now per observer.
    Delta d;
    for (auto& kv : views_) {
        const EntityKey observer = kv.first;
        std::vector<EntityKey>& prev = kv.second;
        std::vector<EntityKey>& now = scratch_;
        now.clear();
        grid.ForEachNear(observer, radius_, [&](EntityKey k) {
            if (k != observer) now.push_back(k);
        });
        std::sort(now.begin(), now.end());
        d.enter.clear();
        d.leave.clear();
        d.update.clear();
        size_t i = 0, j = 0;
        while (i < prev.size() || j < now.size()) {
            if (j == now.size() || (i < prev.size() && prev[i] < now[j])) {
                d.leave.push_back(prev[i++]);
            } else if (i == prev.size() || now[j] < prev[i]) {
                d.enter.push_back(now[j++]);
            } else {
                if (!dirty_.empty() && dirty_.count(now[j])) d.update.push_back(now[j]);
                ++i;
                ++j;
            }
        }
        prev.swap(now);
        if (!d.Empty()) emit(observer, d);
    }
    dirty_.clear();
}

const std::vector<EntityKey>* InterestManager::ViewOf(EntityKey observer) const
{
    auto it = views_.find(observer);
    return it == views_.end() ? nullptr : &it->second;
}

} // namespace mmo::core
