// See TerrainPathfinder.h for the rules. Integer-only; no floating point anywhere in this file.
#include "TerrainPathfinder.h"

#include <cstdlib>

// Mutation-test switches (never defined in normal builds; used only by build-reports/pathfinder mutants).
#if defined(MMO_PF_MUTANT_CORNER)
#define MMO_PF_CORNER_CUT_ALLOWED 1
#else
#define MMO_PF_CORNER_CUT_ALLOWED 0
#endif
#if defined(MMO_PF_MUTANT_HEURISTIC)
#define MMO_PF_H_SCALE 3
#else
#define MMO_PF_H_SCALE 1
#endif
#if defined(MMO_PF_MUTANT_BUDGET)
#define MMO_PF_BUDGET_SCALE 64
#else
#define MMO_PF_BUDGET_SCALE 1
#endif

#if defined(MMO_PF_MUTANT_QUOTA)
#define MMO_PF_QUOTA_ENFORCED 0
#else
#define MMO_PF_QUOTA_ENFORCED 1
#endif

namespace mmo::world {
namespace {

bool InRange(const IPassability& g, int x, int y) {
    return x >= 0 && y >= 0 && x < g.Width() && y < g.Height();
}
bool Open(const IPassability& g, int x, int y) { return InRange(g, x, y) && g.Walkable(x, y); }

// Octile distance with costs 10 / 14: 10*(dx+dy) - 6*min(dx,dy). Admissible and consistent.
int Octile(int ax, int ay, int bx, int by) {
    const int dx = std::abs(ax - bx);
    const int dy = std::abs(ay - by);
    const int mn = dx < dy ? dx : dy;
    return (kCostOrthogonal * (dx + dy) + (kCostDiagonal - 2 * kCostOrthogonal) * mn) * MMO_PF_H_SCALE;
}

// Fixed neighbour order: E, S, W, N, SE, SW, NW, NE.
constexpr int kDx[8] = {1, 0, -1, 0, 1, -1, -1, 1};
constexpr int kDy[8] = {0, 1, 0, -1, 1, 1, -1, -1};
// For diagonal d (4..7): index of the orthogonal neighbour sharing its x step, and the one sharing its y step.
constexpr int kDiagOrthoX[8] = {0, 0, 0, 0, 0, 2, 2, 0};  // SE->E, SW->W, NW->W, NE->E
constexpr int kDiagOrthoY[8] = {0, 0, 0, 0, 1, 1, 3, 3};  // SE->S, SW->S, NW->N, NE->N

// Strict total order for the min-heap: smaller f, then smaller h, then smaller cell key.
bool Before(int fa, int ha, std::int64_t ka, int fb, int hb, std::int64_t kb) {
    if (fa != fb) return fa < fb;
    if (ha != hb) return ha < hb;
    return ka < kb;
}

}  // namespace

TerrainPathfinder::TerrainPathfinder(int nodeBudget)
    : nodeBudget_((nodeBudget < 1 ? 1 : nodeBudget) * MMO_PF_BUDGET_SCALE),
      maxTouched_(1 + 8 * nodeBudget_) {
    std::uint32_t cap = 16;
    slotBits_ = 4;
    while (cap < static_cast<std::uint32_t>(2 * maxTouched_)) {
        cap <<= 1;
        ++slotBits_;
    }
    slots_.assign(cap, Slot{-1, 0, -1, false});
    slotMask_ = cap - 1;
    usedSlots_.reserve(static_cast<std::size_t>(maxTouched_));
    heap_.reserve(static_cast<std::size_t>(maxTouched_));
}

void TerrainPathfinder::ResetScratch() {
    for (int s : usedSlots_) slots_[static_cast<std::size_t>(s)].key = -1;
    usedSlots_.clear();
    heap_.clear();
}

int TerrainPathfinder::FindOrInsert(std::int64_t key, bool& inserted) {
    // Deterministic Fibonacci hashing: take the HIGH bits of key * 2^64/phi (low bits would collide for
    // keys that differ only in y, since key = y * width + x), then linear probing.
    const std::uint64_t h = static_cast<std::uint64_t>(key) * 0x9E3779B97F4A7C15ull;
    std::uint32_t i = static_cast<std::uint32_t>(h >> (64 - slotBits_));
    for (;;) {
        Slot& s = slots_[i];
        if (s.key == key) {
            inserted = false;
            return static_cast<int>(i);
        }
        if (s.key < 0) {
            // Load factor is <= 0.5 by construction (cap >= 2 * maxTouched_), so this always terminates.
            s = Slot{key, 0, -1, false};
            usedSlots_.push_back(static_cast<int>(i));
            inserted = true;
            return static_cast<int>(i);
        }
        i = (i + 1) & slotMask_;
    }
}

void TerrainPathfinder::HeapPush(const HeapEntry& e) {
    heap_.push_back(e);
    std::size_t i = heap_.size() - 1;
    while (i > 0) {
        const std::size_t p = (i - 1) / 2;
        const HeapEntry& a = heap_[i];
        const HeapEntry& b = heap_[p];
        if (!Before(a.f, a.h, a.key, b.f, b.h, b.key)) break;
        const HeapEntry t = heap_[i];
        heap_[i] = heap_[p];
        heap_[p] = t;
        i = p;
    }
}

TerrainPathfinder::HeapEntry TerrainPathfinder::HeapPop() {
    const HeapEntry top = heap_.front();
    heap_.front() = heap_.back();
    heap_.pop_back();
    std::size_t i = 0;
    const std::size_t n = heap_.size();
    for (;;) {
        const std::size_t l = 2 * i + 1;
        const std::size_t r = l + 1;
        std::size_t m = i;
        if (l < n && Before(heap_[l].f, heap_[l].h, heap_[l].key, heap_[m].f, heap_[m].h, heap_[m].key)) m = l;
        if (r < n && Before(heap_[r].f, heap_[r].h, heap_[r].key, heap_[m].f, heap_[m].h, heap_[m].key)) m = r;
        if (m == i) break;
        const HeapEntry t = heap_[i];
        heap_[i] = heap_[m];
        heap_[m] = t;
        i = m;
    }
    return top;
}

PathResult TerrainPathfinder::FindPath(const IPassability& grid, Cell start, Cell goal, PathTickBudget& tick,
                                       std::vector<Cell>& out) {
    out.clear();
    PathResult res;
    if (!Open(grid, start.x, start.y)) {
        res.status = PathStatus::InvalidStart;
        return res;
    }
    if (!Open(grid, goal.x, goal.y)) {
        res.status = PathStatus::InvalidGoal;
        return res;
    }
    if (start == goal) {
        out.push_back(start);
        res.status = PathStatus::AlreadyThere;
        return res;
    }
    if ((MMO_PF_QUOTA_ENFORCED && tick.NodesRemaining() <= 0) || !tick.TryConsume()) {
        res.status = PathStatus::TickBudget;
        return res;
    }

    const int quota = tick.NodesRemaining();
    const std::int64_t w = grid.Width();
    const int gw = grid.Width();
    const int gh = grid.Height();
    ResetScratch();
    bool ins = false;
    const std::int64_t startKey = static_cast<std::int64_t>(start.y) * w + start.x;
    const int s0 = FindOrInsert(startKey, ins);
    const int h0 = Octile(start.x, start.y, goal.x, goal.y);
    HeapPush(HeapEntry{h0, h0, startKey, s0, 0});

    int goalSlot = -1;
    while (!heap_.empty()) {
        const HeapEntry e = HeapPop();
        Slot& cur = slots_[static_cast<std::size_t>(e.slot)];
        if (cur.closed || e.g != cur.g) continue;  // stale heap entry (lazy decrease-key)
        const int cx = static_cast<int>(e.key % w);
        const int cy = static_cast<int>(e.key / w);
        if (cx == goal.x && cy == goal.y) {
            goalSlot = e.slot;
            break;
        }
        if (res.expanded >= nodeBudget_) {
            res.status = PathStatus::NodeBudget;
            tick.ConsumeNodes(res.expanded);
            ResetScratch();
            return res;
        }
        if (MMO_PF_QUOTA_ENFORCED && res.expanded >= quota) {  // R-52 per-tick node quota hit mid-search
            res.status = PathStatus::TickBudget;
            tick.ConsumeNodes(res.expanded);
            ResetScratch();
            return res;
        }
        cur.closed = true;
        ++res.expanded;
        const int curG = cur.g;
        const int curSlot = e.slot;
        // Query each neighbour once (8 Walkable calls per expansion); diagonals reuse the orthogonal results.
        bool open[8];
        for (int d = 0; d < 8; ++d) {
            const int nx = cx + kDx[d];
            const int ny = cy + kDy[d];
            open[d] = nx >= 0 && ny >= 0 && nx < gw && ny < gh && grid.Walkable(nx, ny);
        }
        for (int d = 0; d < 8; ++d) {
            if (!open[d]) continue;
            const int nx = cx + kDx[d];
            const int ny = cy + kDy[d];
            const bool diag = d >= 4;
            // kDiagOrtho[d] = indices of the two orthogonal neighbours a diagonal step passes between.
            if (diag && !MMO_PF_CORNER_CUT_ALLOWED && (!open[kDiagOrthoX[d]] || !open[kDiagOrthoY[d]])) continue;
            const int ng = curG + (diag ? kCostDiagonal : kCostOrthogonal);
            const std::int64_t nk = static_cast<std::int64_t>(ny) * w + nx;
            const int ns = FindOrInsert(nk, ins);
            Slot& nb = slots_[static_cast<std::size_t>(ns)];
            if (!ins && (nb.closed || nb.g <= ng)) continue;
            nb.g = ng;
            nb.parent = curSlot;
            const int nh = Octile(nx, ny, goal.x, goal.y);
            HeapPush(HeapEntry{ng + nh, nh, nk, ns, ng});
        }
    }

    tick.ConsumeNodes(res.expanded);
    if (goalSlot < 0) {
        res.status = PathStatus::Unreachable;
        ResetScratch();
        return res;
    }
    res.status = PathStatus::Found;
    res.cost = slots_[static_cast<std::size_t>(goalSlot)].g;
    for (int s = goalSlot; s >= 0; s = slots_[static_cast<std::size_t>(s)].parent) {
        const std::int64_t k = slots_[static_cast<std::size_t>(s)].key;
        out.push_back(Cell{static_cast<int>(k % w), static_cast<int>(k / w)});
    }
    for (std::size_t i = 0, j = out.size() - 1; i < j; ++i, --j) {
        const Cell t = out[i];
        out[i] = out[j];
        out[j] = t;
    }
    ResetScratch();
    return res;
}

bool BodyFitsAtCellCentre(const IPassability& grid, Cell c, int halfWidth64) {
    // Centre in 1/64 units; box [centre - R, centre + R) on each axis, cells are half-open [64k, 64k+64).
    const std::int64_t cx = static_cast<std::int64_t>(c.x) * 64 + 32;
    const std::int64_t cy = static_cast<std::int64_t>(c.y) * 64 + 32;
    auto floorDiv64 = [](std::int64_t v) { return v >= 0 ? v / 64 : -((-v + 63) / 64); };
    const std::int64_t x0 = floorDiv64(cx - halfWidth64);
    const std::int64_t x1 = floorDiv64(cx + halfWidth64 - 1);
    const std::int64_t y0 = floorDiv64(cy - halfWidth64);
    const std::int64_t y1 = floorDiv64(cy + halfWidth64 - 1);
    for (std::int64_t y = y0; y <= y1; ++y)
        for (std::int64_t x = x0; x <= x1; ++x)
            if (!Open(grid, static_cast<int>(x), static_cast<int>(y))) return false;
    return true;
}

PlacementResult PlacementSearch::Find(const IPassability& grid, Cell target, const IPlacementFilter* filter,
                                      int halfWidth64) {
    PlacementResult res;
    if (++gen_ == 0) {  // stamp wrap: clear once every 2^32 searches
        for (auto& s : stamp_) s = 0;
        gen_ = 1;
    }
    auto local = [&](Cell c) {
        return (c.y - target.y + kPlacementMaxRadius) * kSide + (c.x - target.x + kPlacementMaxRadius);
    };
    int head = 0;
    int tail = 0;
    queue_[tail++] = target;
    stamp_[local(target)] = gen_;
    static constexpr int dx[4] = {1, 0, -1, 0};
    static constexpr int dy[4] = {0, 1, 0, -1};
    while (head < tail && res.visited < kPlacementMaxNodes) {
        const Cell c = queue_[head++];
        ++res.visited;
        if (BodyFitsAtCellCentre(grid, c, halfWidth64) && (filter == nullptr || filter->Allowed(c.x, c.y))) {
            res.status = PlacementStatus::Found;
            res.cell = c;
            return res;
        }
        for (int d = 0; d < 4; ++d) {
            const Cell n{c.x + dx[d], c.y + dy[d]};
            if (std::abs(n.x - target.x) > kPlacementMaxRadius || std::abs(n.y - target.y) > kPlacementMaxRadius)
                continue;
            // Out-of-map cells are traversed (so an out-of-map target can still reach the map) but are never
            // legal: BodyFitsAtCellCentre treats out-of-range cells as blocked.
            const int li = local(n);
            if (stamp_[li] == gen_) continue;
            stamp_[li] = gen_;
            queue_[tail++] = n;
        }
    }
    return res;
}

}  // namespace mmo::world
