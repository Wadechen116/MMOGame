// Spawn / placement rule for the map server (owner: Claude). Lane spawn-placement 2026-12-29.
//
// One shared rule: an entity is only ever PLACED (initial spawn, respawn, wander/leash target, player start/restore,
// respawn point, portal arrival, GM spawn/teleport) on a point where TerrainCollision::CanStand holds for its mask
// (body half-width kRadius = 20/64 = 0.3125 tile). A configured point that is not standable is replaced by the centre
// of the NEAREST standable cell (Euclidean distance from the configured point to the cell centre; ties: smaller y,
// then smaller x), searched in Chebyshev rings 0..maxRadius around the point's cell (bounded, deterministic, no RNG).
// No candidate within the bound = failure; startup validation reports it (and refuses to start in strict mode).
//
// Grid source: the same in-memory formula grid as CollisionShadow (= GameServer::SendMapData), set once at startup in
// g_placementGrid. No grid (placement off, or map edge > 4096) = every point is accepted unchanged (legacy behaviour).
// Points that already stand are never moved, so nothing changes for entities that were not on blocked terrain.
#pragma once

#include <CollisionRules.h>  // Shared (Codex): TerrainCollision::CanStand / CollisionGrid

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace mmo::world {

// Set once at startup (before any entity exists), read-only afterwards. Game thread only.
inline std::shared_ptr<const TerrainCollision::CollisionGrid> g_placementGrid;

namespace placement {

constexpr int kDefaultMaxRadius = 32;  // cells; ring search visits at most (2*32+1)^2 = 4225 cells

struct Result {
    bool ok = false;     // the returned point is standable (or there is no grid)
    bool moved = false;  // the configured point was not standable and was replaced
    float x = 0, y = 0;
    int ring = 0;        // Chebyshev ring of the chosen cell (0 = the point's own cell)
    std::uint32_t visited = 0;
};

inline TerrainCollision::Point ToFixed(float x, float y)
{
    return { (std::int64_t)std::llround((double)x * TerrainCollision::kScale),
             (std::int64_t)std::llround((double)y * TerrainCollision::kScale) };
}

inline bool Standable(const TerrainCollision::CollisionGrid* g, float x, float y, std::uint8_t mask)
{
    if (!g) return true;
    if (!std::isfinite(x) || !std::isfinite(y)) return false;
    if (x < -1.0f || y < -1.0f || x > (float)g->Width() + 1.0f || y > (float)g->Height() + 1.0f) return false;
    TerrainCollision::CollisionView v;
    v.grid = std::shared_ptr<const TerrainCollision::CollisionGrid>(std::shared_ptr<const TerrainCollision::CollisionGrid>{}, g);
    return TerrainCollision::CanStand(v, ToFixed(x, y), mask);
}

// The cell centre (cx + 0.5, cy + 0.5) is standable: with radius 0.3125 < 0.5 that is exactly "the cell itself is not
// blocked for mask" (CanStand only tests overlapping cells).
inline bool CellStandable(const TerrainCollision::CollisionGrid& g, std::int64_t cx, std::int64_t cy, std::uint8_t mask)
{
    return !g.Blocked(cx, cy, mask);
}

// accept(x, y): extra caller rule for replacement centres (e.g. "not inside the safe zone"); a rejected centre is
// skipped like a blocked one. It is NOT applied to the configured point itself.
// Ring search core: the nearest accepted standable cell centre (r.x/r.y untouched on failure). g != nullptr.
template <typename Accept>
void SearchRings(const TerrainCollision::CollisionGrid* g, float x, float y, std::uint8_t mask, int maxRadius,
    Accept accept, Result& r)
{
    if (!std::isfinite(x) || !std::isfinite(y) || maxRadius < 0) return;
    const std::int64_t W = g->Width(), H = g->Height();
    std::int64_t cx = (std::int64_t)std::floor(x), cy = (std::int64_t)std::floor(y);
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    if (cx >= W) cx = W - 1;
    if (cy >= H) cy = H - 1;
    bool found = false;
    double best = 0;
    std::int64_t bx = 0, by = 0;
    for (int ring = 0; ring <= maxRadius; ++ring) {
        // Every centre in ring `ring` is at least (ring - 0.5) from any point of the start cell (and further when the
        // point was clamped): once that bound reaches the best distance no later ring can win.
        // Strict >: a centre at exactly the bound may tie the best and still win the (y, x) tie-break (review SPAWN-TIE-2).
        if (found && (double)ring - 0.5 > std::sqrt(best)) break;
        for (std::int64_t yy = cy - ring; yy <= cy + ring; ++yy) {
            if (yy < 0 || yy >= H) continue;
            const bool edgeRow = yy == cy - ring || yy == cy + ring;
            for (std::int64_t xx = cx - ring; xx <= cx + ring; xx += (edgeRow || ring == 0) ? 1 : 2 * ring) {
                if (xx < 0 || xx >= W) continue;
                r.visited++;
                if (!CellStandable(*g, xx, yy, mask)) continue;
                const float px = (float)xx + 0.5f, py = (float)yy + 0.5f;
                if (!accept(px, py)) continue;
                const double dx = (double)px - x, dy = (double)py - y, d = dx * dx + dy * dy;
                // strict <: iteration order is y-major ascending, so ties keep the smaller (y, x)
                if (!found || d < best || (d == best && (yy < by || (yy == by && xx < bx)))) {
                    found = true;
                    best = d;
                    bx = xx;
                    by = yy;
                    r.ring = ring;
                }
            }
        }
    }
    if (!found) return;
    r.ok = true;
    r.moved = true;
    r.x = (float)bx + 0.5f;
    r.y = (float)by + 0.5f;
}

template <typename Accept>
Result Resolve(const TerrainCollision::CollisionGrid* g, float x, float y, std::uint8_t mask, int maxRadius, Accept accept)
{
    Result r;
    r.x = x;
    r.y = y;
    if (!g) { r.ok = true; return r; }
    // A standable point is never moved (accept() only filters REPLACEMENT centres).
    if (Standable(g, x, y, mask)) { r.ok = true; return r; }
    SearchRings(g, x, y, mask, maxRadius, accept, r);
    return r;
}

inline Result Resolve(const TerrainCollision::CollisionGrid* g, float x, float y, std::uint8_t mask,
    int maxRadius = kDefaultMaxRadius)
{
    return Resolve(g, x, y, mask, maxRadius, [](float, float) { return true; });
}

// Counters (process-cumulative, game thread). Reported with the metrics line.
struct Stats {
    std::uint64_t resolved = 0;      // a placement request whose point was not standable and was moved
    std::uint64_t failed = 0;        // no standable cell within the bound (point kept / fallback used)
    std::uint64_t stepRefused = 0;   // monster step refused because its end point is not standable
    std::uint64_t stepSlid = 0;      // monster step replaced by its x-only or y-only part
    std::uint64_t inPortal = 0;      // a player placement whose final point lies in a portal source rect (must stay 0)
};
inline Stats g_stats;

// ---------------- Startup validation ----------------

struct NamedPoint {
    std::string name;  // e.g. "respawn", "portal 101 arrival", "monster 7 spawn"
    float x = 0, y = 0;
    std::uint8_t mask = TerrainCollision::kPlayer;
    bool needsMainRegion = false;  // must be in the same walkable component as the respawn point (portals, start)
};
struct RectReq {  // a portal source rect on this map: must contain a standable cell of the main region
    std::string name;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    // Same half-open test as PortalDef::Contains (PortalTable TargetInPortal / trigger lookup).
    bool Contains(float x, float y) const { return x >= x0 && x < x1 && y >= y0 && y < y1; }
};

inline bool InAnyRect(const std::vector<RectReq>& rects, float x, float y)
{
    for (const auto& r : rects)
        if (r.Contains(x, y)) return true;
    return false;
}

// Portal source rects of THIS map (set once by GameServer::LoadPortals, game thread, read-only afterwards). A player
// placement that has to move a point never picks a centre inside one (review SPAWN-PORTAL-1: a moved portal arrival
// must still satisfy TargetInPortal, else the arrival can chain into the next portal).
inline std::vector<RectReq> g_portalSourceRects;

// Player placement that must also avoid portal source rects (spawnres residuals 1-3). Unlike Resolve, a point that
// is standable but lies INSIDE a rect is not kept: it is moved to the nearest standable centre outside every rect
// (same ring search, same tie-break). No grid = legacy: the point is kept unchanged (ok).
inline Result ResolveAvoiding(const TerrainCollision::CollisionGrid* g, const std::vector<RectReq>& rects, float x,
    float y, std::uint8_t mask = TerrainCollision::kPlayer, int maxRadius = kDefaultMaxRadius)
{
    Result r;
    r.x = x;
    r.y = y;
    if (!g) { r.ok = true; return r; }
    if (Standable(g, x, y, mask) && !InAnyRect(rects, x, y)) { r.ok = true; return r; }
    SearchRings(g, x, y, mask, maxRadius, [&](float cx, float cy) { return !InAnyRect(rects, cx, cy); }, r);
    return r;
}

// Explicit outcome of a player placement with a fallback anchor (the map's validated respawn / safe start).
enum class PlayerPlace : std::uint8_t {
    Kept,      // the requested point is standable and outside every portal source rect
    Moved,     // replaced by the nearest such cell
    Fallback,  // unresolvable: the fallback anchor (itself resolved the same way) is used
    Failed     // neither the point nor the fallback anchor resolves: caller must refuse or use the raw anchor + log
};
struct PlayerPlacement {
    PlayerPlace kind = PlayerPlace::Failed;
    float x = 0, y = 0;
};
inline PlayerPlacement PlacePlayerPoint(const TerrainCollision::CollisionGrid* g, const std::vector<RectReq>& rects,
    float x, float y, float fallbackX, float fallbackY)
{
    PlayerPlacement out;
    const Result r = ResolveAvoiding(g, rects, x, y);
    if (r.ok) {
        out.kind = r.moved ? PlayerPlace::Moved : PlayerPlace::Kept;
        out.x = r.x;
        out.y = r.y;
        return out;
    }
    const Result f = ResolveAvoiding(g, rects, fallbackX, fallbackY);
    out.kind = f.ok ? PlayerPlace::Fallback : PlayerPlace::Failed;
    out.x = f.ok ? f.x : fallbackX;
    out.y = f.ok ? f.y : fallbackY;
    return out;
}
inline const char* PlayerPlaceName(PlayerPlace k)
{
    switch (k) {
    case PlayerPlace::Kept: return "kept";
    case PlayerPlace::Moved: return "moved";
    case PlayerPlace::Fallback: return "fallback";
    default: return "failed";
    }
}

// Bounded failure log for hot callers (monster wander/leash): the first kFailureLogLimit lines are printed, the rest
// are only counted (g_stats.failed). Game thread.
constexpr std::uint32_t kFailureLogLimit = 32;
inline std::uint32_t g_failureLogLines = 0;
inline void LogFailure(const char* what, float x, float y, const char* action)
{
    if (g_failureLogLines >= kFailureLogLimit) return;
    g_failureLogLines++;
    std::printf("[PLACEMENT] %s (%.2f,%.2f): no standable cell within %d -> %s%s\n", what, x, y, kDefaultMaxRadius,
        action, g_failureLogLines == kFailureLogLimit ? " (further failures only counted)" : "");
}

struct ValidationReport {
    std::uint32_t points = 0, standable = 0, resolved = 0, unresolvable = 0;
    std::uint32_t components = 0;          // 4-connected walkable regions (monster mask)
    std::uint64_t walkableCells = 0, mainRegionCells = 0;
    std::uint32_t leashChecked = 0, leashViolations = 0, regionViolations = 0, rectViolations = 0;
    std::uint32_t portalTargetViolations = 0;  // a player point (configured or resolved) inside a portal source rect
    double minLeashReach = 1.0;
    std::vector<std::string> violations;   // human readable, bounded by the caller's input size
    bool skipped = false;                  // no grid
    bool Ok() const { return skipped || violations.empty(); }
};

// Leash check: from a spawn, the walkable cells of its leash box (Chebyshev radius leashRadius) must be reachable
// (same 4-connected component) for at least minLeashReach of them, and the component must have >= minComponentCells.
struct ValidationConfig {
    int maxRadius = kDefaultMaxRadius;
    int leashRadius = 3;               // legacy wander offset is +-2.5 tiles around the patrol point
    double minLeashReach = 0.5;
    std::uint32_t minComponentCells = 25;
};

class Components {
public:
    explicit Components(const TerrainCollision::CollisionGrid& g, std::uint8_t mask) : w_(g.Width()), h_(g.Height())
    {
        label_.assign((std::size_t)w_ * h_, 0);
        std::vector<std::uint32_t> stack;
        for (std::int64_t y = 0; y < h_; ++y)
            for (std::int64_t x = 0; x < w_; ++x) {
                const std::size_t i = (std::size_t)y * w_ + x;
                if (label_[i] || g.Blocked(x, y, mask)) continue;
                const std::uint32_t id = (std::uint32_t)size_.size() + 1;
                size_.push_back(0);
                label_[i] = id;
                stack.push_back((std::uint32_t)i);
                while (!stack.empty()) {
                    const std::uint32_t c = stack.back();
                    stack.pop_back();
                    size_[id - 1]++;
                    const std::int64_t cx = c % w_, cy = c / w_;
                    const std::int64_t nx[4] = { cx - 1, cx + 1, cx, cx }, ny[4] = { cy, cy, cy - 1, cy + 1 };
                    for (int k = 0; k < 4; ++k) {
                        if (nx[k] < 0 || ny[k] < 0 || nx[k] >= w_ || ny[k] >= h_) continue;
                        const std::size_t j = (std::size_t)ny[k] * w_ + nx[k];
                        if (label_[j] || g.Blocked(nx[k], ny[k], mask)) continue;
                        label_[j] = id;
                        stack.push_back((std::uint32_t)j);
                    }
                }
            }
    }
    std::uint32_t Label(std::int64_t x, std::int64_t y) const
    {
        return (x < 0 || y < 0 || x >= w_ || y >= h_) ? 0 : label_[(std::size_t)y * w_ + x];
    }
    std::uint64_t Size(std::uint32_t id) const { return id ? size_[id - 1] : 0; }
    std::uint32_t Count() const { return (std::uint32_t)size_.size(); }
    std::uint64_t Walkable() const { std::uint64_t n = 0; for (auto s : size_) n += s; return n; }
private:
    std::int64_t w_, h_;
    std::vector<std::uint32_t> label_;
    std::vector<std::uint64_t> size_;
};

// anchor = the respawn point (town): the "main region" is its component.
inline ValidationReport ValidateMap(const TerrainCollision::CollisionGrid* g, const NamedPoint& anchor,
    const std::vector<NamedPoint>& points, const std::vector<NamedPoint>& leashSpawns, const std::vector<RectReq>& rects,
    const ValidationConfig& cfg = {})
{
    ValidationReport rep;
    if (!g) { rep.skipped = true; return rep; }
    const Components comp(*g, TerrainCollision::kMonster | TerrainCollision::kPlayer);
    rep.components = comp.Count();
    rep.walkableCells = comp.Walkable();
    auto cellLabel = [&](float x, float y) { return comp.Label((std::int64_t)std::floor(x), (std::int64_t)std::floor(y)); };
    auto add = [&](const std::string& s) { rep.violations.push_back(s); };
    char b[256];

    std::uint32_t mainLabel = 0;
    auto check = [&](const NamedPoint& p, bool isAnchor) -> Result {
        rep.points++;
        // Player points (respawn, start, portal arrivals) are re-checked against every portal source rect of this map:
        // replacement centres inside one are skipped, and the final point must lie outside all of them.
        const bool player = (p.mask & TerrainCollision::kPlayer) != 0;
        const Result r = player
            ? Resolve(g, p.x, p.y, p.mask, cfg.maxRadius, [&](float cx, float cy) { return !InAnyRect(rects, cx, cy); })
            : Resolve(g, p.x, p.y, p.mask, cfg.maxRadius);
        if (!r.ok) {
            rep.unresolvable++;
            std::snprintf(b, sizeof b, "%s (%.2f,%.2f): no standable cell outside portals within %d", p.name.c_str(), p.x, p.y,
                cfg.maxRadius);
            add(b);
            return r;
        }
        if (player && InAnyRect(rects, r.x, r.y)) {
            rep.portalTargetViolations++;
            std::snprintf(b, sizeof b, "%s (%.2f,%.2f) -> (%.2f,%.2f): inside a portal source rect", p.name.c_str(), p.x, p.y,
                r.x, r.y);
            add(b);
        }
        if (r.moved) rep.resolved++; else rep.standable++;
        if (isAnchor) mainLabel = cellLabel(r.x, r.y);
        else if (p.needsMainRegion && cellLabel(r.x, r.y) != mainLabel) {
            rep.regionViolations++;
            std::snprintf(b, sizeof b, "%s (%.2f,%.2f) -> (%.2f,%.2f): not connected to the respawn region", p.name.c_str(),
                p.x, p.y, r.x, r.y);
            add(b);
        }
        return r;
    };
    check(anchor, true);
    rep.mainRegionCells = comp.Size(mainLabel);
    for (const auto& p : points) check(p, false);
    for (const auto& rr : rects) {
        bool ok = false;
        for (std::int64_t y = (std::int64_t)std::floor(rr.y0); y < (std::int64_t)std::ceil(rr.y1) && !ok; ++y)
            for (std::int64_t x = (std::int64_t)std::floor(rr.x0); x < (std::int64_t)std::ceil(rr.x1) && !ok; ++x)
                ok = mainLabel && comp.Label(x, y) == mainLabel;
        if (!ok) {
            rep.rectViolations++;
            std::snprintf(b, sizeof b, "%s rect (%.1f,%.1f)-(%.1f,%.1f): no standable cell of the respawn region", rr.name.c_str(),
                rr.x0, rr.y0, rr.x1, rr.y1);
            add(b);
        }
    }
    for (const auto& s : leashSpawns) {
        const Result r = check(s, false);
        if (!r.ok) continue;
        rep.leashChecked++;
        const std::uint32_t id = cellLabel(r.x, r.y);
        const std::int64_t cx = (std::int64_t)std::floor(r.x), cy = (std::int64_t)std::floor(r.y);
        std::uint32_t walk = 0, reach = 0;
        for (std::int64_t y = cy - cfg.leashRadius; y <= cy + cfg.leashRadius; ++y)
            for (std::int64_t x = cx - cfg.leashRadius; x <= cx + cfg.leashRadius; ++x) {
                const std::uint32_t l = comp.Label(x, y);
                if (!l) continue;
                walk++;
                if (l == id) reach++;
            }
        const double frac = walk ? (double)reach / walk : 0.0;
        if (frac < rep.minLeashReach) rep.minLeashReach = frac;
        if (comp.Size(id) < cfg.minComponentCells || frac < cfg.minLeashReach) {
            rep.leashViolations++;
            std::snprintf(b, sizeof b, "%s (%.2f,%.2f): leash area reach %.2f, region %llu cells", s.name.c_str(), r.x, r.y,
                frac, (unsigned long long)comp.Size(id));
            add(b);
        }
    }
    return rep;
}

}  // namespace placement

// Convenience wrappers over g_placementGrid for the game code (MonsterManager, GameServer).
inline placement::Result PlaceOrKeep(float x, float y, std::uint8_t mask)
{
    placement::Result r = placement::Resolve(g_placementGrid.get(), x, y, mask);
    if (r.moved) placement::g_stats.resolved++;
    if (!r.ok) placement::g_stats.failed++;
    return r;
}
template <typename Accept>
placement::Result PlaceOrKeep(float x, float y, std::uint8_t mask, Accept accept)
{
    placement::Result r = placement::Resolve(g_placementGrid.get(), x, y, mask, placement::kDefaultMaxRadius, accept);
    if (r.moved) placement::g_stats.resolved++;
    if (!r.ok) placement::g_stats.failed++;
    return r;
}
inline bool StandableHere(float x, float y, std::uint8_t mask)
{
    return placement::Standable(g_placementGrid.get(), x, y, mask);
}

}  // namespace mmo::world
