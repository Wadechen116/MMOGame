#include "RemoteFacing.h"
#include <iostream>
#include <limits>
#include <cmath>
using mmo::client::HeadingContext;
using mmo::client::RemoteFacingTrack;
using R = RemoteFacingTrack::Result;
static int checks = 0,failures = 0;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::cerr << __LINE__ << ": " #x "\n"; } } while (false)
static bool same(mmo::client::Point a,mmo::client::Point b)
{ return a.x == b.x && a.y == b.y; }
int main()
{
    const HeadingContext a{1,1,1,77,1};
    const mmo::client::Point fallback{9,8};
    RemoteFacingTrack t;
    CHECK(t.Push(a,{50,50},3,100,0) == R::ContextMismatch);
    CHECK(same(t.At(a,0,fallback,123).position,fallback));
    CHECK(t.At(a,0,fallback,123).heading == 123);
    CHECK(t.Bind(a)); CHECK(t.Samples() == 0);
    CHECK(t.Push(a,{50,50},3,100,0) == R::Accepted);
    CHECK(t.Push(a,{50,49},0,103,100) == R::Accepted);
    auto p = t.At(a,50,fallback,123);
    CHECK(same(p.position,{50,49.5f})); CHECK(p.heading == 57344);
    CHECK(t.At(a,0,fallback,123).heading == 0);
    CHECK(t.At(a,100,fallback,123).heading == 49152);
    // Zero displacement holds accepted facing even when a later fallback changes.
    CHECK(t.Push(a,{50,49},1,106,200) == R::Accepted);
    CHECK(t.At(a,150,fallback,123).heading == 49152);
    CHECK(t.Push(a,{49,49},2,109,300) == R::Accepted);
    CHECK(t.At(a,250,fallback,123).heading == 40960);
    const auto before = t.At(a,300,fallback,123);
    const auto n = t.Samples();
    CHECK(t.Push(a,{49,49},2,109,300) == R::Duplicate);
    CHECK(t.Push(a,{48.5f,49},2,109,300) == R::Conflict);
    CHECK(t.Push(a,{49,48},0,108,301) == R::Stale);
    CHECK(t.Push(a,{49,48},0,110,300) == R::Invalid);
    CHECK(t.Push(a,{49,48},0,uint32_t(109+0x80000000u),301) == R::Invalid);
    CHECK(t.Samples() == n);
    CHECK(same(t.At(a,300,fallback,123).position,before.position));
    CHECK(t.At(a,300,fallback,123).heading == before.heading);
    // No angular extrapolation; position retains the existing bounded extrapolation.
    CHECK(t.At(a,UINT64_MAX,fallback,123).heading == before.heading);
    const auto extrapolated = t.At(a,10000,fallback,123).position;
    CHECK(std::hypot(extrapolated.x-49,extrapolated.y-49) <= 0.30001);
    CHECK(t.Bind(a)); CHECK(t.Samples() == n);
    auto other = a; ++other.actorGeneration;
    CHECK(t.Push(other,{1,1},3,111,400) == R::ContextMismatch);
    CHECK(t.At(other,300,fallback,123).heading == 123);
    CHECK(t.Bind(other)); CHECK(t.Samples() == 0);
    CHECK(same(t.At(other,300,fallback,123).position,fallback));
    CHECK(t.Push(other,{2,2},1,1,1) == R::Accepted);
    CHECK(t.At(other,1,fallback,123).heading == 16384);
    auto invalid=other;invalid.connectionGeneration=0;
    CHECK(!t.Bind(invalid));CHECK(t.Samples()==1);
    t.Unbind();CHECK(t.Samples()==0);CHECK(t.At(other,1,fallback,123).heading==123);
    // Position's exact three-unit discontinuity and heading's gap policy cut both histories.
    CHECK(t.Bind(a));CHECK(t.Push(a,{0,0},3,1,0)==R::Accepted);
    CHECK(t.Push(a,{3,0},3,2,100)==R::Accepted);
    CHECK(same(t.At(a,50,fallback,123).position,{1.5f,0}));CHECK(t.Samples()==2);
    CHECK(t.Push(a,{6.001f,0},3,3,200)==R::Snapped);
    CHECK(t.Samples()==1);CHECK(same(t.At(a,0,fallback,123).position,{6.001f,0}));
    CHECK(t.At(a,0,fallback,123).heading==0);
    t.Unbind();CHECK(t.Bind(a));CHECK(t.Push(a,{10,10},3,1,100)==R::Accepted);
    CHECK(t.Push(a,{10,11},1,2,2100)==R::Accepted);CHECK(t.Samples()==2);
    CHECK(t.At(a,1100,fallback,123).heading==8192);
    CHECK(t.Push(a,{9,11},2,3,4101)==R::Snapped);
    CHECK(t.Samples()==1);CHECK(same(t.At(a,1100,fallback,123).position,{9,11}));
    CHECK(t.At(a,1100,fallback,123).heading==32768);
    // Tick zero after wrap is legal; accepted absolute millisecond time remains external.
    t.Unbind();CHECK(t.Bind(a));CHECK(t.Push(a,{0,0},0,UINT32_MAX,UINT64_MAX-100)==R::Accepted);
    CHECK(t.Push(a,{1,0},3,0,UINT64_MAX)==R::Accepted);
    CHECK(t.At(a,UINT64_MAX-50,fallback,123).heading==57344);
    CHECK(same(t.At(a,UINT64_MAX-50,fallback,123).position,{0.5f,0}));
    CHECK(t.Push(a,{2,0},3,1,0)==R::Invalid);
    // Invalid pose/direction does not create samples or mutate the accepted pair.
    const auto held=t.At(a,UINT64_MAX,fallback,123);
    CHECK(t.Push(a,{std::numeric_limits<float>::infinity(),0},3,1,UINT64_MAX)==R::Invalid);
    CHECK(t.Push(a,{0,std::numeric_limits<float>::quiet_NaN()},3,1,UINT64_MAX)==R::Invalid);
    CHECK(t.Push(a,{0,0},4,1,UINT64_MAX)==R::Invalid);
    CHECK(t.At(a,UINT64_MAX,fallback,123).heading==held.heading);
    CHECK(same(t.At(a,UINT64_MAX,fallback,123).position,held.position));
    // Fixed cardinal sequence exercises turns, tie direction and bounded sample storage.
    t.Unbind();CHECK(t.Bind(a));
    for (uint32_t i=0;i<100;++i) {
        const mmo::client::Point point{float(i%2),float(i/2)};
        CHECK(t.Push(a,point,3,i,uint64_t(i)*50)==R::Accepted);
        CHECK(t.Samples()<=mmo::client::HeadingTrack::Capacity);
    }
    CHECK(t.Samples()==32);
    CHECK(RemoteFacingTrack::Cardinal(0)==49152);CHECK(RemoteFacingTrack::Cardinal(1)==16384);
    CHECK(RemoteFacingTrack::Cardinal(2)==32768);CHECK(RemoteFacingTrack::Cardinal(3)==0);
    std::cout << "client_remote_facing_tests: " << checks << " checks, " << failures << " failures\n";
    return failures?1:0;
}
