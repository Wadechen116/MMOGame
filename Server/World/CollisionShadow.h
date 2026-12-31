// Terrain collision SHADOW mode for the map server (owner: Claude).
// Design: docs/design/terrain-collision.md r2 §6/§8 ("shadow: compute, never change position/credit").
//
// Scope (2026-12-29 lane collision-shadow): diagnostic only. No gameplay change, no wire change.
//  * CollisionMode Off (default) = the legacy code path is untouched (GameServer does not even call in here).
//  * CollisionMode Shadow = for every authoritative player move the Shared fixed-point solver
//    (Shared/CollisionMovement.h, Codex, adopted unchanged) is evaluated on COPIES of the position and credit, before
//    the unchanged legacy MovementRules::Move. Only counters/logs are produced; the legacy result stays authoritative.
//  * Enforce is NOT implemented: ParseCollisionMode rejects it.
//
// Grid source: there is no .mmomap / tools/mapgen yet (design §2.3) and the reader is opt-in (OpenSSL). Shadow mode
// therefore builds the immutable CollisionGrid in memory from the SAME formula GameServer::SendMapData sends to clients
// (FormulaTile below must stay identical to it; gameserver_collision_shadow_tests pins that). Water/Tree/Rock/Wall block
// players and monsters (user decision: water impassable; flying monsters do not cross terrain in v1); Tree/Rock/Wall
// also block sight (kSight, for the future LOS rule). Map edge > kMaxDimension (4096) is refused at startup.
#pragma once

#include <CollisionMovement.h>  // Shared (Codex): TerrainCollision + CollisionMovement
#include <EdinburghOutskirtsLayout.h>
#include <EdinburghCityLayout.h>  // Shared (Codex): canonical map-3 terrain (lane edin)
#include <GameTypes.h>
#include "TerrainPathfinder.h"
#include "SpawnPlacement.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <string>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace mmo::world {

// Startup-only opt-in; configured before any grid or listener exists.
inline bool g_edinburghOutskirtsEnabled = false;
inline bool UsesEdinburghOutskirtsLayout(std::uint32_t mapId,int W,int H)
{ return g_edinburghOutskirtsEnabled && EdinburghOutskirtsLayout::IsExpanded(mapId,W,H); }

enum class CollisionMode : std::uint8_t { Off, Shadow };

// "off" | "shadow". "enforce" (and anything else) is refused: enforcement is not implemented in this lane.
inline bool ParseCollisionMode(const char* s, CollisionMode& out)
{
    if (!s) return false;
    if (!std::strcmp(s, "off")) { out = CollisionMode::Off; return true; }
    if (!std::strcmp(s, "shadow")) { out = CollisionMode::Shadow; return true; }
    return false;
}
inline const char* ToString(CollisionMode m) { return m == CollisionMode::Shadow ? "shadow" : "off"; }

// Identical to GameServer::SendMapData's per-tile formula.
inline std::uint8_t FormulaTile(int x, int y, int W, int H)
{
    if (x == 0 || y == 0 || x == W - 1 || y == H - 1) return (std::uint8_t)TileType::Wall;
    if (x % 20 == 0 || y % 20 == 0) return (std::uint8_t)TileType::Path;
    if ((x * 7 + y * 13) % 37 == 0) return (std::uint8_t)TileType::Tree;
    if ((x * 11 + y * 17) % 53 == 0) return (std::uint8_t)TileType::Rock;
    if ((x * 3 + y * 5) % 71 == 0) return (std::uint8_t)TileType::Water;
    return (std::uint8_t)TileType::Grass;
}

// lane edin: the one per-map tile source for SendMapData, the collision grid, pathing and spawn placement.
// Map 3 at exactly 200x200 uses the canonical Edinburgh Castle City layout (Shared/EdinburghCityLayout.h, Codex);
// every other map/size keeps FormulaTile unchanged. EDIN_MUTANT_LAYOUT_ANY_MAP is a test-only mutant.
inline bool UsesEdinburghLayout(std::uint32_t mapId, int W, int H)
{
#ifdef EDIN_MUTANT_LAYOUT_ANY_MAP
    (void)mapId;
#else
    if (mapId != EdinburghCityLayout::MapId) return false;
#endif
    return W == (int)EdinburghCityLayout::Width && H == (int)EdinburghCityLayout::Height;
}
inline std::uint8_t MapTile(std::uint32_t mapId, int x, int y, int W, int H)
{
    if (UsesEdinburghOutskirtsLayout(mapId,W,H)) return (std::uint8_t)EdinburghOutskirtsLayout::TileAt(x,y);
    return UsesEdinburghLayout(mapId, W, H) ? (std::uint8_t)EdinburghCityLayout::TileAt(x, y) : FormulaTile(x, y, W, H);
}

// v1 ground profile flags for one tile type (low nibble = TileType, bit4 player, bit5 monster, bit6 sight).
inline std::uint8_t CellByte(std::uint8_t tile)
{
    namespace tc = TerrainCollision;
    std::uint8_t f = 0;
    switch ((TileType)tile) {
    case TileType::Water: f = tc::kPlayer | tc::kMonster; break;
    case TileType::Tree: case TileType::Rock: case TileType::Wall: f = tc::kPlayer | tc::kMonster | tc::kSight; break;
    default: break;
    }
    return (std::uint8_t)(tile | f);
}

// nullptr on any invalid input (map id 0/>65535, edge 0 or > 4096): the caller refuses to start.
inline std::shared_ptr<const TerrainCollision::CollisionGrid> BuildFormulaGrid(std::uint32_t mapId, int W, int H)
{
    if (W <= 0 || H <= 0 || W > (int)TerrainCollision::kMaxDimension || H > (int)TerrainCollision::kMaxDimension) return {};
    std::vector<std::uint8_t> cells((std::size_t)W * (std::size_t)H);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) cells[(std::size_t)y * W + x] = CellByte(MapTile(mapId, x, y, W, H));
    return TerrainCollision::CollisionGrid::Create(mapId, 1u, (std::uint32_t)W, (std::uint32_t)H, std::move(cells));
}

// A* bridge (build-reports/push-20261228/collision/pathfinder-adapter.md): Walkable = CanStand at the cell centre with
// the monster mask. Owns the immutable grid through shared ownership.
class TerrainPassability final : public IPassability {
public:
    explicit TerrainPassability(TerrainCollision::CollisionView view) : view_(std::move(view)) {}
    int Width() const override { return view_.grid ? static_cast<int>(view_.grid->Width()) : 0; }
    int Height() const override { return view_.grid ? static_cast<int>(view_.grid->Height()) : 0; }
    bool Walkable(int x, int y) const override
    {
        if (x < 0 || y < 0 || x >= Width() || y >= Height()) return false;
        return TerrainCollision::CanStand(view_,
            { std::int64_t(x) * TerrainCollision::kScale + TerrainCollision::kScale / 2,
              std::int64_t(y) * TerrainCollision::kScale + TerrainCollision::kScale / 2 },
            TerrainCollision::kMonster);
    }
    const TerrainCollision::CollisionView& View() const { return view_; }
private:
    TerrainCollision::CollisionView view_;
};
static_assert(kBodyHalfWidth64 == TerrainCollision::kRadius, "pathfinder body half-width must equal the shared radius");

// Nearest 1/64 lattice point: ONLY for the synthetic cost probe copy; never a verdict, never the real position.
inline float SnapToLattice(float v)
{
    return static_cast<float>(std::round(static_cast<double>(v) * TerrainCollision::kScale) / TerrainCollision::kScale);
}

// Bounded counters (fixed-size, no per-player growth) + rate-limited disagreement log.
struct CollisionShadowStats {
    enum Kind : std::uint8_t {
        WouldBlock = 0,     // legacy accepted the move, the solver refused it (start inside blocked terrain, cap, ...)
        WouldClip,          // both accepted, solver stops at a different point (terrain hit / slide)
        LegacyOnlyRejected, // legacy refused, solver accepted
        kKinds
    };
    static constexpr std::size_t kRecent = 16;
    static constexpr std::uint64_t kLogFirst = 32, kLogEvery = 1024;
    struct Disagreement {
        std::uint32_t session = 0;
        std::uint8_t kind = 0, reason = 0;
        std::int32_t cellX = 0, cellY = 0;     // legacy (authoritative) result cell = the cell the solver keeps out of
        std::int32_t stopCellX = 0, stopCellY = 0;  // where the solver would have stopped
    };

    // players (both move entrances). attempted = evaluated + gap*. Gaps are NOT comparable (never free, never a hit):
    // gapCanonical = NeedsCanonicalOrigin (legacy float origin off the 1/64 lattice; the real position is never snapped),
    // gapInvalid = InvalidInput/InvalidBudget, gapMissingGrid = no grid.
    std::uint64_t attempted = 0, evaluated = 0, agreed = 0, gapCanonical = 0, gapInvalid = 0, gapMissingGrid = 0;
    std::uint64_t terrainHit = 0, precisionStopped = 0, capReject = 0, chargedUnits = 0;
    std::uint64_t legacyAccepted = 0, endpointDeltaUnitsMax = 0;  // legacy side; delta = |candidate - legacy| in 1/64 units
    // Synthetic-canonical cost probe: for gapCanonical moves the solver is ALSO run on a lattice-snapped COPY, timing only
    // (no verdict, no counters above). Reported separately so early-return coverage is not read as solver cost.
    std::uint64_t synthEvaluated = 0, synthNs = 0, synthNsMax = 0;
    std::uint64_t startBlocked = 0;  // legacy position already overlaps blocked terrain (no carried shadow position)
    std::array<std::uint64_t, kKinds> disagree{};
    std::array<std::uint64_t, 10> reasons{};  // CollisionMovement::Reason histogram
    std::uint64_t evalNs = 0, evalNsMax = 0, scanVisits = 0, scanVisitsMax = 0;
    std::array<Disagreement, kRecent> recent{};
    std::uint64_t recentCount = 0, logged = 0;
    // monsters (diagnostic A* comparison; monster movement itself unchanged)
    std::uint64_t monsterChecks = 0, monsterInBlocked = 0, monsterChaseChecks = 0, directLineBlocked = 0;
    std::uint64_t playerGoalBlocked = 0;  // chase target player stood on blocked terrain (goal = nearest standable cell)
    std::array<std::uint64_t, 7> pathStatus{};  // PathStatus histogram
    std::uint64_t pathNodes = 0, pathNs = 0, pathNsMax = 0;

    std::uint64_t Disagreements() const { return disagree[0] + disagree[1] + disagree[2]; }

    void Record(const Disagreement& d)
    {
        disagree[d.kind]++;
        recent[recentCount % kRecent] = d;
        recentCount++;
        const std::uint64_t n = Disagreements();
        if (n <= kLogFirst || n % kLogEvery == 0) {
            logged++;
            static const char* kName[] = { "would_block", "would_clip", "legacy_only_rejected" };
            std::printf("[COLLISION-SHADOW] #%llu session %u %s reason %u cell (%d,%d) solver stop (%d,%d)\n",
                (unsigned long long)n, d.session, kName[d.kind], (unsigned)d.reason, d.cellX, d.cellY, d.stopCellX, d.stopCellY);
        }
    }
    void Reset() { *this = CollisionShadowStats{}; }

    std::string Json() const
    {
        char b[2304];
        std::snprintf(b, sizeof b,
            "{\"attempted\":%llu,\"gap_canonical\":%llu,\"gap_invalid\":%llu,\"gap_missing_grid\":%llu,\"charged_units\":%llu,"
            "\"legacy_accepted\":%llu,\"endpoint_delta_units_max\":%llu,\"synth_evaluated\":%llu,\"synth_ns\":%llu,\"synth_ns_max\":%llu,"
            "\"evaluated\":%llu,\"agreed\":%llu,\"would_block\":%llu,\"would_clip\":%llu,\"legacy_only_rejected\":%llu,"
            "\"start_blocked\":%llu,\"terrain_hit\":%llu,\"precision_stopped\":%llu,\"cap_reject\":%llu,"
            "\"eval_ns\":%llu,\"eval_ns_max\":%llu,\"scan_visits\":%llu,\"scan_visits_max\":%llu,"
            "\"monster_checks\":%llu,\"monster_in_blocked\":%llu,\"player_goal_blocked\":%llu,\"monster_chase_checks\":%llu,\"direct_line_blocked\":%llu,"
            "\"path_found\":%llu,\"path_already\":%llu,\"path_unreachable\":%llu,\"path_node_budget\":%llu,\"path_tick_budget\":%llu,"
            "\"path_invalid_start\":%llu,\"path_invalid_goal\":%llu,\"path_nodes\":%llu,\"path_ns\":%llu,\"path_ns_max\":%llu}",
            (unsigned long long)attempted, (unsigned long long)gapCanonical, (unsigned long long)gapInvalid,
            (unsigned long long)gapMissingGrid, (unsigned long long)chargedUnits, (unsigned long long)legacyAccepted,
            (unsigned long long)endpointDeltaUnitsMax, (unsigned long long)synthEvaluated, (unsigned long long)synthNs,
            (unsigned long long)synthNsMax, (unsigned long long)evaluated, (unsigned long long)agreed, (unsigned long long)disagree[0],
            (unsigned long long)disagree[1], (unsigned long long)disagree[2], (unsigned long long)startBlocked,
            (unsigned long long)terrainHit, (unsigned long long)precisionStopped,
            (unsigned long long)capReject, (unsigned long long)evalNs, (unsigned long long)evalNsMax,
            (unsigned long long)scanVisits, (unsigned long long)scanVisitsMax, (unsigned long long)monsterChecks,
            (unsigned long long)monsterInBlocked, (unsigned long long)playerGoalBlocked, (unsigned long long)monsterChaseChecks, (unsigned long long)directLineBlocked,
            (unsigned long long)pathStatus[0], (unsigned long long)pathStatus[1], (unsigned long long)pathStatus[2],
            (unsigned long long)pathStatus[3], (unsigned long long)pathStatus[4], (unsigned long long)pathStatus[5],
            (unsigned long long)pathStatus[6], (unsigned long long)pathNodes, (unsigned long long)pathNs, (unsigned long long)pathNsMax);
        return b;
    }
};

inline std::int32_t CellOf(float v) { return (std::int32_t)std::floor(v); }

// Shadow evaluation of one player move. MUST be called BEFORE the legacy MovementRules::Move with the pre-move
// position/budget (read-only: everything is copied). Returns the solver's verdict for Classify().
struct ShadowVerdict {
    bool evaluated = false;
    bool accepted = false;
    bool terrainHit = false;  // candidate touched blocked terrain
    float x = 0, y = 0;
    CollisionMovement::Reason reason = CollisionMovement::Reason::NotEvaluated;
};

inline ShadowVerdict EvaluateShadowMove(const TerrainCollision::CollisionView& view, CollisionShadowStats& st,
    const MovementRules::Budget& budget, float x, float y, float rx, float ry, std::uint64_t now, std::int32_t hp,
    float speed, float minX, float minY, float maxX, float maxY)
{
    using R = CollisionMovement::Reason;
    ShadowVerdict v;
    st.attempted++;
    if (!view.grid) { st.gapMissingGrid++; return v; }
    const auto t0 = std::chrono::steady_clock::now();
    MovementRules::Budget b = budget;  // copies: the candidate transaction never touches the real position/credit
    float cx = x, cy = y;
    const auto r = CollisionMovement::Move(CollisionMovement::Mode::Enforce, &view, b, cx, cy, rx, ry, now, hp, speed,
        minX, minY, maxX, maxY, TerrainCollision::kPlayer);
    const auto ns = (std::uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    st.reasons[(std::size_t)r.collision.reason % st.reasons.size()]++;
    if (r.collision.reason == R::NeedsCanonicalOrigin) {
        st.gapCanonical++;
        // cost probe only: same request from the nearest lattice origin, on further copies
        MovementRules::Budget sb = budget;
        float sx = SnapToLattice(x), sy = SnapToLattice(y);
        const auto s0 = std::chrono::steady_clock::now();
        (void)CollisionMovement::Move(CollisionMovement::Mode::Enforce, &view, sb, sx, sy, rx, ry, now, hp, speed,
            minX, minY, maxX, maxY, TerrainCollision::kPlayer);
        const auto sns = (std::uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - s0).count();
        st.synthEvaluated++;
        st.synthNs += sns;
        if (sns > st.synthNsMax) st.synthNsMax = sns;
        return v;
    }
    if (r.collision.reason == R::InvalidInput || r.collision.reason == R::InvalidBudget) { st.gapInvalid++; return v; }
    st.evaluated++;
    st.evalNs += ns;
    if (ns > st.evalNsMax) st.evalNsMax = ns;
    st.scanVisits += r.collision.scanVisits;
    if (r.collision.scanVisits > st.scanVisitsMax) st.scanVisitsMax = r.collision.scanVisits;
    if (r.collision.terrainHit) st.terrainHit++;
    if (r.collision.precisionStopped) st.precisionStopped++;
    st.chargedUnits += r.collision.chargedUnits;
    if (r.collision.reason == R::Capacity) st.capReject++;
    if (r.collision.reason == R::InvalidStart) st.startBlocked++;
    v.evaluated = true;
    v.accepted = r.accepted;
    v.terrainHit = r.collision.terrainHit;
    v.x = cx;
    v.y = cy;
    v.reason = r.collision.reason;
    return v;
}

// Compare with the authoritative legacy outcome (after MovementRules::Move). Dead (hp <= 0) moves are refused by both.
inline void ClassifyShadowMove(CollisionShadowStats& st, const ShadowVerdict& v, std::uint32_t session, bool legacyOk,
    float legacyX, float legacyY, float startX, float startY)
{
    if (legacyOk) st.legacyAccepted++;
    if (!v.evaluated) return;  // gap: not comparable
    // The solver works on the snapped origin, so "same point" is judged at lattice precision (1/64 tile): the legacy
    // result rounded the same way. Agreement also when both refused.
    const bool legacyMoved = legacyX != startX || legacyY != startY;
    const float lx = SnapToLattice(legacyX), ly = SnapToLattice(legacyY);
    CollisionShadowStats::Disagreement d;
    d.session = session;
    d.reason = (std::uint8_t)v.reason;
    d.cellX = CellOf(legacyX);
    d.cellY = CellOf(legacyY);
    d.stopCellX = CellOf(v.x);
    d.stopCellY = CellOf(v.y);
    if (legacyOk && !v.accepted) {
        // A refused zero-length/no-op move is not a disagreement worth a log line unless legacy actually moved.
        if (!legacyMoved && v.reason != CollisionMovement::Reason::InvalidStart) { st.agreed++; return; }
        d.kind = CollisionShadowStats::WouldBlock;
        st.Record(d);
        return;
    }
    if (!legacyOk && v.accepted) {
        d.kind = CollisionShadowStats::LegacyOnlyRejected;
        st.Record(d);
        return;
    }
    if (legacyOk && v.accepted) {
        // Without a candidate terrain hit, a delta of <= 2 lattice units is float->1/64 quantization plus the solver's
        // integer ceil distance charge, not a wall verdict (measured: 36 such 2-unit cases in the first 256-bot crowd run).
        // With a terrain hit any delta beyond one unit is a clip.
        const float eps = (v.terrainHit ? 1.5f : 2.5f) / TerrainCollision::kScale;
        const double du = std::max(std::fabs((double)v.x - legacyX), std::fabs((double)v.y - legacyY)) * TerrainCollision::kScale;
        if ((std::uint64_t)std::ceil(du) > st.endpointDeltaUnitsMax) st.endpointDeltaUnitsMax = (std::uint64_t)std::ceil(du);
        if (std::fabs(v.x - lx) > eps || std::fabs(v.y - ly) > eps) {
            d.kind = CollisionShadowStats::WouldClip;
            st.Record(d);
            return;
        }
    }
    st.agreed++;
}

// Exact cell walk of the straight segment between two cell centres (the legacy monster StepToward line): true when
// any visited cell is not Walkable. Bounded by the Chebyshev distance (+1).
inline bool DirectLineBlocked(const IPassability& g, Cell a, Cell b)
{
    const int dx = b.x - a.x, dy = b.y - a.y;
    const int n = std::max(std::abs(dx), std::abs(dy));
    for (int i = 0; i <= n; ++i) {
        const int x = n ? a.x + (int)std::lround((double)dx * i / n) : a.x;
        const int y = n ? a.y + (int)std::lround((double)dy * i / n) : a.y;
        if (!g.Walkable(x, y)) return true;
    }
    return false;
}

}  // namespace mmo::world
