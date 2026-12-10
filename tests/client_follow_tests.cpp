#include "Follow.h"
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace {
using mmo::client::PartyFollow;
using mmo::client::FollowPoint;
unsigned checks = 0;
void Check(bool value,int line)
{
    ++checks;
    if (!value) { std::fprintf(stderr,"FAIL client follow line %d\n",line); std::exit(1); }
}
#define CHECK(value) Check(bool(value),__LINE__)
double Distance(FollowPoint a,FollowPoint b) { return std::hypot(a.x-b.x,a.y-b.y); }
}

int main()
{
    PartyFollow a,b;
    CHECK(!a.Start(0,1,1,0)); CHECK(!a.Start(1,0,1,0)); CHECK(!a.Start(1,1,0,0));
    CHECK(a.Start(20,3,5,1000)); CHECK(b.Start(30,4,6,1000));
    a.Stop(); CHECK(a.Target() == 0 && b.Target() == 30);
    CHECK(!a.Step({0,0},{20,0},1100,3));

    // Many approach directions must converge without crossing the personal
    // space boundary, including a delayed event loop on every seventh step.
    for (int x = -8; x <= 8; ++x) for (int y = -8; y <= 8; ++y) {
        if (!x && !y) continue;
        PartyFollow follow; CHECK(follow.Start(2,1,1,0));
        FollowPoint origin{50,50},target{50+double(x),50+double(y)};
        uint64_t now = 0;
        for (unsigned step = 0; step < 80; ++step) {
            now += step%7 == 0 ? 10000 : 100;
            const auto before = Distance(origin,target);
            const auto move = follow.Step(origin,target,now,3);
            if (!move) { CHECK(before <= 1.5001); break; }
            CHECK(std::isfinite(move->position.x) && std::isfinite(move->position.y));
            CHECK(Distance(origin,move->position) <= .3+1e-10);
            CHECK(Distance(move->position,target) >= 1.5-1e-10);
            CHECK(Distance(move->position,target) < before);
            CHECK(move->direction <= 3);
            origin = move->position;
        }
        CHECK(Distance(origin,target) <= 1.5001);
        CHECK(follow.Target() == 2); // Waiting retains the selected target.
        CHECK(follow.Step(origin,{target.x+5,target.y},now+100,3).has_value());
    }

    PartyFollow timed; CHECK(timed.Start(2,1,1,500));
    CHECK(!timed.Step({0,0},{10,0},599,3));
    CHECK(timed.Step({0,0},{10,0},600,3).has_value());
    CHECK(!timed.Step({0,0},{10,0},600,3));
    CHECK(!timed.Step({0,0},{10,0},1,3)); // Clock rollback cannot earn credit.
    CHECK(!timed.Step({0,0},{10,0},100,3));
    CHECK(timed.Step({0,0},{10,0},101,3).has_value());
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    uint64_t time = 1000;
    for (double invalid : {nan,inf,-inf}) {
        CHECK(!timed.Step({invalid,0},{10,0},time+=100,3));
        CHECK(!timed.Step({0,0},{invalid,0},time+=100,3));
        CHECK(!timed.Step({0,0},{10,0},time+=100,invalid));
    }
    CHECK(!timed.Step({0,0},{10,0},time+=100,0));
    CHECK(!timed.Step({0,0},{10,0},time+=100,-1));
    CHECK(!timed.Step({0,0},{1,0},time+=100,3));
    CHECK(!timed.Step({0,0},{1.5,0},time+=100,3));
    CHECK(timed.Step({0,0},{1.501,0},time+=100,3).has_value());
    std::printf("PASS client follow: %u checks\n",checks);
}
