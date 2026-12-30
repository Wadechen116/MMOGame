// Spawn placement rule + startup map validation tests (owner: Claude). Server/World/SpawnPlacement.h.
// Pure: no GameServer, no network, no DB.
#include "../Server/World/CollisionShadow.h"  // CellByte / BuildFormulaGrid (+ SpawnPlacement.h)

#include <cstdio>
#include <string>
#include <vector>

using namespace mmo::world;
namespace tc = TerrainCollision;
namespace pl = mmo::world::placement;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static const std::uint8_t kGrass = CellByte((std::uint8_t)TileType::Grass);
static const std::uint8_t kWall = CellByte((std::uint8_t)TileType::Wall);
static const std::uint8_t kTree = CellByte((std::uint8_t)TileType::Tree);
static const std::uint8_t kWater = CellByte((std::uint8_t)TileType::Water);

struct Builder {
    int W, H;
    std::vector<std::uint8_t> c;
    Builder(int w, int h) : W(w), H(h), c((std::size_t)w * h, kGrass)
    {
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x)
                if (x == 0 || y == 0 || x == W - 1 || y == H - 1) Set(x, y, kWall);
    }
    void Set(int x, int y, std::uint8_t v) { c[(std::size_t)y * W + x] = v; }
    void Box(int x0, int y0, int x1, int y1, std::uint8_t v) { for (int y = y0; y <= y1; ++y) for (int x = x0; x <= x1; ++x) Set(x, y, v); }
    std::shared_ptr<const tc::CollisionGrid> Make() const { return tc::CollisionGrid::Create(1, 1, W, H, c); }
};

static void StandableAndNoMove()
{
    Builder b(12, 12);
    b.Set(5, 5, kTree);
    auto g = b.Make();
    CHECK(g != nullptr);
    // body half-width 0.3125: (4.5,5.5) is standable (0.5 from the tree), (4.7,5.5) overlaps it
    CHECK(pl::Standable(g.get(), 4.5f, 5.5f, tc::kMonster));
    CHECK(pl::Standable(g.get(), 4.6875f, 5.5f, tc::kMonster));   // exactly touching (open interval) = standable
    CHECK(!pl::Standable(g.get(), 4.7f, 5.5f, tc::kMonster));
    CHECK(!pl::Standable(g.get(), 5.5f, 5.5f, tc::kPlayer));
    CHECK(!pl::Standable(g.get(), 0.5f, 5.5f, tc::kPlayer));      // border wall
    // a standable point is never moved, bit for bit
    const auto r = pl::Resolve(g.get(), 3.123f, 7.987f, tc::kPlayer);
    CHECK(r.ok && !r.moved && r.x == 3.123f && r.y == 7.987f && r.visited == 0);
    // no grid = legacy: accepted unchanged
    const auto n = pl::Resolve(nullptr, 5.5f, 5.5f, tc::kPlayer);
    CHECK(n.ok && !n.moved && n.x == 5.5f && n.y == 5.5f);
    CHECK(pl::Standable(nullptr, -100.f, 1e9f, tc::kPlayer));
}

static void NearestAndDeterministic()
{
    Builder b(12, 12);
    b.Set(5, 5, kTree);
    auto g = b.Make();
    // inside the tree, nearer to the east side: east neighbour centre (6.5,5.5)
    auto r = pl::Resolve(g.get(), 5.9f, 5.5f, tc::kMonster);
    CHECK(r.ok && r.moved && r.x == 6.5f && r.y == 5.5f && r.ring == 1);
    // exact centre: 4 equidistant neighbours -> tie-break smallest (y, x) = north (5.5,4.5)
    r = pl::Resolve(g.get(), 5.5f, 5.5f, tc::kMonster);
    CHECK(r.ok && r.moved && r.x == 5.5f && r.y == 4.5f);
    // in a free cell but overlapping the tree (4.8,5.5): own cell centre (ring 0) wins
    r = pl::Resolve(g.get(), 4.8f, 5.5f, tc::kMonster);
    CHECK(r.ok && r.moved && r.ring == 0 && r.x == 4.5f && r.y == 5.5f);
    // determinism: same input -> same output, 1000 times; result always standable
    for (int i = 0; i < 1000; ++i) {
        const float x = 5.0f + (float)(i % 10) / 10.0f, y = 5.0f + (float)(i / 100) / 10.0f;
        const auto a = pl::Resolve(g.get(), x, y, tc::kMonster), c = pl::Resolve(g.get(), x, y, tc::kMonster);
        CHECK(a.ok && a.x == c.x && a.y == c.y && pl::Standable(g.get(), a.x, a.y, tc::kMonster));
    }
    // Euclidean nearest across rings: blocked 3x3 around (5,5) plus a hole... point (4.1,5.5) in the block west edge
    Builder b2(14, 14);
    b2.Box(4, 3, 6, 7, kWater);
    auto g2 = b2.Make();
    r = pl::Resolve(g2.get(), 4.1f, 5.5f, tc::kPlayer);
    CHECK(r.ok && r.moved && r.x == 3.5f && r.y == 5.5f);
    r = pl::Resolve(g2.get(), 5.5f, 3.2f, tc::kPlayer);  // nearer to the north edge
    CHECK(r.ok && r.moved && r.x == 5.5f && r.y == 2.5f);
}

static void EdgeAndFullyBlocked()
{
    Builder b(10, 10);
    auto g = b.Make();
    // on the border wall / outside: moves inward to the nearest interior cell
    auto r = pl::Resolve(g.get(), 0.2f, 0.2f, tc::kPlayer);
    CHECK(r.ok && r.moved && r.x == 1.5f && r.y == 1.5f);
    r = pl::Resolve(g.get(), 9.9f, 4.5f, tc::kPlayer);
    CHECK(r.ok && r.moved && r.x == 8.5f && r.y == 4.5f);
    r = pl::Resolve(g.get(), 1.0f, 1.0f, tc::kPlayer);  // corner point overlapping walls
    CHECK(r.ok && r.moved && r.x == 1.5f && r.y == 1.5f);
    // non-finite input: refused
    r = pl::Resolve(g.get(), std::nanf(""), 4.f, tc::kPlayer);
    CHECK(!r.ok);
    // fully blocked area larger than the bound: fails, point unchanged
    Builder f(80, 80);
    f.Box(1, 1, 78, 78, kTree);
    f.Set(70, 70, kGrass);
    auto gf = f.Make();
    r = pl::Resolve(gf.get(), 10.5f, 10.5f, tc::kMonster, 8);
    CHECK(!r.ok && !r.moved && r.x == 10.5f && r.y == 10.5f);
    CHECK(r.visited == 17u * 17u);  // bounded: rings 0..8 fully visited, nothing more
    // within a larger bound it is found
    r = pl::Resolve(gf.get(), 10.5f, 10.5f, tc::kMonster, 64);
    CHECK(r.ok && r.moved && r.x == 70.5f && r.y == 70.5f && r.ring == 60);
    // whole map blocked: fails within any bound
    Builder all(20, 20);
    all.Box(1, 1, 18, 18, kWater);
    auto ga = all.Make();
    r = pl::Resolve(ga.get(), 10.f, 10.f, tc::kPlayer, 100);
    CHECK(!r.ok);
    // accept() filter skips candidates (safe-zone style)
    r = pl::Resolve(gf.get(), 69.6f, 69.6f, tc::kMonster, 4, [](float x, float) { return x > 100.f; });
    CHECK(!r.ok);
}

static void FormulaMap()
{
    // On the real formula map every point of the 1000x1000 interior resolves within radius 2, deterministic.
    auto g = BuildFormulaGrid(1, 1000, 1000);
    CHECK(g != nullptr);
    int moved = 0, maxRing = 0, bad = 0;
    for (int y = 1; y < 999; y += 7)
        for (int x = 1; x < 999; x += 7) {
            const auto r = pl::Resolve(g.get(), x + 0.37f, y + 0.61f, tc::kMonster);
            if (!r.ok || !pl::Standable(g.get(), r.x, r.y, tc::kMonster)) bad++;
            if (r.moved) moved++;
            if (r.ring > maxRing) maxRing = r.ring;
        }
    CHECK(bad == 0);
    CHECK(moved > 0);
    CHECK(maxRing <= 2);
    std::printf("formula map sample: moved=%d maxRing=%d\n", moved, maxRing);
}

static void Validation()
{
    // good config on the formula map: OK
    auto g = BuildFormulaGrid(1, 1000, 1000);
    pl::NamedPoint anchor{ "respawn", 50.f, 50.f, tc::kPlayer, false };
    std::vector<pl::NamedPoint> pts = { { "start", 50.f, 50.f, tc::kPlayer, true }, { "portal 201 arrival", 880.f, 504.f, tc::kPlayer, true } };
    std::vector<pl::RectReq> rects = { { "portal 101 source", 900.f, 500.f, 908.f, 508.f } };
    std::vector<pl::NamedPoint> spawns = { { "m1", 30.5f, 30.5f, tc::kMonster, false }, { "m2", 50.5f /*tree?*/, 30.5f, tc::kMonster, false } };
    auto rep = pl::ValidateMap(g.get(), anchor, pts, spawns, rects);
    CHECK(rep.Ok());
    CHECK(rep.points == 5 && rep.unresolvable == 0 && rep.leashChecked == 2 && rep.components >= 1);
    CHECK(rep.mainRegionCells > 900000);

    // BAD config 1: a portal arrival inside a fully blocked lake (no standable cell within the bound) -> violation
    Builder b(100, 100);
    b.Box(40, 40, 99 - 1, 99 - 1, kWater);  // south-east lake to the border
    auto gb = b.Make();
    pl::ValidationConfig cfg;
    cfg.maxRadius = 8;
    std::vector<pl::NamedPoint> bad = { { "portal 9 arrival", 80.f, 80.f, tc::kPlayer, true } };
    rep = pl::ValidateMap(gb.get(), { "respawn", 10.5f, 10.5f, tc::kPlayer, false }, bad, {}, {}, cfg);
    CHECK(!rep.Ok() && rep.unresolvable == 1 && rep.violations.size() == 1);

    // BAD config 2: spawn walled into a 2x2 pocket (resolvable, but cannot reach its leash area) and a portal
    // arrival on an island not connected to the respawn region, and a source rect fully in water.
    Builder c(60, 60);
    c.Box(19, 19, 22, 22, kWall);  // pocket interior (20..21) reopened below
    c.Box(20, 20, 21, 21, kGrass);
    c.Box(39, 39, 45, 45, kWater);
    c.Set(42, 42, kGrass);          // 1-cell island
    c.Box(50, 5, 55, 10, kWater);
    auto gc = c.Make();
    std::vector<pl::NamedPoint> p2 = { { "portal 7 arrival", 42.5f, 42.5f, tc::kPlayer, true } };
    std::vector<pl::NamedPoint> s2 = { { "monster 3 spawn", 20.5f, 20.5f, tc::kMonster, false } };
    std::vector<pl::RectReq> r2 = { { "portal 8 source", 51.f, 6.f, 54.f, 9.f } };
    rep = pl::ValidateMap(gc.get(), { "respawn", 5.5f, 5.5f, tc::kPlayer, false }, p2, s2, r2);
    CHECK(!rep.Ok());
    CHECK(rep.regionViolations == 1 && rep.leashViolations == 1 && rep.rectViolations == 1 && rep.unresolvable == 0);
    CHECK(rep.violations.size() == 3);
    for (const auto& v : rep.violations) std::printf("expected violation: %s\n", v.c_str());

    // no grid: skipped, Ok
    rep = pl::ValidateMap(nullptr, anchor, pts, spawns, rects);
    CHECK(rep.skipped && rep.Ok());
}

// Codex review of cb58dc1 (build-reports/continuous-20261229/spawn-review), exact counterexamples.
static void ReviewRegressions()
{
    // SPAWN-TIE-2: map blocked-12, free cells (6,5) and (3,5); both centres are 1.5 from (5,5.5), (3,5) is in a later
    // ring but wins the y-then-x tie-break.
    {
        std::vector<std::uint8_t> cells(12 * 12, (std::uint8_t)(tc::kPlayer | tc::kMonster));
        cells[5 * 12 + 6] = 0;
        cells[5 * 12 + 3] = 0;
        auto g = tc::CollisionGrid::Create(1, 1, 12, 12, cells);
        CHECK(g != nullptr);
        auto r = pl::Resolve(g.get(), 5.f, 5.5f, tc::kPlayer, 2);
        CHECK(r.ok && r.moved && r.x == 3.5f && r.y == 5.5f && r.ring == 2);
        r = pl::Resolve(g.get(), 5.f, 5.5f, tc::kPlayer);
        CHECK(r.ok && r.moved && r.x == 3.5f && r.y == 5.5f);
    }
    // SPAWN-PORTAL-1: formula map 100, incoming target (17.5,4.5) resolves to (17.5,3.5), which is inside the outgoing
    // portal source rect [17.4,17.6)x[3.4,3.6).
    {
        auto g = BuildFormulaGrid(1, 100, 100);
        CHECK(g != nullptr);
        const auto plain = pl::Resolve(g.get(), 17.5f, 4.5f, tc::kPlayer);
        CHECK(plain.ok && plain.moved && plain.x == 17.5f && plain.y == 3.5f);  // the counterexample still exists
        const std::vector<pl::RectReq> rects = { { "portal 2 source", 17.4f, 3.4f, 17.6f, 3.6f } };
        CHECK(pl::InAnyRect(rects, plain.x, plain.y));
        CHECK(!pl::InAnyRect(rects, 17.6f, 3.5f) && pl::InAnyRect(rects, 17.4f, 3.4f));  // half-open like PortalDef
        // runtime path (GameServer::PlacePlayer): g_portalSourceRects + PlaceOrKeep with the same filter
        const auto savedGrid = g_placementGrid;
        const auto savedRects = pl::g_portalSourceRects;
        const auto savedStats = pl::g_stats;
        g_placementGrid = g;
        pl::g_portalSourceRects = rects;
        const auto rt = PlaceOrKeep(17.5f, 4.5f, tc::kPlayer,
            [&](float cx, float cy) { return !pl::InAnyRect(pl::g_portalSourceRects, cx, cy); });
        CHECK(rt.ok && rt.moved && !pl::InAnyRect(rects, rt.x, rt.y) && pl::Standable(g.get(), rt.x, rt.y, tc::kPlayer));
        CHECK(!(rt.x == 17.5f && rt.y == 3.5f));
        g_placementGrid = savedGrid;
        pl::g_portalSourceRects = savedRects;
        pl::g_stats = savedStats;
        // validation: the arrival resolves to the next candidate outside every portal rect, no violation
        const pl::NamedPoint anchor{ "respawn point", 50.f, 50.f, tc::kPlayer, false };
        std::vector<pl::NamedPoint> pts = { { "portal 1 arrival", 17.5f, 4.5f, tc::kPlayer, true } };
        auto rep = pl::ValidateMap(g.get(), anchor, pts, {}, rects);
        CHECK(rep.Ok() && rep.portalTargetViolations == 0 && rep.resolved == 1 && rep.unresolvable == 0);
        // a configured player point inside a portal rect is a violation (strict refuses)
        std::vector<pl::NamedPoint> inside = { { "portal 1 arrival", 17.5f, 3.5f, tc::kPlayer, true } };
        rep = pl::ValidateMap(g.get(), anchor, inside, {}, rects);
        CHECK(!rep.Ok() && rep.portalTargetViolations == 1);
        // monster spawns are not portal-filtered
        std::vector<pl::NamedPoint> mon = { { "monster 1 spawn", 17.5f, 4.5f, tc::kMonster, false } };
        rep = pl::ValidateMap(g.get(), anchor, {}, mon, rects);
        CHECK(rep.portalTargetViolations == 0 && rep.unresolvable == 0);
    }
    // No standable candidate outside every portal rect within the bound -> unresolvable (strict fails), never a point
    // inside the portal.
    {
        Builder b(20, 20);
        b.Box(1, 1, 18, 18, kWater);
        b.Set(10, 10, kGrass);  // the only standable cell, covered by a portal source rect
        auto g = b.Make();
        const std::vector<pl::RectReq> rects = { { "portal 5 source", 10.f, 10.f, 11.f, 11.f } };
        auto r = pl::Resolve(g.get(), 12.5f, 10.5f, tc::kPlayer, 4,
            [&](float cx, float cy) { return !pl::InAnyRect(rects, cx, cy); });
        CHECK(!r.ok && !r.moved);
        pl::ValidationConfig cfg;
        cfg.maxRadius = 4;
        std::vector<pl::NamedPoint> pts = { { "portal 1 arrival", 12.5f, 10.5f, tc::kPlayer, true } };
        auto rep = pl::ValidateMap(g.get(), { "respawn point", 10.5f, 10.5f, tc::kPlayer, false }, pts, {}, rects, cfg);
        CHECK(!rep.Ok() && rep.unresolvable >= 1);
    }
}

// spawnres residuals: ResolveAvoiding (standable-but-in-rect is moved), PlacePlayerPoint outcomes, bounded log.
static void AvoidingAndPlayerPolicy()
{
    Builder b(16, 16);
    b.Box(3, 3, 5, 5, kWall);  // blocked block
    auto g = b.Make();
    CHECK(g != nullptr);
    std::vector<pl::RectReq> rects{ { "p", 8.f, 8.f, 11.f, 11.f } };  // [8,11) x [8,11)
    // standable, outside every rect: kept bit for bit
    auto r = pl::ResolveAvoiding(g.get(), rects, 12.25f, 2.75f);
    CHECK(r.ok && !r.moved && r.x == 12.25f && r.y == 2.75f);
    // standable but INSIDE the rect: plain Resolve keeps it, ResolveAvoiding moves it out (nearest, outside)
    auto plain = pl::Resolve(g.get(), 9.5f, 9.5f, tc::kPlayer);
    CHECK(plain.ok && !plain.moved);
    r = pl::ResolveAvoiding(g.get(), rects, 9.5f, 9.5f);
    CHECK(r.ok && r.moved && !pl::InAnyRect(rects, r.x, r.y) && pl::Standable(g.get(), r.x, r.y, tc::kPlayer));
    CHECK(r.x == 9.5f && r.y == 7.5f);  // distance 2 ties (9.5,7.5),(7.5,9.5),(11.5,9.5),(9.5,11.5): smallest y wins
    // half-open edges: x1/y1 are outside
    r = pl::ResolveAvoiding(g.get(), rects, 11.0f, 9.5f);
    CHECK(r.ok && !r.moved);
    r = pl::ResolveAvoiding(g.get(), rects, 8.0f, 9.5f);
    CHECK(r.ok && r.moved && !pl::InAnyRect(rects, r.x, r.y));
    // blocked: nearest standable outside rects
    r = pl::ResolveAvoiding(g.get(), rects, 4.5f, 4.5f);
    CHECK(r.ok && r.moved && pl::Standable(g.get(), r.x, r.y, tc::kPlayer) && !pl::InAnyRect(rects, r.x, r.y));
    // no grid: legacy keep
    r = pl::ResolveAvoiding(nullptr, rects, 9.5f, 9.5f);
    CHECK(r.ok && !r.moved && r.x == 9.5f);
    // bound 0 inside rect: unresolvable
    r = pl::ResolveAvoiding(g.get(), rects, 9.5f, 9.5f, tc::kPlayer, 0);
    CHECK(!r.ok && r.x == 9.5f && r.y == 9.5f);

    // PlacePlayerPoint: Kept / Moved / Fallback / Failed
    auto pp = pl::PlacePlayerPoint(g.get(), rects, 12.5f, 12.5f, 2.f, 2.f);
    CHECK(pp.kind == pl::PlayerPlace::Kept && pp.x == 12.5f && pp.y == 12.5f);
    pp = pl::PlacePlayerPoint(g.get(), rects, 9.5f, 9.5f, 2.f, 2.f);
    CHECK(pp.kind == pl::PlayerPlace::Moved && !pl::InAnyRect(rects, pp.x, pp.y));
    // a map with a whole blocked area larger than the bound: use a fully walled grid region
    Builder w(80, 80);
    w.Box(1, 1, 78, 60, kWall);  // rows 1..60 blocked; row 61+ walkable
    auto gw = w.Make();
    CHECK(gw != nullptr);
    std::vector<pl::RectReq> none;
    pp = pl::PlacePlayerPoint(gw.get(), none, 40.5f, 10.5f, 40.5f, 70.5f);  // 50+ cells from walkable: fallback
    CHECK(pp.kind == pl::PlayerPlace::Fallback && pp.x == 40.5f && pp.y == 70.5f);
    pp = pl::PlacePlayerPoint(gw.get(), none, 40.5f, 10.5f, 20.5f, 10.5f);  // fallback also deep inside: Failed
    CHECK(pp.kind == pl::PlayerPlace::Failed && pp.x == 20.5f && pp.y == 10.5f);
    // fallback inside a rect is itself moved out
    std::vector<pl::RectReq> fr{ { "f", 40.f, 70.f, 41.f, 71.f } };
    pp = pl::PlacePlayerPoint(gw.get(), fr, 40.5f, 10.5f, 40.5f, 70.5f);
    CHECK(pp.kind == pl::PlayerPlace::Fallback && !pl::InAnyRect(fr, pp.x, pp.y) && pl::Standable(gw.get(), pp.x, pp.y, tc::kPlayer));
    CHECK(std::string(pl::PlayerPlaceName(pl::PlayerPlace::Failed)) == "failed");

    // bounded failure log
    pl::g_failureLogLines = 0;
    for (int i = 0; i < 100; ++i) pl::LogFailure("test", 1.f, 1.f, "kept");
    CHECK(pl::g_failureLogLines == pl::kFailureLogLimit);
    pl::g_failureLogLines = 0;
}

int main()
{
    StandableAndNoMove();
    NearestAndDeterministic();
    EdgeAndFullyBlocked();
    FormulaMap();
    Validation();
    ReviewRegressions();
    AvoidingAndPlayerPolicy();
    std::printf("spawn_placement_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
