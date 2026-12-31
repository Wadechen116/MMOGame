#include "GroundClip.h"
#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <vector>

using namespace mmo::client;
namespace {
unsigned checks = 0,failures = 0;
void Check(bool value,const char* label)
{ ++checks; if (!value) { ++failures; std::cerr << label << '\n'; } }
struct OraclePoint { long double x,y; };
// Independent convex-polygon clipping against all four expanded viewport
// edges. This is stricter than the candidate's conservative AABB overlap.
std::vector<OraclePoint> Clip(std::vector<OraclePoint> input,unsigned axis,long double edge,bool keepGreater)
{
    std::vector<OraclePoint> out;
    if (input.empty()) return out;
    auto previous = input.back();
    const auto coordinate = [&](const OraclePoint& p) { return axis ? p.y : p.x; };
    const auto inside = [&](const OraclePoint& p) { return keepGreater ? coordinate(p) >= edge : coordinate(p) <= edge; };
    for (const auto point : input) {
        if (inside(previous) != inside(point)) {
            const long double fraction = (edge-coordinate(previous))/(coordinate(point)-coordinate(previous));
            out.push_back({previous.x+(point.x-previous.x)*fraction,previous.y+(point.y-previous.y)*fraction});
        }
        if (inside(point)) out.push_back(point);
        previous = point;
    }
    return out;
}
bool OracleTouches(const std::array<GroundClipPoint,4>& quad,long double width,long double height,long double margin)
{
    std::vector<OraclePoint> polygon;
    for (const auto point : quad) polygon.push_back({point.x,point.y});
    polygon = Clip(polygon,0,-margin,true); polygon = Clip(polygon,0,width+margin,false);
    polygon = Clip(polygon,1,-margin,true); polygon = Clip(polygon,1,height+margin,false);
    return !polygon.empty();
}
std::array<GroundClipPoint,4> Box(double x0,double y0,double x1,double y1)
{ return {{{x0,y0},{x1,y0},{x1,y1},{x0,y1}}}; }
}
int main()
{
    Check(GroundQuadMayTouchViewport(Box(-4,20,-2,30),100,100),"inclusive two-pixel AA border retained");
    Check(!GroundQuadMayTouchViewport(Box(-4,20,std::nextafter(-2.0,-3.0),30),100,100),"beyond AA margin rejected");
    Check(GroundQuadMayTouchViewport(Box(102,20,104,30),100,100),"right AA edge retained");
    Check(!GroundQuadMayTouchViewport(Box(103,20,104,30),100,100),"far right rejected");
    Check(GroundQuadMayTouchViewport(Box(20,102,30,104),100,100),"bottom AA edge retained");
    Check(!GroundQuadMayTouchViewport(Box(20,103,30,104),100,100),"far bottom rejected");
    Check(GroundQuadMayTouchViewport(Box(-10,-10,110,110),100,100),"quad enclosing viewport retained");
    Check(GroundQuadMayTouchViewport(Box(50,50,50,50),100,100),"degenerate in-view quad remains conservative");
    Check(!GroundQuadMayTouchViewport(Box(-20,-20,-10,-10),100,100),"offscreen corner rejected");
    const auto nan = std::numeric_limits<double>::quiet_NaN(),inf = std::numeric_limits<double>::infinity();
    Check(GroundQuadMayTouchViewport(Box(nan,0,1,1),100,100),"NaN geometry uses original path");
    Check(GroundQuadMayTouchViewport(Box(0,0,inf,1),100,100),"infinite geometry uses original path");
    Check(GroundQuadMayTouchViewport(Box(-20,-20,-10,-10),0,100),"empty viewport remains original path");
    Check(GroundQuadMayTouchViewport(Box(-20,-20,-10,-10),-1,100),"invalid viewport remains original path");
    Check(GroundQuadMayTouchViewport(Box(-20,-20,-10,-10),inf,100),"infinite viewport remains original path");
    Check(GroundQuadMayTouchViewport(Box(-20,-20,-10,-10),100,100,-1),"negative margin remains original path");
    unsigned rejected = 0,oracleVisible = 0;
    for (unsigned turn = 0; turn < 64; ++turn) for (const double tilt : {0.45,0.65,0.85})
        for (const double scale : {20.0,32.0,48.0}) for (int x = -2; x <= 12; ++x) for (int y = -2; y <= 10; ++y) {
            const double angle = turn*6.2831853071795864769/64;
            const std::array<GroundClipPoint,4> local = Box(-0.5,-0.5,0.5,0.5);
            std::array<GroundClipPoint,4> quad{};
            for (unsigned i = 0; i < quad.size(); ++i) {
                quad[i] = {x*80.0+0.125+(local[i].x*std::cos(angle)-local[i].y*std::sin(angle))*scale,
                           y*70.0+0.25+(local[i].x*std::sin(angle)+local[i].y*std::cos(angle))*scale*tilt};
            }
            const bool keep = GroundQuadMayTouchViewport(quad,900,650);
            const bool oracle = OracleTouches(quad,900,650,2);
            if (oracle) ++oracleVisible;
            if (!keep) ++rejected;
            Check(!oracle || keep,"no false-negative against independent polygon clipping");
            Check(!keep || GroundQuadMayTouchViewport(quad,900,650,3),"larger AA margin never removes geometry");
            if (!keep) Check(!OracleTouches(quad,900,650,0),"every rejected quad also misses actual viewport");
        }
    Check(rejected > 10000,"fixture covers actual offscreen rejections");
    Check(oracleVisible > 10000,"fixture covers actual visible quads");
    std::cout << checks << " checks, " << failures << " failures; " << rejected << " rejected, " << oracleVisible << " polygon-visible fixtures\n";
    return failures ? 1 : 0;
}
