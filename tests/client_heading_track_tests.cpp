#include "HeadingTrack.h"
#include <cmath>
#include <cstdio>
#include <limits>

namespace {
int checks = 0, failures = 0;
void Check(bool value, const char* text) {
    ++checks;
    if (!value) { ++failures; std::printf("FAIL %s\n",text); }
}
using Track = mmo::client::HeadingTrack;
using Context = mmo::client::HeadingContext;
using R = Track::Result;
Context ContextOf() { return {10,20,1,30}; }
std::uint16_t Oracle(std::uint16_t a, std::uint16_t b, std::uint64_t elapsed, std::uint64_t span) {
    auto delta = std::int32_t(b) - std::int32_t(a);
    if (delta >= 32768) delta -= 65536;
    if (delta < -32768) delta += 65536;
    const long double value = static_cast<long double>(delta) * static_cast<long double>(elapsed) /
                              static_cast<long double>(span);
    return std::uint16_t(std::int32_t(a) + std::int32_t(std::round(value)));
}
}
int main() {
    const auto c = ContextOf();
    Track t;
    Check(!t.Bound() && t.Samples() == 0 && t.At(c,1,71) == 71,"unbound fallback");
    Check(t.Push(c,0,0,0) == R::ContextMismatch,"no implicit bind");
    Check(!t.Bind({}) && !t.Bound(),"invalid bind refuses");
    Check(t.Bind(c) && t.At(c,100,71) == 71,"first explicit bind");
    Check(t.Push(c,65500,1,1000) == R::Accepted,"first near-wrap heading");
    Check(t.Push(c,36,2,1100) == R::Accepted,"second near-wrap heading");
    Check(t.At(c,1050,71) == 0,"359 to1 shortest arc");
    Check(t.At(c,999,71) == 65500 && t.At(c,1100,71) == 36,"timeline edges");
    Check(t.At(c,UINT64_MAX,71) == 36,"last angle holds without spin extrapolation");
    Check(t.Bind(c) && t.Samples() == 2,"same bind idempotent");
    Check(t.Push(c,36,2,1100) == R::Duplicate && t.Samples() == 2,"exact duplicate idempotent");
    Check(t.Push(c,37,2,1100) == R::Conflict && t.At(c,1100,71) == 36,"same tick different angle rejects");
    Check(t.Push(c,36,2,1101) == R::Conflict && t.Samples() == 2,"same tick different time rejects");
    Check(t.Push(c,0,1,1200) == R::Stale && t.At(c,2000,71) == 36,"old tick cannot rewind");
    Check(t.Push(c,0,3,1099) == R::Invalid && t.Samples() == 2,"caller time rollback fails atomically");
    Check(t.Push(c,0,3,1100) == R::Invalid && t.Samples() == 2,"new tick equal time invalid");
    Check(t.Push(c,0,0x80000002u,1200) == R::Invalid,"ambiguous half-window refuses");
    Check(t.Push(c,100,3,3100) == R::Accepted && t.Samples() == 3,"exact maximum gap interpolates");
    Check(t.Push(c,200,4,5101) == R::Snapped && t.Samples() == 1 && t.At(c,3000,71) == 200,
          "long gap snaps rather than interpolating across a stale period");

    auto other = c; ++other.id;
    Check(t.Push(other,123,5,5200) == R::ContextMismatch && t.At(other,5200,71) == 71,"id mismatch");
    other = c; other.kind = 2;
    Check(t.Push(other,123,5,5200) == R::ContextMismatch,"same numeric id distinct kind namespace");
    other = c; ++other.worldGeneration;
    Check(t.Push(other,123,5,5200) == R::ContextMismatch,"world mismatch");
    other = c; ++other.connectionGeneration;
    Check(t.Push(other,123,5,5200) == R::ContextMismatch,"connection mismatch");
    other = c; ++other.actorGeneration;
    Check(t.Push(other,123,5,5200) == R::ContextMismatch,"same id new actor lifecycle");
    Check(t.Bind(other) && t.Samples() == 0 && t.At(other,5200,71) == 71,"new lifecycle bind clears pose");
    other.actorGeneration = 0;
    Check(!t.Bind(other) && t.Bound() && t.Samples() == 0,"explicit retired lifecycle0 refuses atomically");
    Check(ContextOf().actorGeneration == 1 && Track::Valid(ContextOf()),"player default actor epoch is1");
    Check(t.Bind(c),"restore original caller context");
    Check(t.Push(c,100,0xffffffffu,100) == R::Accepted,"tick max is valid");
    Check(t.Push(c,200,0,200) == R::Accepted,"tick wraps through zero");
    Check(t.Push(c,50,0xffffffffu,300) == R::Stale,"pre-wrap tick ignored");
    Check(t.Relocate(c,400,0,200) == R::Snapped && t.Samples() == 1 && t.At(c,150,71) == 400,
          "teleport snaps history with floor");
    Check(t.Push(c,200,0,200) == R::Conflict && t.At(c,200,71) == 400,"pre-teleport same tick cannot restore old pose");
    Check(t.Relocate(c,1,0xffffffffu,300) == R::Stale && t.At(c,300,71) == 400,"relocation cannot move floor backward");
    Check(t.Relocate(c,1,0x80000000u,300) == R::Invalid,"relocation half-window refuses");
    Check(t.Relocate(c,1,1,199) == R::Invalid && t.At(c,300,71) == 400,"relocation time rollback refuses");
    Check(t.Relocate(c,1,1,200) == R::Invalid,"relocation newer tick equal time refuses");
    Check(t.Push(c,500,1,300) == R::Accepted,"post-relocation update resumes");
    for (std::uint32_t i = 2; i < 100; ++i) Check(t.Push(c,std::uint16_t(i),i,300+i*10) == R::Accepted,"bounded history append");
    Check(t.Samples() == Track::Capacity && t.At(c,0,71) == 68 && t.At(c,UINT64_MAX,71) == 99,"evicted prefix and fixed capacity");
    t.Unbind();
    Check(!t.Bound() && t.Samples() == 0 && t.At(c,400,71) == 71,"AOI leave unbind clears history");

    Check(Track::ShortestArc(0,32768) == -32768 && Track::ShortestArc(32768,0) == -32768,"fixed half-circle tie");
    const std::uint16_t pairs[][2] = {{65500,36},{36,65500},{0,32768},{32768,0},{32766,32770},{32770,32766},{0,65535},{65535,0}};
    for (const auto& pair : pairs) {
        Track track; track.Bind(c); track.Push(c,pair[0],10,100); track.Push(c,pair[1],11,2100);
        for (std::uint64_t elapsed = 0; elapsed <= 2000; ++elapsed)
            Check(track.At(c,100+elapsed,71) == Oracle(pair[0],pair[1],elapsed,2000),"independent shortest-arc interpolation oracle");
    }
    std::uint64_t data = 0x3a54c271e697b8dfULL;
    for (unsigned i = 0; i < 1000; ++i) {
        data ^= data << 13; data ^= data >> 7; data ^= data << 17; // deterministic test data only
        const auto a = std::uint16_t(data), b = std::uint16_t(data >> 32);
        const auto span = std::uint64_t(1 + (data % 2000));
        const auto elapsed = (data >> 17) % (span + 1);
        Track track; track.Bind(c); track.Push(c,a,0,UINT64_MAX-span); track.Push(c,b,1,UINT64_MAX);
        Check(track.At(c,UINT64_MAX-span+elapsed,71) == Oracle(a,b,elapsed,span),"u64 near-overflow randomized oracle");
    }
    std::printf("client_heading_track_tests: %d checks, %d failures\n",checks,failures);
    return failures ? 1 : 0;
}
