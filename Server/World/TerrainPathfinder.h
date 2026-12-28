// Server-side monster pathfinding over a terrain passability grid (owner: Claude).
// Design: build-reports/design-20261228/terrain-collision.md (r2) §3.5 placement, §4 monster pathing.
//
// STATUS: standalone library, NOT wired into GameServer yet. It depends only on the abstract
// IPassability below; the shared collision view / .mmomap reader (Codex, Shared/) will implement it.
//
// Rules implemented (user decisions 2026-12-28: water impassable, flying monsters do not cross terrain
// in v1, body half-width 0.3125 tile = 20/64):
//  * 8-direction grid A*, octile heuristic, integer costs (orthogonal 10, diagonal 14).
//  * No corner cutting: a diagonal step needs BOTH orthogonal neighbours walkable.
//  * Node passability = IPassability::Walkable(cell). Because R = 20/64 < 32/64, a body centred on a cell
//    centre lies entirely inside that cell, and an orthogonal centre-to-centre move only sweeps the two
//    cells involved; the diagonal sweep's extra corner cells are exactly what the corner-cut rule checks.
//    So the "expanded grid consistent with body radius" equals the plain walkable grid for this R.
//  * Node budget (default 256 expansions) is a WORK LIMIT, not a completeness bound: exceeding it returns
//    PathStatus::NodeBudget (no path written), never a partial path and never "Unreachable".
//  * Per-tick budget is a caller-owned PathTickBudget object with TWO deterministic limits (R-52):
//    a search count (default 32) and a total node-expansion quota shared by all searches in the tick
//    (default kDefaultNodesPerTick). Both are work counts, never wall-clock, so results are reproducible.
//    When the quota runs out (before or during a search) FindPath returns PathStatus::TickBudget and the
//    caller falls back (patrol / previous path) and retries next tick. The per-search cap is unchanged.
//  * Deterministic: integer arithmetic only, fixed neighbour order, heap ordered by (f, h, cell index).
//  * No path smoothing (the design does not specify any; waypoints are cell centres).
//  * Bounded memory: all scratch is allocated in the constructor; a search never allocates provided the
//    caller's output vector has capacity >= MaxPathCells() (call ReservePath once).
#pragma once

#include <cstdint>
#include <vector>

namespace mmo::world {

struct IPassability {
    virtual ~IPassability() = default;
    // Must return false for any cell it considers non-standable (walls, water). Callers never pass
    // out-of-range coordinates; the pathfinder treats out-of-range as blocked itself.
    virtual bool Walkable(int x, int y) const = 0;
    virtual int Width() const = 0;
    virtual int Height() const = 0;
};

// Optional extra filter for placement (design §3.5 rule 1: "connected region marked allowed").
// The offline region table does not exist yet; pass nullptr to accept every standable cell.
struct IPlacementFilter {
    virtual ~IPlacementFilter() = default;
    virtual bool Allowed(int x, int y) const = 0;
};

struct Cell {
    int x = 0;
    int y = 0;
    friend bool operator==(Cell a, Cell b) { return a.x == b.x && a.y == b.y; }
    friend bool operator!=(Cell a, Cell b) { return !(a == b); }
};

constexpr int kBodyHalfWidth64 = 20;          // 0.3125 tile in 1/64 fixed point (design §3.1, T2-e)
constexpr int kDefaultNodeBudget = 256;       // design §4 rule 3
constexpr int kDefaultSearchesPerTick = 32;   // design §4 rule 5
// R-52: total expansions per tick across all searches. Sized from the worst-case benchmark
// (build-reports/quota-bot/RESULT.md) so a tick of worst-case searches stays at about 1 ms.
constexpr int kDefaultNodesPerTick = 1024;
constexpr int kCostOrthogonal = 10;
constexpr int kCostDiagonal = 14;

// Caller-owned per-tick search budget. Reset() at the start of each server tick.
class PathTickBudget {
public:
    explicit PathTickBudget(int maxSearches = kDefaultSearchesPerTick, int maxNodes = kDefaultNodesPerTick)
        : max_(maxSearches), maxNodes_(maxNodes) {}
    // Takes one search slot. FindPath additionally refuses (TickBudget) when NodesRemaining() == 0.
    bool TryConsume() {
        if (used_ >= max_) return false;
        ++used_;
        return true;
    }
    void ConsumeNodes(int n) { nodesUsed_ += n; }
    void Reset() {
        used_ = 0;
        nodesUsed_ = 0;
    }
    int Used() const { return used_; }
    int Remaining() const { return max_ - used_; }
    int NodesUsed() const { return nodesUsed_; }
    int NodesRemaining() const { return maxNodes_ > nodesUsed_ ? maxNodes_ - nodesUsed_ : 0; }
private:
    int max_;
    int maxNodes_;
    int used_ = 0;
    int nodesUsed_ = 0;
};

enum class PathStatus : std::uint8_t {
    Found,          // out = start..goal inclusive (cell centres), cost = integer path cost
    AlreadyThere,   // start == goal; out = {start}; no tick budget consumed
    Unreachable,    // open set exhausted within the node budget: no path exists on this grid
    NodeBudget,     // work limit hit: unknown; caller pauses / retries next tick / returns to patrol
    TickBudget,     // per-tick search count or node quota exhausted (before or during the search); no path
                    // written; deterministic; caller falls back to patrol / previous path, retries next tick
    InvalidStart,   // start out of range or not walkable (caller must run placement recovery)
    InvalidGoal,    // goal out of range or not walkable
};

struct PathResult {
    PathStatus status = PathStatus::Unreachable;
    int cost = 0;        // valid for Found / AlreadyThere
    int expanded = 0;    // nodes expanded (closed) in this search
};

class TerrainPathfinder {
public:
    explicit TerrainPathfinder(int nodeBudget = kDefaultNodeBudget);

    // Maximum number of cells a Found path can contain for this node budget.
    int MaxPathCells() const { return maxTouched_; }
    void ReservePath(std::vector<Cell>& out) const { out.reserve(static_cast<std::size_t>(maxTouched_)); }

    // out is cleared; it is filled only for Found / AlreadyThere.
    PathResult FindPath(const IPassability& grid, Cell start, Cell goal, PathTickBudget& tick,
                        std::vector<Cell>& out);

private:
    struct Slot {
        std::int64_t key;   // y * width + x; -1 = empty
        int g;
        int parent;         // slot index, -1 for start
        bool closed;
    };
    struct HeapEntry {
        int f;
        int h;
        std::int64_t key;
        int slot;
        int g;
    };
    int FindOrInsert(std::int64_t key, bool& inserted);
    void ResetScratch();
    void HeapPush(const HeapEntry& e);
    HeapEntry HeapPop();

    int nodeBudget_;
    int maxTouched_;
    std::vector<Slot> slots_;
    std::uint32_t slotMask_ = 0;
    int slotBits_ = 4;
    std::vector<int> usedSlots_;
    std::vector<HeapEntry> heap_;
};

enum class PlacementStatus : std::uint8_t {
    Found,        // cell = first legal cell in the fixed BFS order
    NoneFound,    // no legal cell within 1024 nodes / Chebyshev radius 16: caller refuses, never guesses
};

struct PlacementResult {
    PlacementStatus status = PlacementStatus::NoneFound;
    Cell cell{};
    int visited = 0;
};

constexpr int kPlacementMaxNodes = 1024;   // design §3.5 rule 2
constexpr int kPlacementMaxRadius = 16;    // design §3.5 rule 2 (interpreted as Chebyshev radius)

// True when the body box (half-width halfWidth64/64 tile) centred on the cell centre touches no blocked
// or out-of-range cell. Exact integer test, half-open cell intervals [x, x+1).
bool BodyFitsAtCellCentre(const IPassability& grid, Cell c, int halfWidth64 = kBodyHalfWidth64);

// Design §3.5: BFS from the target cell, neighbour order (+x, +y, -x, -y), at most 1024 dequeued nodes,
// Chebyshev radius 16; first cell where the body fits (and the filter allows) wins. Target may itself be
// out of range. Uses fixed-size internal scratch (no heap allocation).
class PlacementSearch {
public:
    PlacementResult Find(const IPassability& grid, Cell target, const IPlacementFilter* filter = nullptr,
                         int halfWidth64 = kBodyHalfWidth64);
private:
    static constexpr int kSide = 2 * kPlacementMaxRadius + 1;
    std::uint32_t stamp_[kSide * kSide] = {};
    std::uint32_t gen_ = 0;
    Cell queue_[kSide * kSide] = {};
};

}  // namespace mmo::world
