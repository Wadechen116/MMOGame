#include "RenderDepth.h"
#include <algorithm>
#include <array>
#include <climits>
#include <iostream>
#include <limits>
#include <set>
#include <vector>

using namespace mmo::client;
namespace {
unsigned checks = 0,failures = 0;
void Check(bool value,const char* text)
{ ++checks; if (!value) { ++failures; std::cerr << text << '\n'; } }
bool Same(const RenderDepthKey& a,const RenderDepthKey& b)
{ return a.footX == b.footX && a.footY == b.footY && a.kind == b.kind && a.identity == b.identity; }
}
int main()
{
    const std::array<RenderDepthKey,6> expected{{
        {30,10,RenderKind::Player,17},
        {20,20,RenderKind::Decoration,10},
        {20,20,RenderKind::Item,10},
        {20,20,RenderKind::Monster,10},
        {20,20,RenderKind::Player,17},
        {21,20,RenderKind::Player,1}
    }};
    std::array<unsigned,6> order{{0,1,2,3,4,5}};
    do {
        std::vector<RenderDepthKey> list;
        for (const auto i : order) list.push_back(expected[i]);
        std::sort(list.begin(),list.end(),RenderDepthLess);
        for (unsigned i = 0; i < expected.size(); ++i)
            Check(Same(list[i],expected[i]),"all actor/decor/item insertion orders share planted-foot result");
    } while (std::next_permutation(order.begin(),order.end()));
    // Front depends on projected depth, never role or numeric ID globally.
    Check(RenderDepthLess({1,1,RenderKind::Player,UINT64_MAX},{0,2,RenderKind::Decoration,0}),"local player can be behind decoration");
    Check(RenderDepthLess({1,1,RenderKind::Monster,1},{0,2,RenderKind::Player,0}),"monster can be behind player");
    Check(RenderDepthLess({1,1,RenderKind::Player,17},{1,1,RenderKind::Player,18}),"same-foot player tie uses ID");
    Check(!RenderDepthLess({1,1,RenderKind::Player,17},{1,1,RenderKind::Player,17}),"equal identity is equivalent");
    Check(!RenderDepthLess({-0.0,0.0,RenderKind::Player,1},{0.0,-0.0,RenderKind::Player,1}),"signed zeros do not create spurious order");
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    std::vector<RenderDepthKey> keys{
        {0,0,RenderKind::Player,1},{0,-0.0,RenderKind::Player,1},
        {-1,4,RenderKind::Monster,2},{5,-5,RenderKind::Decoration,3},
        {nan,4,RenderKind::Player,1},{inf,4,RenderKind::Player,2},
        {4,-inf,RenderKind::Monster,3},{4,nan,RenderKind::Item,3},
        {std::numeric_limits<double>::max(),std::numeric_limits<double>::lowest(),RenderKind::Item,1}
    };
    for (const auto& a : keys) {
        Check(!RenderDepthLess(a,a),"irreflexive including NaN/Inf");
        for (const auto& b : keys) {
            Check(!(RenderDepthLess(a,b) && RenderDepthLess(b,a)),"antisymmetric");
            for (const auto& c : keys) {
                if (RenderDepthLess(a,b) && RenderDepthLess(b,c)) Check(RenderDepthLess(a,c),"transitive");
                const bool abEqual = !RenderDepthLess(a,b) && !RenderDepthLess(b,a);
                const bool bcEqual = !RenderDepthLess(b,c) && !RenderDepthLess(c,b);
                if (abEqual && bcEqual) Check(!RenderDepthLess(a,c) && !RenderDepthLess(c,a),"equivalence is transitive");
            }
        }
    }
    unsigned invalid = 0;
    for (const auto& key : keys) if (!key.Finite()) ++invalid;
    Check(invalid == 4,"finite gate rejects every invalid coordinate");
    std::sort(keys.begin(),keys.end(),RenderDepthLess);
    for (unsigned i = 1; i < keys.size(); ++i) Check(!RenderDepthLess(keys[i],keys[i-1]),"invalid keys stay in defensive ordered tail");
    const std::array<int32_t,7> coords{{INT32_MIN,-65536,-1,0,1,65536,INT32_MAX}};
    std::set<uint64_t> ids;
    for (const auto x : coords) for (const auto y : coords) {
        const auto id = RenderTileIdentity(x,y);
        Check(ids.insert(id).second,"tile IDs never collide across signed extremes");
        Check(uint32_t(id>>32) == uint32_t(x) && uint32_t(id) == uint32_t(y),"tile ID round trip");
    }
    // Camera rotation can invert raw-world Y: sorter uses already projected feet.
    const RenderDepthKey worldNorthAfterHalfTurn{0,32,RenderKind::Player,1};
    const RenderDepthKey worldSouthAfterHalfTurn{0,-32,RenderKind::Monster,2};
    Check(RenderDepthLess(worldSouthAfterHalfTurn,worldNorthAfterHalfTurn),"yaw-adjusted projected Y decides depth");
    for (const double tiles : {2.0,10.0,12.0}) for (const double zoom : {20.0,32.0,48.0}) {
        const double nominal = tiles*zoom;
        const double rigTop = RenderRigHeightAboveFoot(nominal);
        const double textTop = RenderHitHeightAboveFoot(nominal);
        Check(rigTop >= nominal,"planted rig envelope covers body");
        Check(textTop-28 >= rigTop+8,"28px label clears full planted rig by8px");
        Check(rigTop == nominal*50.0/40.0,"bounds match 50px rig envelope scaled by body/40");
    }
    // Independent actual-rig endpoint bounds: all camera headings, supported
    // tilts and deterministic stride phases, including stroke half-widths.
    const auto envelope = MonsterRenderEnvelope(40.0);
    const auto endpoint = [&](double x,double y,double penRadius) {
        Check(std::abs(x)+penRadius <= envelope.halfWidth,"rig endpoint inside horizontal envelope");
        Check(y-penRadius >= -envelope.aboveFoot,"rig endpoint inside upward envelope");
        Check(y+penRadius <= envelope.belowFoot,"rig endpoint inside downward envelope");
    };
    for (const double tilt : {0.45,0.65,0.85}) for (unsigned i = 0; i < 256; ++i)
        for (unsigned phase = 0; phase < 16; ++phase) {
            const double angle = i*6.2831853071795864769/256;
            const double gait = phase*6.2831853071795864769/16;
            const double forwardX = std::cos(angle),forwardY = std::sin(angle)*tilt;
            const double sideX = -std::sin(angle),sideY = std::cos(angle)*tilt;
            const double stride = std::sin(gait)*6,bob = std::abs(std::cos(gait))*1.7;
            const double torso = -14-bob;
            endpoint(sideX*6+forwardX*stride,torso+sideY*6+forwardY*stride+14,2);
            endpoint(-sideX*6-forwardX*stride,torso-sideY*6-forwardY*stride+14,2);
            endpoint(sideX*9+forwardX*21,torso+sideY*9+forwardY*21-13,1.5);
            endpoint(0,torso-25,0.5);
        }
    Check(envelope.belowFoot >= 20,"nominal40 selected ground ellipse is retained above viewport");
    Check(envelope.halfWidth >= 12,"shadow fits horizontal envelope");
    Check(envelope.belowFoot >= 3,"shadow fits downward envelope");
    std::cout << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
