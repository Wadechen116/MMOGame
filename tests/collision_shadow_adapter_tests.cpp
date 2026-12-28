// Collision shadow-mode server bridge tests (owner: Claude). Server/World/CollisionShadow.h:
// TerrainPassability (A* adapter, Walkable = CanStand at the cell centre, monster mask), formula grid, mode parsing,
// shadow verdict/classification on a known wall, bounded statistics. Pure: no GameServer, no network, no DB.
#include "../Server/World/CollisionShadow.h"

#include <cstdio>
#include <vector>

using namespace mmo::world;
namespace tc = TerrainCollision;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

// 10x10: border Wall; wall column x=5, y=1..7 (gap at y=8); Water at (2,8); Tree at (7,2).
static std::shared_ptr<const tc::CollisionGrid> TestGrid()
{
    const int W = 10, H = 10;
    std::vector<std::uint8_t> c((std::size_t)W * H, CellByte((std::uint8_t)TileType::Grass));
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            if (x == 0 || y == 0 || x == W - 1 || y == H - 1) c[(std::size_t)y * W + x] = CellByte((std::uint8_t)TileType::Wall);
    for (int y = 1; y <= 7; ++y) c[(std::size_t)y * W + 5] = CellByte((std::uint8_t)TileType::Wall);
    c[(std::size_t)8 * W + 2] = CellByte((std::uint8_t)TileType::Water);
    c[(std::size_t)2 * W + 7] = CellByte((std::uint8_t)TileType::Tree);
    return tc::CollisionGrid::Create(1, 1, W, H, std::move(c));
}

static void ModeAndProfile()
{
    CollisionMode m = CollisionMode::Shadow;
    CHECK(ParseCollisionMode("off", m) && m == CollisionMode::Off);
    CHECK(ParseCollisionMode("shadow", m) && m == CollisionMode::Shadow);
    CHECK(!ParseCollisionMode("enforce", m) && m == CollisionMode::Shadow);  // not implemented: refused, unchanged
    CHECK(!ParseCollisionMode("Shadow", m));
    CHECK(!ParseCollisionMode("", m));
    CHECK(!ParseCollisionMode(nullptr, m));
    // v1 ground profile: water blocks both bodies (user decision) but not sight; tree/rock/wall block all three.
    CHECK(CellByte((std::uint8_t)TileType::Water) == (2 | tc::kPlayer | tc::kMonster));
    CHECK(CellByte((std::uint8_t)TileType::Wall) == (6 | tc::kPlayer | tc::kMonster | tc::kSight));
    CHECK(CellByte((std::uint8_t)TileType::Tree) == (3 | tc::kPlayer | tc::kMonster | tc::kSight));
    CHECK(CellByte((std::uint8_t)TileType::Rock) == (4 | tc::kPlayer | tc::kMonster | tc::kSight));
    CHECK(CellByte((std::uint8_t)TileType::Grass) == 1);
    CHECK(CellByte((std::uint8_t)TileType::Path) == 5);
    // formula grid: same formula as SendMapData; valid for 100 and 4096, refused for 4097 / 0
    auto g = BuildFormulaGrid(1, 100, 100);
    CHECK(g != nullptr);
    if (g) {
        CHECK(g->Width() == 100 && g->Height() == 100 && g->Map() == 1 && g->Revision() == 1);
        CHECK(g->Blocked(0, 50, tc::kPlayer) && g->Blocked(99, 50, tc::kMonster));
        int mismatches = 0;
        for (int y = 0; y < 100; ++y)
            for (int x = 0; x < 100; ++x)
                if (g->Blocked(x, y, tc::kPlayer) != ((CellByte(FormulaTile(x, y, 100, 100)) & tc::kPlayer) != 0)) mismatches++;
        CHECK(mismatches == 0);
    }
    CHECK(BuildFormulaGrid(1, 4097, 4097) == nullptr);
    CHECK(BuildFormulaGrid(1, 0, 0) == nullptr);
    CHECK(BuildFormulaGrid(0, 100, 100) == nullptr);
    CHECK(BuildFormulaGrid(1, 4096, 4096) != nullptr);
}

static void Adapter()
{
    auto grid = TestGrid();
    CHECK(grid != nullptr);
    if (!grid) return;
    TerrainPassability pass(tc::CollisionView{ grid });
    CHECK(pass.Width() == 10 && pass.Height() == 10);
    // out of range -> false; border/wall/water/tree -> false; grass -> true
    CHECK(!pass.Walkable(-1, 3) && !pass.Walkable(3, -1) && !pass.Walkable(10, 3) && !pass.Walkable(3, 10));
    CHECK(!pass.Walkable(0, 0) && !pass.Walkable(5, 3) && !pass.Walkable(2, 8) && !pass.Walkable(7, 2));
    CHECK(pass.Walkable(1, 1) && pass.Walkable(4, 4) && pass.Walkable(5, 8));
    // Walkable must equal the pathfinder's own body test at the cell centre (R = 20/64 < 32/64)
    int diff = 0;
    for (int y = -1; y <= 10; ++y)
        for (int x = -1; x <= 10; ++x)
            if (pass.Walkable(x, y) != BodyFitsAtCellCentre(pass, { x, y })) diff++;
    CHECK(diff == 0);
    // a null view is an empty, fully blocked grid
    TerrainPassability none(tc::CollisionView{});
    CHECK(none.Width() == 0 && none.Height() == 0 && !none.Walkable(0, 0));

    // A*: around the wall column through the gap at y=8 (water at (2,8) is avoided); never through x=5, y<=7
    TerrainPathfinder pf;
    std::vector<Cell> path;
    pf.ReservePath(path);
    PathTickBudget budget;
    auto r = pf.FindPath(pass, { 3, 3 }, { 7, 3 }, budget, path);
    CHECK(r.status == PathStatus::Found);
    bool crossesWall = false, entersWater = false;
    for (const Cell& c : path) {
        if (c.x == 5 && c.y <= 7) crossesWall = true;
        if (c.x == 2 && c.y == 8) entersWater = true;
    }
    CHECK(!crossesWall && !entersWater);
    CHECK(!path.empty() && path.front() == (Cell{ 3, 3 }) && path.back() == (Cell{ 7, 3 }));
    CHECK(DirectLineBlocked(pass, { 3, 3 }, { 7, 3 }));
    CHECK(!DirectLineBlocked(pass, { 1, 1 }, { 4, 4 }));
    // goal in water / wall -> InvalidGoal; start in wall -> InvalidStart
    budget.Reset();
    CHECK(pf.FindPath(pass, { 3, 3 }, { 2, 8 }, budget, path).status == PathStatus::InvalidGoal);
    CHECK(pf.FindPath(pass, { 5, 3 }, { 3, 3 }, budget, path).status == PathStatus::InvalidStart);
}

// Shadow verdict on a known wall: the legacy move is accepted (and stays so), the solver reports a disagreement.
static void ShadowVerdictOnWall()
{
    auto grid = TestGrid();
    if (!grid) { CHECK(false); return; }
    const tc::CollisionView view{ grid };
    CollisionShadowStats st;
    MovementRules::Budget budget;
    budget.updatedAt = 1000;
    budget.distance = 0;
    // body at x=4.5 (cell 4), wall column starts at x=5; move +0.75 tile with speed 3 (credit 0.75)
    const float x = 4.5f, y = 3.5f;
    const auto v = EvaluateShadowMove(view, st, budget, x, y, 5.25f, 3.5f, 1250, 100, 3.0f, 0.5f, 0.5f, 9.5f, 9.5f);
    CHECK(v.evaluated && v.accepted);           // the solver also moves, but stops before the wall face
    CHECK(v.x < 5.0f - 20.0f / 64 + 1e-6f);     // body edge never past x=5
    CHECK(budget.distance == 0 && budget.updatedAt == 1000);  // caller's budget untouched (copied)
    MovementRules::Budget legacy = budget;
    float lx = x, ly = y;
    const bool ok = MovementRules::Move(legacy, lx, ly, 5.25f, 3.5f, 1250, 100, 3.0f, 0.5f, 0.5f, 9.5f, 9.5f);
    CHECK(ok && lx == 5.25f);                   // legacy walks into the wall cell
    ClassifyShadowMove(st, v, 7, ok, lx, ly, x, y);
    CHECK(st.evaluated == 1 && st.terrainHit == 1);
    CHECK(st.disagree[CollisionShadowStats::WouldClip] == 1 && st.Disagreements() == 1);
    CHECK(st.recentCount == 1 && st.recent[0].session == 7 && st.recent[0].cellX == 5 && st.recent[0].cellY == 3);

    // start inside the wall (legacy already there): would_block with InvalidStart
    const auto v2 = EvaluateShadowMove(view, st, budget, 5.5f, 3.5f, 5.5f, 4.0f, 1250, 100, 3.0f, 0.5f, 0.5f, 9.5f, 9.5f);
    CHECK(!v2.accepted && v2.reason == CollisionMovement::Reason::InvalidStart);
    ClassifyShadowMove(st, v2, 7, true, 5.5f, 4.0f, 5.5f, 3.5f);
    CHECK(st.startBlocked == 1 && st.disagree[CollisionShadowStats::WouldBlock] == 1);

    // non-lattice origin: a coverage GAP (NeedsCanonicalOrigin), never a verdict; only the synthetic cost probe runs
    const auto v3 = EvaluateShadowMove(view, st, budget, 2.3f, 2.3f, 2.8f, 2.3f, 1250, 100, 3.0f, 0.5f, 0.5f, 9.5f, 9.5f);
    ClassifyShadowMove(st, v3, 7, true, 2.8f, 2.3f, 2.3f, 2.3f);
    CHECK(!v3.evaluated && st.gapCanonical == 1 && st.synthEvaluated == 1 && st.agreed == 0 && st.Disagreements() == 2);
    CHECK(st.evaluated == 2 && st.attempted == 3);

    // canonical open ground: agreement (endpoint delta only lattice rounding)
    const auto v5 = EvaluateShadowMove(view, st, budget, 2.25f, 2.25f, 2.8f, 2.25f, 1250, 100, 3.0f, 0.5f, 0.5f, 9.5f, 9.5f);
    float ox = 2.25f, oy = 2.25f;
    MovementRules::Budget b5 = budget;
    const bool ok5 = MovementRules::Move(b5, ox, oy, 2.8f, 2.25f, 1250, 100, 3.0f, 0.5f, 0.5f, 9.5f, 9.5f);
    ClassifyShadowMove(st, v5, 7, ok5, ox, oy, 2.25f, 2.25f);
    CHECK(v5.evaluated && v5.accepted && st.agreed == 1 && st.Disagreements() == 2);

    // dead: both refuse -> agreement
    const auto v4 = EvaluateShadowMove(view, st, budget, 2.5f, 2.5f, 3.0f, 2.5f, 1250, 0, 3.0f, 0.5f, 0.5f, 9.5f, 9.5f);
    ClassifyShadowMove(st, v4, 7, false, 2.5f, 2.5f, 2.5f, 2.5f);
    CHECK(!v4.accepted && st.agreed == 2);

    // null grid: gap, not evaluated
    const auto v6 = EvaluateShadowMove(tc::CollisionView{}, st, budget, 2.5f, 2.5f, 3.0f, 2.5f, 1250, 100, 3.0f, 0.5f, 0.5f, 9.5f, 9.5f);
    CHECK(!v6.evaluated && st.gapMissingGrid == 1);
}

// Quantization tolerance: 2 lattice units without a terrain hit = agreement; with a hit = clip.
static void QuantizationTolerance()
{
    CollisionShadowStats st;
    ShadowVerdict v;
    v.evaluated = true;
    v.accepted = true;
    v.reason = CollisionMovement::Reason::Accepted;
    v.x = 10.0f + 2.0f / 64;
    v.y = 10.0f;
    ClassifyShadowMove(st, v, 1, true, 10.0f, 10.0f, 9.5f, 10.0f);
    CHECK(st.agreed == 1 && st.Disagreements() == 0 && st.legacyAccepted == 1 && st.endpointDeltaUnitsMax == 2);
    v.x = 10.0f + 3.0f / 64;
    ClassifyShadowMove(st, v, 1, true, 10.0f, 10.0f, 9.5f, 10.0f);
    CHECK(st.disagree[CollisionShadowStats::WouldClip] == 1);
    v.x = 10.0f + 2.0f / 64;
    v.terrainHit = true;
    ClassifyShadowMove(st, v, 1, true, 10.0f, 10.0f, 9.5f, 10.0f);
    CHECK(st.disagree[CollisionShadowStats::WouldClip] == 2);
    v.evaluated = false;  // a gap is never compared
    ClassifyShadowMove(st, v, 1, true, 99.0f, 99.0f, 9.5f, 10.0f);
    CHECK(st.Disagreements() == 2 && st.agreed == 1 && st.legacyAccepted == 4);
}

static void BoundedStats()
{
    CollisionShadowStats st;
    CollisionShadowStats::Disagreement d;
    for (std::uint32_t i = 0; i < 5000; ++i) {
        d.session = i;
        d.kind = CollisionShadowStats::WouldBlock;
        st.Record(d);
    }
    CHECK(st.Disagreements() == 5000 && st.recentCount == 5000);
    CHECK(st.recent[(5000 - 1) % CollisionShadowStats::kRecent].session == 4999);
    // first 32 + every 1024th (1024, 2048, 3072, 4096)
    CHECK(st.logged == 32 + 4);
    CHECK(sizeof(st) < 4096);  // fixed size, no per-player growth
    CHECK(st.Json().find("\"would_block\":5000") != std::string::npos);
    st.Reset();
    CHECK(st.Disagreements() == 0 && st.recentCount == 0 && st.logged == 0);
}

int main()
{
    ModeAndProfile();
    Adapter();
    ShadowVerdictOnWall();
    QuantizationTolerance();
    BoundedStats();
    std::printf("collision_shadow_adapter_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
