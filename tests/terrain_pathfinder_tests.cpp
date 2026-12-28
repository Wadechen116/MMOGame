// Tests for Server/World/TerrainPathfinder (standalone, unwired). Exit code 0 = all passed.
// Args: [--bench] runs the microbenchmark (100x100 and 4096x4096) and prints us/search.
#include "TerrainPathfinder.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace mmo::world;

namespace {

int g_checks = 0;
int g_failures = 0;
#define CHECK(cond)                                                                   \
    do {                                                                              \
        ++g_checks;                                                                   \
        if (!(cond)) {                                                                \
            ++g_failures;                                                             \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
        }                                                                             \
    } while (0)

struct Grid final : IPassability {
    int w = 0, h = 0;
    std::vector<std::uint8_t> open;  // 1 = walkable
    Grid(int W, int H, bool fill) : w(W), h(H), open(static_cast<std::size_t>(W) * H, fill ? 1 : 0) {}
    bool Walkable(int x, int y) const override { return open[static_cast<std::size_t>(y) * w + x] != 0; }
    int Width() const override { return w; }
    int Height() const override { return h; }
    void Set(int x, int y, bool v) { open[static_cast<std::size_t>(y) * w + x] = v ? 1 : 0; }
};

// '.' open, '#' wall, '~' water (impassable, user decision), 'S' start, 'G' goal.
Grid Parse(const std::vector<std::string>& rows, Cell* s = nullptr, Cell* g = nullptr) {
    Grid m(static_cast<int>(rows[0].size()), static_cast<int>(rows.size()), false);
    for (int y = 0; y < m.h; ++y)
        for (int x = 0; x < m.w; ++x) {
            const char c = rows[static_cast<std::size_t>(y)][static_cast<std::size_t>(x)];
            m.Set(x, y, c == '.' || c == 'S' || c == 'G');
            if (c == 'S' && s) *s = Cell{x, y};
            if (c == 'G' && g) *g = Cell{x, y};
        }
    return m;
}

struct Rng {  // splitmix64: identical on every platform
    std::uint64_t s;
    explicit Rng(std::uint64_t seed) : s(seed) {}
    std::uint64_t Next() {
        std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    int Below(int n) { return static_cast<int>(Next() % static_cast<std::uint64_t>(n)); }
};

bool OpenAt(const Grid& m, int x, int y) { return x >= 0 && y >= 0 && x < m.w && y < m.h && m.Walkable(x, y); }

// Independent reference: Dijkstra over the same move rules (8-dir, no corner cutting, 10/14). -1 = unreachable.
int ReferenceCost(const Grid& m, Cell s, Cell g) {
    const int n = m.w * m.h;
    std::vector<int> dist(static_cast<std::size_t>(n), -1);
    std::vector<char> done(static_cast<std::size_t>(n), 0);
    dist[static_cast<std::size_t>(s.y * m.w + s.x)] = 0;
    for (;;) {  // O(n^2) on purpose: simple and obviously correct for small maps
        int best = -1;
        for (int i = 0; i < n; ++i)
            if (!done[static_cast<std::size_t>(i)] && dist[static_cast<std::size_t>(i)] >= 0 &&
                (best < 0 || dist[static_cast<std::size_t>(i)] < dist[static_cast<std::size_t>(best)]))
                best = i;
        if (best < 0) return -1;
        if (best == g.y * m.w + g.x) return dist[static_cast<std::size_t>(best)];
        done[static_cast<std::size_t>(best)] = 1;
        const int bx = best % m.w, by = best / m.w;
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx) {
                if (!dx && !dy) continue;
                const int nx = bx + dx, ny = by + dy;
                if (!OpenAt(m, nx, ny)) continue;
                if (dx && dy && (!OpenAt(m, bx + dx, by) || !OpenAt(m, bx, by + dy))) continue;
                const int nd = dist[static_cast<std::size_t>(best)] + ((dx && dy) ? 14 : 10);
                int& d = dist[static_cast<std::size_t>(ny * m.w + nx)];
                if (d < 0 || nd < d) d = nd;
            }
    }
}

// Independent reachability: plain BFS with the same adjacency.
bool ReferenceReachable(const Grid& m, Cell s, Cell g) {
    std::vector<char> seen(static_cast<std::size_t>(m.w * m.h), 0);
    std::vector<Cell> q{s};
    seen[static_cast<std::size_t>(s.y * m.w + s.x)] = 1;
    for (std::size_t i = 0; i < q.size(); ++i) {
        const Cell c = q[i];
        if (c == g) return true;
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx) {
                if (!dx && !dy) continue;
                const int nx = c.x + dx, ny = c.y + dy;
                if (!OpenAt(m, nx, ny)) continue;
                if (dx && dy && (!OpenAt(m, c.x + dx, c.y) || !OpenAt(m, c.x, c.y + dy))) continue;
                char& v = seen[static_cast<std::size_t>(ny * m.w + nx)];
                if (!v) {
                    v = 1;
                    q.push_back(Cell{nx, ny});
                }
            }
    }
    return false;
}

// Validates a returned path: endpoints, walkable cells, unit steps, no corner cutting, cost sum.
bool ValidPath(const Grid& m, const std::vector<Cell>& p, Cell s, Cell g, int cost) {
    if (p.empty() || p.front() != s || p.back() != g) return false;
    int sum = 0;
    for (std::size_t i = 0; i < p.size(); ++i) {
        if (!OpenAt(m, p[i].x, p[i].y)) return false;
        if (i == 0) continue;
        const int dx = p[i].x - p[i - 1].x, dy = p[i].y - p[i - 1].y;
        if (dx < -1 || dx > 1 || dy < -1 || dy > 1 || (!dx && !dy)) return false;
        if (dx && dy && (!OpenAt(m, p[i - 1].x + dx, p[i - 1].y) || !OpenAt(m, p[i - 1].x, p[i - 1].y + dy)))
            return false;
        sum += (dx && dy) ? 14 : 10;
    }
    return sum == cost;
}

std::uint64_t Fnv(std::uint64_t h, std::int64_t v) {
    for (int i = 0; i < 8; ++i) {
        h ^= static_cast<std::uint64_t>(v >> (8 * i)) & 0xFFu;
        h *= 0x100000001B3ull;
    }
    return h;
}

PathResult Run(TerrainPathfinder& pf, const Grid& m, Cell s, Cell g, std::vector<Cell>& out) {
    PathTickBudget tick(1);
    return pf.FindPath(m, s, g, tick, out);
}

void TestGolden() {
    TerrainPathfinder pf;
    std::vector<Cell> out;
    {   // forced orthogonal corridor; diagonal shortcuts are all corner cuts
        Cell s, g;
        const Grid m = Parse({"S#...", ".#.#.", "...#G"}, &s, &g);
        const PathResult r = Run(pf, m, s, g, out);
        const std::vector<Cell> want{{0, 0}, {0, 1}, {0, 2}, {1, 2}, {2, 2}, {2, 1},
                                     {2, 0}, {3, 0}, {4, 0}, {4, 1}, {4, 2}};
        CHECK(r.status == PathStatus::Found);
        CHECK(r.cost == 100);
        CHECK(out == want);
    }
    {   // open diagonal
        Cell s, g;
        const Grid m = Parse({"S..", "...", "..G"}, &s, &g);
        const PathResult r = Run(pf, m, s, g, out);
        CHECK(r.status == PathStatus::Found && r.cost == 28);
        CHECK((out == std::vector<Cell>{{0, 0}, {1, 1}, {2, 2}}));
    }
    {   // two equal-cost routes: tie-break must pick the same one every time (golden)
        Cell s, g;
        const Grid m = Parse({"S...", ".##.", "...G"}, &s, &g);
        const PathResult r = Run(pf, m, s, g, out);
        CHECK(r.status == PathStatus::Found && r.cost == 50);
        CHECK(ValidPath(m, out, s, g, r.cost));
        const std::vector<Cell> want{{0, 0}, {1, 0}, {2, 0}, {3, 0}, {3, 1}, {3, 2}};
        CHECK(out == want);
        if (out != want) {
            std::printf("tie path:");
            for (Cell c : out) std::printf(" (%d,%d)", c.x, c.y);
            std::printf("\n");
        }
    }
    {   // water is impassable like walls
        Cell s, g;
        const Grid m = Parse({"S~~G", "....", }, &s, &g);
        const PathResult r = Run(pf, m, s, g, out);
        CHECK(r.status == PathStatus::Found && r.cost == 50);
        CHECK(ValidPath(m, out, s, g, r.cost));
    }
}

void TestNoCornerCut() {
    TerrainPathfinder pf;
    std::vector<Cell> out;
    {
        Cell s, g;
        const Grid m = Parse({"S#", "#G"}, &s, &g);
        const PathResult r = Run(pf, m, s, g, out);
        CHECK(r.status == PathStatus::Unreachable);
        CHECK(out.empty());
    }
    {
        Cell s, g;
        const Grid m = Parse({"S.", "#G"}, &s, &g);
        const PathResult r = Run(pf, m, s, g, out);
        CHECK(r.status == PathStatus::Found && r.cost == 20);
        CHECK((out == std::vector<Cell>{{0, 0}, {1, 0}, {1, 1}}));
    }
    {   // one blocked orthogonal neighbour on either side is enough to forbid the diagonal
        Cell s, g;
        const Grid m = Parse({"S#", ".G"}, &s, &g);
        const PathResult r = Run(pf, m, s, g, out);
        CHECK(r.status == PathStatus::Found && r.cost == 20);
    }
}

void TestBudgets() {
    // Wall at x=30 from y=0..58; start left of it, goal right of it at the top: the detour needs far more
    // than 256 expansions.
    Grid m(61, 60, true);
    for (int y = 0; y <= 58; ++y) m.Set(30, y, false);
    const Cell s{29, 0}, g{31, 0};
    std::vector<Cell> out;
    {
        TerrainPathfinder pf;  // default 256
        out.push_back(Cell{7, 7});
        const PathResult r = Run(pf, m, s, g, out);
        CHECK(r.status == PathStatus::NodeBudget);
        CHECK(out.empty());              // never a partial path
        CHECK(r.expanded == kDefaultNodeBudget);
    }
    {
        TerrainPathfinder big(100000);
        const PathResult r = Run(big, m, s, g, out);
        CHECK(r.status == PathStatus::Found);
        CHECK(r.cost == ReferenceCost(m, s, g));
        CHECK(ValidPath(m, out, s, g, r.cost));
    }
    {   // per-tick budget: 32 searches, the 33rd is refused without searching; trivial cases are free
        TerrainPathfinder pf;
        Grid open(8, 8, true);
        PathTickBudget tick;
        CHECK(tick.Remaining() == 32);
        int found = 0;
        for (int i = 0; i < 32; ++i)
            found += pf.FindPath(open, Cell{0, 0}, Cell{7, 7}, tick, out).status == PathStatus::Found;
        CHECK(found == 32);
        CHECK(pf.FindPath(open, Cell{0, 0}, Cell{3, 3}, tick, out).status == PathStatus::TickBudget);
        CHECK(out.empty());
        CHECK(pf.FindPath(open, Cell{2, 2}, Cell{2, 2}, tick, out).status == PathStatus::AlreadyThere);
        CHECK(out.size() == 1);
        tick.Reset();
        CHECK(pf.FindPath(open, Cell{0, 0}, Cell{3, 3}, tick, out).status == PathStatus::Found);
        CHECK(tick.Used() == 1);
    }
}

void TestUnreachableAndInvalid() {
    TerrainPathfinder pf;
    std::vector<Cell> out;
    Cell s, g;
    const Grid m = Parse({"S....", ".###.", ".#G#.", ".###.", "....."}, &s, &g);
    CHECK(Run(pf, m, s, g, out).status == PathStatus::Unreachable);
    const Grid w = Parse({"S....", ".~~~.", ".~G~.", ".~~~.", "....."}, &s, &g);
    CHECK(Run(pf, w, s, g, out).status == PathStatus::Unreachable);
    CHECK(Run(pf, m, Cell{-1, 0}, Cell{0, 0}, out).status == PathStatus::InvalidStart);
    CHECK(Run(pf, m, Cell{1, 1}, Cell{0, 0}, out).status == PathStatus::InvalidStart);
    CHECK(Run(pf, m, Cell{0, 0}, Cell{5, 0}, out).status == PathStatus::InvalidGoal);
    CHECK(Run(pf, m, Cell{0, 0}, Cell{1, 1}, out).status == PathStatus::InvalidGoal);
    CHECK(out.empty());
}

void TestPlacement() {
    PlacementSearch ps;
    {
        const Grid m = Parse({"...", "...", "..."});
        const PlacementResult r = ps.Find(m, Cell{1, 1});
        CHECK(r.status == PlacementStatus::Found && r.cell == (Cell{1, 1}) && r.visited == 1);
    }
    {   // fixed order (+x, +y, -x, -y): +x wins when all four are free
        const Grid m = Parse({"...", ".#.", "..."});
        const PlacementResult r = ps.Find(m, Cell{1, 1});
        CHECK(r.status == PlacementStatus::Found && r.cell == (Cell{2, 1}));
    }
    {   // +x and +y blocked -> -x
        const Grid m = Parse({"...", ".##", ".#."});
        const PlacementResult r = ps.Find(m, Cell{1, 1});
        CHECK(r.status == PlacementStatus::Found && r.cell == (Cell{0, 1}));
    }
    {   // nothing standable -> explicit failure
        const Grid m(5, 5, false);
        const PlacementResult r = ps.Find(m, Cell{2, 2});
        CHECK(r.status == PlacementStatus::NoneFound);
        CHECK(r.visited == kPlacementMaxNodes);  // out-of-map cells are traversed too
    }
    {   // big solid map: stops at the 1024-node cap, never guesses
        const Grid m(100, 100, false);
        const PlacementResult r = ps.Find(m, Cell{50, 50});
        CHECK(r.status == PlacementStatus::NoneFound && r.visited == kPlacementMaxNodes);
    }
    {   // standable cell beyond Chebyshev radius 16 is not found
        Grid m(40, 40, false);
        m.Set(37, 20, true);
        CHECK(ps.Find(m, Cell{20, 20}).status == PlacementStatus::NoneFound);
        m.Set(36, 20, true);
        const PlacementResult r = ps.Find(m, Cell{20, 20});
        CHECK(r.status == PlacementStatus::Found && r.cell == (Cell{36, 20}));
    }
    {   // out-of-map target still finds the nearest in-map cell
        const Grid m(4, 4, true);
        const PlacementResult r = ps.Find(m, Cell{-3, 1});
        CHECK(r.status == PlacementStatus::Found && r.cell == (Cell{0, 1}));
    }
    {   // filter (connected-region allow list) is respected
        struct OnlyX3 final : IPlacementFilter {
            bool Allowed(int x, int) const override { return x == 3; }
        } f;
        const Grid m(5, 5, true);
        const PlacementResult r = ps.Find(m, Cell{0, 0}, &f);
        CHECK(r.status == PlacementStatus::Found && r.cell.x == 3);
    }
    {   // body footprint: R=20/64 fits inside one cell; a wider body (R=40/64) needs the neighbours too
        Grid m = Parse({"...", ".#.", "..."});
        CHECK(BodyFitsAtCellCentre(m, Cell{0, 0}));
        CHECK(!BodyFitsAtCellCentre(m, Cell{1, 1}));
        CHECK(!BodyFitsAtCellCentre(m, Cell{0, 1}, 40));  // overlaps the wall at (1,1)
        CHECK(!BodyFitsAtCellCentre(m, Cell{0, 0}, 40));  // overlaps out-of-map (-1,*) and the wall
        const Grid open(3, 3, true);
        CHECK(BodyFitsAtCellCentre(open, Cell{1, 1}, 40));
        CHECK(BodyFitsAtCellCentre(open, Cell{1, 1}, 32));   // exactly touching cell edges is not overlap
        CHECK(!BodyFitsAtCellCentre(m, Cell{0, 1}, 33));     // 1/64 past the edge overlaps the wall
        CHECK(BodyFitsAtCellCentre(m, Cell{0, 1}, 32));
    }
}

Grid RandomMap(Rng& rng, int w, int h, int wallPercent) {
    Grid m(w, h, true);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) m.Set(x, y, rng.Below(100) >= wallPercent);
    return m;
}

void TestRandomVsReference() {
    TerrainPathfinder exhaustive(100000);
    TerrainPathfinder pf;  // production budget 256
    std::vector<Cell> out;
    pf.ReservePath(out);
    std::uint64_t hash = 0xCBF29CE484222325ull;
    int found = 0, unreachable = 0, budget = 0, mismatches = 0;
    for (int i = 0; i < 1000; ++i) {
        Rng rng(0x5EED0000ull + static_cast<std::uint64_t>(i));
        const int w = 8 + rng.Below(25), h = 8 + rng.Below(25);
        Grid m = RandomMap(rng, w, h, 15 + rng.Below(30));
        const Cell s{rng.Below(w), rng.Below(h)}, g{rng.Below(w), rng.Below(h)};
        m.Set(s.x, s.y, true);
        m.Set(g.x, g.y, true);
        if (s == g) continue;
        const int ref = ReferenceCost(m, s, g);
        const bool reach = ReferenceReachable(m, s, g);
        if (reach != (ref >= 0)) ++mismatches;

        const PathResult e = Run(exhaustive, m, s, g, out);
        if (ref < 0) {
            if (e.status != PathStatus::Unreachable) ++mismatches;
        } else if (e.status != PathStatus::Found || e.cost != ref || !ValidPath(m, out, s, g, e.cost)) {
            ++mismatches;
        }
        hash = Fnv(hash, static_cast<int>(e.status));
        hash = Fnv(hash, e.cost);
        for (Cell c : out) hash = Fnv(hash, static_cast<std::int64_t>(c.y) * 4096 + c.x);

        const PathResult p = Run(pf, m, s, g, out);
        switch (p.status) {
            case PathStatus::Found:
                ++found;
                if (p.cost != ref || !ValidPath(m, out, s, g, p.cost)) ++mismatches;
                break;
            case PathStatus::Unreachable:
                ++unreachable;
                if (ref >= 0) ++mismatches;
                break;
            case PathStatus::NodeBudget:
                ++budget;
                if (!out.empty() || p.expanded != kDefaultNodeBudget) ++mismatches;
                break;
            default: ++mismatches;
        }
        hash = Fnv(hash, static_cast<int>(p.status));
        hash = Fnv(hash, p.expanded);
    }
    std::printf("random-1000: found=%d unreachable=%d node_budget=%d mismatches=%d hash=%016llx\n", found,
                unreachable, budget, mismatches, static_cast<unsigned long long>(hash));
    CHECK(mismatches == 0);
    CHECK(budget > 0 && found > 0 && unreachable > 0);  // every branch exercised
    // Golden: identical on every run/platform/compiler (integer-only algorithm, own RNG).
    CHECK(hash == 0x5d279069a6e3cd94ull);
}

void TestFuzz() {
    Rng rng(20261228);
    TerrainPathfinder pf;
    PlacementSearch ps;
    std::vector<Cell> out;
    pf.ReservePath(out);
    const Cell* data0 = out.data();
    int bad = 0;
    PathTickBudget tick(1 << 30);
    for (int i = 0; i < 20000; ++i) {
        const int w = 1 + rng.Below(40), h = 1 + rng.Below(40);
        const Grid m = RandomMap(rng, w, h, rng.Below(70));
        const Cell s{rng.Below(w + 4) - 2, rng.Below(h + 4) - 2}, g{rng.Below(w + 4) - 2, rng.Below(h + 4) - 2};
        const PathResult r = pf.FindPath(m, s, g, tick, out);
        const bool sOk = OpenAt(m, s.x, s.y), gOk = OpenAt(m, g.x, g.y);
        switch (r.status) {
            case PathStatus::InvalidStart: bad += sOk; break;
            case PathStatus::InvalidGoal: bad += (!sOk || gOk); break;
            case PathStatus::AlreadyThere: bad += !(s == g && out.size() == 1); break;
            case PathStatus::Found: bad += !ValidPath(m, out, s, g, r.cost); break;
            case PathStatus::Unreachable: bad += ReferenceReachable(m, s, g) || !out.empty(); break;
            case PathStatus::NodeBudget: bad += !out.empty() || r.expanded != kDefaultNodeBudget; break;
            default: ++bad;
        }
        if (r.expanded > kDefaultNodeBudget) ++bad;
        const PlacementResult pr = ps.Find(m, g);
        if (pr.status == PlacementStatus::Found && !BodyFitsAtCellCentre(m, pr.cell)) ++bad;
        if (pr.visited > kPlacementMaxNodes) ++bad;
    }
    CHECK(bad == 0);
    CHECK(out.data() == data0);  // output buffer never reallocated: no growth after warm-up
    std::printf("fuzz-20000: bad=%d\n", bad);
}

void Bench(int size, int wallPercent, int searches, int maxDist) {
    Rng rng(777 + static_cast<std::uint64_t>(size));
    Grid m = RandomMap(rng, size, size, wallPercent);
    TerrainPathfinder pf;
    std::vector<Cell> out;
    pf.ReservePath(out);
    std::vector<Cell> starts, goals;
    for (int i = 0; i < searches; ++i) {
        const Cell s{rng.Below(size), rng.Below(size)};
        Cell g{s.x + rng.Below(2 * maxDist + 1) - maxDist, s.y + rng.Below(2 * maxDist + 1) - maxDist};
        g.x = g.x < 0 ? 0 : (g.x >= size ? size - 1 : g.x);
        g.y = g.y < 0 ? 0 : (g.y >= size ? size - 1 : g.y);
        m.Set(s.x, s.y, true);
        m.Set(g.x, g.y, true);
        starts.push_back(s);
        goals.push_back(g);
    }
    int counts[8] = {};
    long long expanded = 0;
    PathTickBudget tick(1 << 30);
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < searches; ++i) {
        const PathResult r = pf.FindPath(m, starts[static_cast<std::size_t>(i)], goals[static_cast<std::size_t>(i)],
                                         tick, out);
        ++counts[static_cast<int>(r.status)];
        expanded += r.expanded;
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double us = std::chrono::duration<double, std::micro>(t1 - t0).count();
    std::printf("bench %dx%d walls=%d%% dist<=%d searches=%d: %.2f us/search (found=%d unreachable=%d "
                "node_budget=%d trivial=%d) avg_expanded=%.1f; 32 worst-case searches/tick ~= %.1f us\n",
                size, size, wallPercent, maxDist, searches, us / searches, counts[0], counts[2], counts[3],
                counts[1], static_cast<double>(expanded) / searches, 32.0 * us / searches);
}

void BenchWorst() {  // every search exhausts the 256-node budget (detour behind a long wall)
    const int size = 4096;
    Grid m(size, size, true);
    for (int y = 0; y < size - 1; ++y) m.Set(2048, y, false);
    TerrainPathfinder pf;
    std::vector<Cell> out;
    pf.ReservePath(out);
    PathTickBudget tick(1 << 30);
    const int n = 20000;
    int budget = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < n; ++i) {
        const int y = (i * 131) % 3000;
        budget += pf.FindPath(m, Cell{2047, y}, Cell{2049, y}, tick, out).status == PathStatus::NodeBudget;
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double us = std::chrono::duration<double, std::micro>(t1 - t0).count() / n;
    std::printf("bench 4096x4096 worst (all hit 256-node budget=%d/%d): %.2f us/search; 32/tick = %.1f us\n",
                budget, n, us, 32 * us);
}

}  // namespace

int main(int argc, char** argv) {
    const bool bench = argc > 1 && std::strcmp(argv[1], "--bench") == 0;
    TestGolden();
    TestNoCornerCut();
    TestBudgets();
    TestUnreachableAndInvalid();
    TestPlacement();
    TestRandomVsReference();
    TestFuzz();
    if (bench) {
        Bench(100, 30, 20000, 15);
        Bench(4096, 25, 20000, 15);
        Bench(4096, 25, 20000, 60);
        BenchWorst();
    }
    std::printf("terrain_pathfinder_tests: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
