#include "FloatingDamage.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace {
using mmo::client::FloatingDamageQueue;
using mmo::client::HitTargetKind;
constexpr auto Player = HitTargetKind::Player;
constexpr auto Monster = HitTargetKind::Monster;
unsigned checks = 0;
void Check(bool ok, int line)
{
    ++checks;
    if (!ok) { std::fprintf(stderr, "FAIL floating damage line %d\n", line); std::exit(1); }
}
#define CHECK(value) Check(bool(value), __LINE__)

void ValidEventsAndExpiry()
{
    FloatingDamageQueue q;
    CHECK(q.Entries().empty());
    CHECK(q.Add(Monster, 7, 140, true, 12.5, -3.25, 1000));
    const auto& hit = q.Entries().front();
    CHECK(hit.kind == Monster && hit.id == 7 && hit.damage == 140 && hit.critical);
    CHECK(hit.x == 12.5 && hit.y == -3.25 && hit.bornMs == 1000 && hit.lane == 0);
    q.Prune(1899); CHECK(q.Entries().size() == 1);
    q.Prune(1900); CHECK(q.Entries().empty());
    CHECK(q.Add(Player, 7, 1, false, 0, 0, 0));
    q.Prune(899); CHECK(q.Entries().size() == 1);
    CHECK(q.Add(Player, 8, 1000000000, false, 1, 2, 900));
    CHECK(q.Entries().size() == 1 && q.Entries().front().id == 8);
}

void InvalidEventsDoNotInventOrMutateHits()
{
    FloatingDamageQueue q;
    CHECK(q.Add(Player, 1, 100, false, 1, 2, 100));
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    CHECK(!q.Add(Player, 0, 2, false, 0, 0, 100));
    CHECK(!q.Add(static_cast<HitTargetKind>(0), 1, 2, false, 0, 0, 100));
    CHECK(!q.Add(static_cast<HitTargetKind>(3), 1, 2, false, 0, 0, 100));
    CHECK(!q.Add(Player, 1, 0, true, 0, 0, 2000)); // No miss; invalid input does not prune.
    CHECK(!q.Add(Player, 1, -1, false, 0, 0, 100));
    CHECK(!q.Add(Player, 1, 1000000001, false, 0, 0, 100));
    CHECK(!q.Add(Player, 1, std::numeric_limits<int32_t>::max(), false, 0, 0, 100));
    CHECK(!q.Add(Player, 1, 2, false, nan, 0, 100));
    CHECK(!q.Add(Player, 1, 2, false, 0, nan, 100));
    CHECK(!q.Add(Player, 1, 2, false, inf, 0, 100));
    CHECK(!q.Add(Player, 1, 2, false, 0, -inf, 100));
    for (double length : {0.0,-1.0,nan,inf})
        CHECK(!q.Add(Monster,1,2,false,0,0,2000,65535,length)); // invalid metadata does not prune
    CHECK(q.Entries().size() == 1 && q.Entries().front().damage == 100 && q.Entries().front().bornMs == 100);
}

void LanesAndPerTargetLimit()
{
    FloatingDamageQueue q;
    for (int32_t value = 1; value <= 4; ++value) {
        CHECK(q.Add(Monster, 3, value, false, 0, 0, 100));
        CHECK(q.Entries().back().lane == value - 1);
    }
    CHECK(q.Add(Player, 3, 22, true, 0, 0, 100)); // Same numeric ID, separate entity kind.
    CHECK(q.Entries().back().lane == 0);
    CHECK(q.Add(Monster, 4, 33, true, 0, 0, 100));
    CHECK(q.Entries().back().lane == 0);
    CHECK(q.Add(Monster, 3, 5, true, 0, 0, 100));
    CHECK(q.Entries().size() == 6 && q.Entries().front().damage == 2);
    CHECK(q.Entries().back().lane == 0 && q.Entries().back().damage == 5);
    for (int32_t value = 6; value < 1000; ++value) {
        CHECK(q.Add(Monster, 3, value, false, 0, 0, 100));
        std::array<bool, FloatingDamageQueue::MaxPerTarget> seen{};
        unsigned count = 0;
        for (const auto& hit : q.Entries()) {
            if (hit.kind != Monster || hit.id != 3) continue;
            CHECK(hit.lane < seen.size() && !seen[hit.lane]);
            seen[hit.lane] = true;
            ++count;
        }
        CHECK(count == 4 && q.Entries().size() == 6);
    }
    q.Remove(Monster, 3);
    CHECK(q.Entries().size() == 2 && q.Entries()[0].kind == Player && q.Entries()[1].id == 4);
    q.Clear();
    for (uint64_t now = 100; now <= 400; now += 100)
        CHECK(q.Add(Monster, 9, 1, false, 0, 0, now));
    q.Prune(1000); // The first lane expires; the other three remain visible.
    CHECK(q.Entries().size() == 3 && q.Entries().front().lane == 1);
    CHECK(q.Add(Monster, 9, 2, false, 0, 0, 1000));
    CHECK(q.Entries().size() == 4 && q.Entries().back().lane == 0);
}

void GlobalCapAndRemovingTargets()
{
    FloatingDamageQueue q;
    for (uint32_t id = 1; id <= 1000; ++id) {
        CHECK(q.Add(Monster, id, 1, false, 0, 0, 10));
        CHECK(q.Entries().size() <= FloatingDamageQueue::MaxEntries);
    }
    CHECK(q.Entries().size() == 128 && q.Entries().front().id == 873 && q.Entries().back().id == 1000);
    q.Remove(Player, 1000); CHECK(q.Entries().size() == 128);
    q.Remove(Monster, 1000); CHECK(q.Entries().size() == 127);
    q.Remove(Monster, 1000); CHECK(q.Entries().size() == 127);
    q.Clear(); CHECK(q.Entries().empty());
    q.Clear(); CHECK(q.Add(Monster, 1000, 2, false, 0, 0, 10));
    CHECK(q.Entries().front().lane == 0);
}

void ReversedTimeAndOverflow()
{
    FloatingDamageQueue q;
    CHECK(q.Add(Player, 1, 1, false, 0, 0, 100));
    CHECK(q.Add(Player, 2, 1, false, 0, 0, 200));
    q.Prune(150); CHECK(q.Entries().size() == 1 && q.Entries().front().id == 1);
    CHECK(q.Add(Player, 3, 1, false, 0, 0, 50));
    CHECK(q.Entries().size() == 1 && q.Entries().front().id == 3);
    q.Prune(49); CHECK(q.Entries().empty());
    constexpr auto max = std::numeric_limits<uint64_t>::max();
    CHECK(q.Add(Monster, 1, 1, false, 0, 0, max - 899));
    q.Prune(max); CHECK(q.Entries().size() == 1);
    q.Prune(0); CHECK(q.Entries().empty()); // Wrapped/reversed time never keeps an ancient hit alive.
    CHECK(q.Add(Monster, 1, 1, false, 0, 0, max - 900));
    q.Prune(max); CHECK(q.Entries().empty());
}
} // namespace

int main()
{
    ValidEventsAndExpiry();
    InvalidEventsDoNotInventOrMutateHits();
    LanesAndPerTargetLimit();
    GlobalCapAndRemovingTargets();
    ReversedTimeAndOverflow();
    FloatingDamageQueue appearance;
    CHECK(appearance.Add(Monster, 7, 10, true, 5, 6, 100, 6, 10.0));
    CHECK(appearance.Entries().front().monsterType == 6);
    CHECK(appearance.Entries().front().x == 5 && appearance.Entries().front().y == 6);
    CHECK(appearance.Entries().front().bodyLength == 10.0);
    double resolvedLength = 7.5;
    CHECK(appearance.Add(Monster,8,20,false,1,2,100,65535,resolvedLength));
    resolvedLength = 2.0; // a later catalog revision must not alter a queued label
    CHECK(appearance.Entries().back().monsterType == 65535 && appearance.Entries().back().bodyLength == 7.5);
    CHECK(resolvedLength == 2.0 && appearance.Entries().front().bodyLength == 10.0);
    std::printf("PASS floating damage %u checks\n", checks);
}
