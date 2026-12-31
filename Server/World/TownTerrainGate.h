// Town terrain gate (lane terrain, owner: Claude, 2026-12-31).
// Makes terrain AUTHORITATIVE for player movement on the town map only: map 3 at the canonical 200x200 Edinburgh
// layout (UsesEdinburghLayout) AND the DevelopmentTownV1 profile ON. Every other map / size / profile never builds a
// grid here, so GameServer keeps the legacy (or --collision shadow) result byte for byte.
//
// Rule (applied AFTER the unchanged legacy MovementRules::Move, which already applies speed credit + bounds clamp):
//  * the swept player AABB (TerrainCollision radius, kPlayer mask: Water/Tree/Rock/Wall) from the start to the
//    legacy endpoint must touch no blocked cell (Shared detail::Segment, the same rect test the solver uses), and the
//    endpoint must satisfy TerrainCollision::CanStand;
//  * a start already inside blocked terrain (legacy save, GM teleport) may only move to a standable endpoint (escape);
//  * any refusal is a REJECT: the caller restores position + movement credit (identical to a legacy refusal, which
//    leaves the position unchanged) and the existing correction goes out (legacy Move: the self S2C_PlayerMove at
//    tick end; MotionInput: SelfAck with SelfAckRejected). No clamp-to-contact: Shared CollisionMovement Enforce needs
//    a 1/64-canonical origin that legacy float positions do not have, and a reject never invents a position.
// Mutant TERRAIN_MUTANT_DIAGNOSTIC_ONLY (test-only): the gate allows everything (the pre-lane diagnostic behaviour).
#pragma once

#include <CollisionRules.h>
#include "CollisionShadow.h"

#include <cmath>
#include <cstdint>
#include <memory>

namespace mmo::world {

// Non-null only for the town map with the town profile ON.
inline std::shared_ptr<const TerrainCollision::CollisionGrid> BuildTownTerrainGrid(bool townOn, std::uint32_t mapId, int W, int H)
{
    if (!townOn || (!UsesEdinburghLayout(mapId,W,H) && !UsesEdinburghOutskirtsLayout(mapId,W,H))) return {};
    return BuildFormulaGrid(mapId, W, H);
}

inline TerrainCollision::Point TerrainFixed(float x, float y)
{
    return { (std::int64_t)std::llround((double)x * TerrainCollision::kScale),
             (std::int64_t)std::llround((double)y * TerrainCollision::kScale) };
}

// true = the move (sx,sy) -> (ex,ey) is terrain-legal for a player.
inline bool TownTerrainMoveAllowed(const TerrainCollision::CollisionGrid* g, float sx, float sy, float ex, float ey)
{
#ifdef TERRAIN_MUTANT_DIAGNOSTIC_ONLY
    (void)g; (void)sx; (void)sy; (void)ex; (void)ey;
    return true;
#else
    if (!g) return true;
    if (!std::isfinite(sx) || !std::isfinite(sy) || !std::isfinite(ex) || !std::isfinite(ey)) return false;
    const auto a = TerrainFixed(sx, sy), b = TerrainFixed(ex, ey);
    if (a == b) return true;
    if (!TerrainCollision::detail::Stand(*g, b, TerrainCollision::kPlayer)) return false;
    if (!TerrainCollision::detail::Stand(*g, a, TerrainCollision::kPlayer)) return true;  // escape from blocked start
    std::uint32_t visited = 0;
    TerrainCollision::detail::Hit hit;
    if (!TerrainCollision::detail::Segment(*g, a, b, TerrainCollision::kPlayer, TerrainCollision::kMaxVisits, visited, hit))
        return false;  // cap exceeded: fail closed
    return !hit.hit;
#endif
}

}  // namespace mmo::world
