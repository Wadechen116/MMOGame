// Lane edin: server adoption of the canonical map-3 Edinburgh Castle City layout (Shared/EdinburghCityLayout.h, Codex).
// Proves on the server's own grid builder (Server/World/CollisionShadow.h MapTile / BuildFormulaGrid, the source of the
// collision, pathing and spawn-placement grids): map 3 @200x200 == TileAt for all 40000 tiles; moat and wall tiles block,
// the 4 bridges and 4 gates pass; NPC anchors, spawn, portal areas and arrival anchors are standable and BFS-reachable
// from the spawn; A* paths never step on (or cut a corner of) moat water; maps 1/2 (and map 3 at other sizes) stay
// byte-identical to the pre-lane inline SendMapData formula. Built twice: the EDIN_MUTANT_LAYOUT_ANY_MAP variant applies
// the layout to map 1 and must FAIL (WILL_FAIL). Exit 0 = all passed.
#include "../Server/World/CollisionShadow.h"

#include <cstdio>
#include <queue>
#include <vector>

namespace el = EdinburghCityLayout;
namespace tc = TerrainCollision;
using namespace mmo::world;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

// Verbatim copy of GameServer::SendMapData's inline formula at base ad4fe9f (the "before" bytes).
static std::uint8_t Golden(int x, int y, int W, int H)
{
    if (x == 0 || y == 0 || x == W - 1 || y == H - 1) return (std::uint8_t)TileType::Wall;
    if (x % 20 == 0 || y % 20 == 0) return (std::uint8_t)TileType::Path;
    if ((x * 7 + y * 13) % 37 == 0) return (std::uint8_t)TileType::Tree;
    if ((x * 11 + y * 17) % 53 == 0) return (std::uint8_t)TileType::Rock;
    if ((x * 3 + y * 5) % 71 == 0) return (std::uint8_t)TileType::Water;
    return (std::uint8_t)TileType::Grass;
}

static bool Free(const tc::CollisionGrid& g, int x, int y, std::uint8_t mask = tc::kPlayer)
{
    return x >= 0 && y >= 0 && x < (int)g.Width() && y < (int)g.Height() && !g.Blocked(x, y, mask);
}
static bool IsMoatWater(int x, int y)
{
    return el::MoatOuter.Contains(x, y) && !el::Island.Contains(x, y) && !el::OnBridge(x, y);
}

static void LegacyMapsUnchanged()
{
    for (std::uint32_t map : { 1u, 2u, 3u }) {
        for (int W : { 100, 200, 256 }) {
            if (map == 3 && W == 200) continue;  // the one adopted case
            long tileDiff = 0, cellDiff = 0;
            auto g = BuildFormulaGrid(map, W, W);
            CHECK(g != nullptr);
            for (int y = 0; y < W; ++y)
                for (int x = 0; x < W; ++x) {
                    const auto gold = Golden(x, y, W, W);
                    if (MapTile(map, x, y, W, W) != gold || FormulaTile(x, y, W, W) != gold) ++tileDiff;
                    if (g && g->Blocked(x, y, tc::kPlayer) != ((CellByte(gold) & tc::kPlayer) != 0)) ++cellDiff;
                }
            std::printf("map %u %dx%d: %ld tile / %ld collision differences vs legacy formula\n", map, W, W, tileDiff, cellDiff);
            CHECK(tileDiff == 0 && cellDiff == 0);
            CHECK(!UsesEdinburghLayout(map, W, W));
        }
    }
}

static void Map3Layout()
{
    CHECK(UsesEdinburghLayout(3, 200, 200));
    CHECK(!UsesEdinburghLayout(3, 200, 199) && !UsesEdinburghLayout(3, 199, 200));
    auto gp = BuildFormulaGrid(3, 200, 200);
    CHECK(gp != nullptr);
    if (!gp) return;
    const auto& g = *gp;
    long tiles = 0, mismatches = 0, flagMismatch = 0;
    for (int y = 0; y < 200; ++y)
        for (int x = 0; x < 200; ++x) {
            ++tiles;
            const auto t = (std::uint8_t)el::TileAt(x, y);
            if (MapTile(3, x, y, 200, 200) != t) ++mismatches;
            if (g.Blocked(x, y, tc::kPlayer) != !el::Walkable(el::TileAt(x, y))) ++flagMismatch;
        }
    std::printf("map 3 200x200: %ld tiles, %ld TileAt mismatches, %ld walkability mismatches\n", tiles, mismatches, flagMismatch);
    CHECK(tiles == 40000 && mismatches == 0 && flagMismatch == 0);

    // Moat water and masonry walls block players and monsters; bridges and gates pass.
    long moat = 0, moatOpen = 0, wall = 0, wallOpen = 0, bridge = 0, bridgeBlocked = 0, gate = 0, gateBlocked = 0;
    for (int y = 0; y < 200; ++y)
        for (int x = 0; x < 200; ++x) {
            if (IsMoatWater(x, y)) { ++moat; if (Free(g, x, y) || Free(g, x, y, tc::kMonster)) ++moatOpen; }
            if (el::OnWall(x, y) && !el::OnGate(x, y)) { ++wall; if (Free(g, x, y) || Free(g, x, y, tc::kMonster)) ++wallOpen; }
            if (el::OnBridge(x, y)) { ++bridge; if (!Free(g, x, y)) ++bridgeBlocked; }
            if (el::OnGate(x, y)) { ++gate; if (!Free(g, x, y)) ++gateBlocked; }
        }
    std::printf("moat %ld (open %ld), wall %ld (open %ld), bridge %ld (blocked %ld), gate %ld (blocked %ld)\n",
        moat, moatOpen, wall, wallOpen, bridge, bridgeBlocked, gate, gateBlocked);
    CHECK(moat > 900 && moatOpen == 0);
    CHECK(wall > 150 && wallOpen == 0);
    CHECK(bridge >= 4 * 25 && bridgeBlocked == 0);
    CHECK(gate == 4 * 5 && gateBlocked == 0);
    for (const auto& b : el::Bridges) CHECK(Free(g, (b.left + b.right) / 2, (b.top + b.bottom) / 2));

    // BFS from the spawn (safe-zone centre (50,50) = plaza) over player-standable cells.
    const el::Point spawn{ 50, 50 };
    CHECK(spawn.x == el::Plaza.x && spawn.y == el::Plaza.y);
    CHECK(Free(g, spawn.x, spawn.y));
    std::vector<char> seen(200 * 200, 0);
    std::queue<el::Point> q;
    q.push(spawn);
    seen[spawn.y * 200 + spawn.x] = 1;
    long reached = 0;
    while (!q.empty()) {
        const auto p = q.front();
        q.pop();
        ++reached;
        const int d[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
        for (auto& v : d) {
            const int nx = p.x + v[0], ny = p.y + v[1];
            if (Free(g, nx, ny) && !seen[ny * 200 + nx]) { seen[ny * 200 + nx] = 1; q.push({ nx, ny }); }
        }
    }
    std::printf("BFS from spawn reached %ld cells\n", reached);
    auto reachable = [&](int x, int y) { return Free(g, x, y) && seen[y * 200 + x] != 0; };
    int npcOk = 0;
    for (const auto& n : el::ExistingNpcAnchors) if (reachable(n.position.x, n.position.y)) ++npcOk;
    CHECK(npcOk == 10);
    long portalCells = 0, portalOk = 0;
    for (const auto& r : el::ExistingPortalAreas)
        for (int y = r.top; y < r.bottom; ++y)
            for (int x = r.left; x < r.right; ++x) { ++portalCells; if (reachable(x, y)) ++portalOk; }
    CHECK(portalCells > 0 && portalOk == portalCells);
    for (const auto& a : el::ExistingArrivalAnchors) CHECK(reachable(a.x, a.y));
    // Nothing inside the island is reachable except through a bridge: walls/moat seal it.
    CHECK(!reachable(el::MoatOuter.left, el::MoatOuter.top + 1));

    // A* (server monster pathfinder) from outside to the plaza and NPCs never touches moat water.
    TerrainPassability pass(tc::CollisionView{ gp });
    TerrainPathfinder pf(200000);
    std::vector<Cell> path;
    pf.ReservePath(path);
    const Cell starts[] = { { 10, 10 }, { 14, 50 }, { 94, 50 }, { 50, 10 }, { 50, 90 }, { 189, 189 }, { 10, 90 } };
    std::vector<Cell> goals = { { 50, 50 } };
    for (const auto& n : el::ExistingNpcAnchors) goals.push_back({ n.position.x, n.position.y });
    int found = 0, crossings = 0, usedBridge = 0, searches = 0;
    for (const auto& s : starts)
        for (const auto& goal : goals) {
            PathTickBudget tick(1, 1 << 30);
            const auto r = pf.FindPath(pass, s, goal, tick, path);
            ++searches;
            if (r.status != PathStatus::Found) continue;
            ++found;
            bool bridgeSeen = false;
            for (std::size_t i = 0; i < path.size(); ++i) {
                const auto& c = path[i];
                if (IsMoatWater(c.x, c.y) || !Free(g, c.x, c.y)) ++crossings;
                if (el::OnBridge(c.x, c.y)) bridgeSeen = true;
                if (i > 0) {  // a diagonal step must not cut a water corner
                    const auto& p = path[i - 1];
                    if (IsMoatWater(p.x, c.y) || IsMoatWater(c.x, p.y)) ++crossings;
                }
            }
            if (bridgeSeen) ++usedBridge;
        }
    std::printf("A*: %d/%d found, %d moat crossings, %d via a bridge\n", found, searches, crossings, usedBridge);
    CHECK(found == searches && crossings == 0 && usedBridge == searches);
}

int main()
{
    LegacyMapsUnchanged();
    Map3Layout();
    std::printf("edinburgh_server_layout_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
