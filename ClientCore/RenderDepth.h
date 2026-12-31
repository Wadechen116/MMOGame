#pragma once

#include <cmath>
#include <cstdint>

namespace mmo::client {
// Opaque world bodies share one depth list. Ground and labels are separate passes.
// Kind is a stable tie-break, never a fixed front/back layer override.
enum class RenderKind : uint8_t { Decoration, Item, Monster, Player };
struct RenderDepthKey {
    double footX = 0,footY = 0;
    RenderKind kind = RenderKind::Decoration;
    uint64_t identity = 0;
    bool Finite() const { return std::isfinite(footX) && std::isfinite(footY); }
};
inline bool RenderDepthLess(const RenderDepthKey& a,const RenderDepthKey& b)
{
    // Callers filter non-finite projection results. Keeping invalid keys in one
    // ordered tail also makes the comparator safe for defensive/review tooling.
    const bool finiteA = a.Finite(),finiteB = b.Finite();
    if (finiteA != finiteB) return finiteA;
    if (finiteA) {
        if (a.footY != b.footY) return a.footY < b.footY;
        if (a.footX != b.footX) return a.footX < b.footX;
    }
    if (a.kind != b.kind) return uint8_t(a.kind) < uint8_t(b.kind);
    return a.identity < b.identity;
}
// The existing monster rig scales a nominal 40px body without attack swing.
// Its feet-anchored head, blade, stroke and gait fit a conservative 50px
// envelope at the supported camera tilt; HP, culling and hit text share it.
inline double RenderRigHeightAboveFoot(double nominalBodyPixels)
{ return nominalBodyPixels*1.25; }
inline double RenderHitHeightAboveFoot(double nominalBodyPixels)
{ return RenderRigHeightAboveFoot(nominalBodyPixels)+36.0; }
struct RenderMonsterEnvelope {
    double halfWidth,aboveFoot,belowFoot;
};
inline RenderMonsterEnvelope MonsterRenderEnvelope(double nominalBodyPixels)
{
    // 26px horizontal rig envelope at nominal40,50px above, and the
    // existing selected ground ellipse extends half a body below the foot.
    return {nominalBodyPixels*0.65,RenderRigHeightAboveFoot(nominalBodyPixels),nominalBodyPixels*0.5};
}


// Tile identity is collision-free for all int32 coordinates, including the
// one-cell negative border used by the viewport. No multiplication can overflow.
inline uint64_t RenderTileIdentity(int32_t x,int32_t y)
{ return (uint64_t(uint32_t(x)) << 32) | uint32_t(y); }
} // namespace mmo::client
