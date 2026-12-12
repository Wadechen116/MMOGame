#include "MonsterAttackRules.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>

namespace {
unsigned checks = 0;
void Check(bool ok, int line)
{
    ++checks;
    if (!ok) { std::fprintf(stderr, "FAIL monster cone line %d\n", line); std::exit(1); }
}
#define CHECK(value) Check(bool(value), __LINE__)
using MonsterAttackRules::InCone;
constexpr double Pi = 3.141592653589793238462643383279502884;

void CardinalAndBoundaries()
{
    CHECK(MonsterAttackRules::ConeDegrees == 120 && MonsterAttackRules::HalfAngleDegrees == 60);
    CHECK(MonsterAttackRules::Reach(8) == 4);
    constexpr std::array<double, 7> lengths{{2, 3, 3, 4, 5, 8, 10}};
    for (uint8_t type = 0; type < lengths.size(); ++type) {
        CHECK(MonsterAttackRules::BodyLength(type) == lengths[type]);
        CHECK(MonsterAttackRules::Reach(MonsterAttackRules::BodyLength(type)) == lengths[type] * 0.5);
    }
    CHECK(MonsterAttackRules::BodyLength(7) == 0);
    CHECK(MonsterAttackRules::BodyLength(255) == 0);
    CHECK(!InCone(0, 0, 1, 0, MonsterAttackRules::BodyLength(255), 0, 0));
    CHECK(InCone(0, 0, 1, 0, 8, 4, 0));
    CHECK(!InCone(0, 0, 1, 0, 8, std::nextafter(4.0, 5.0), 0));
    CHECK(!InCone(0, 0, 1, 0, 8, -1, 0));
    CHECK(!InCone(0, 0, 1, 0, 8, 0, 1));
    CHECK(InCone(0, 0, 1, 0, 8, 0, 0));
    for (double sign : {-1.0, 1.0}) {
        const double edge = sign * Pi / 3;
        CHECK(InCone(0, 0, 1, 0, 8, 4 * std::cos(edge), 4 * std::sin(edge)));
        CHECK(InCone(0, 0, 1, 0, 8, 2 * std::cos(edge), 2 * std::sin(edge)));
        CHECK(!InCone(0, 0, 1, 0, 8, 2 * std::cos(edge + sign * 1e-10), 2 * std::sin(edge + sign * 1e-10)));
        CHECK(InCone(0, 0, 1, 0, 8, 2 * std::cos(edge - sign * 1e-10), 2 * std::sin(edge - sign * 1e-10)));
    }
    for (double facing : {0.0, Pi / 4, Pi / 2, Pi, -Pi / 2, -2.314}) {
        for (double scale : {0.01, 1.0, 1337.0}) {
            const double fx = scale * std::cos(facing), fy = scale * std::sin(facing);
            for (double offset : {-Pi / 3, 0.0, Pi / 3}) {
                // Test the angle edge inside the radius: trig-generated points
                // at nominal radius3 can round outside a strict radial edge.
                CHECK(InCone(0, 0, fx, fy, 6, 2 * std::cos(facing + offset), 2 * std::sin(facing + offset)));
            }
            CHECK(!InCone(0, 0, fx, fy, 6, -std::cos(facing), -std::sin(facing)));
        }
    }
    CHECK(InCone(500, -600, 3, 3, 10, 503, -597));
    CHECK(!InCone(500, -600, 3, 3, 10, 504, -596));
    CHECK(InCone(0, 0, 3, 4, 10, 3, 4)); // Exactly representable 3-4-5 radial edge.
    CHECK(!InCone(0, 0, 3, 4, 10, 3, 4 + 1e-10));
    CHECK(InCone(50, -50, 3, 4, 10, 53, -46));
}

void InvalidAndExtremeInputs()
{
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    for (double bad : {nan, inf, -inf}) {
        CHECK(!InCone(bad, 0, 1, 0, 2, 0, 0));
        CHECK(!InCone(0, bad, 1, 0, 2, 0, 0));
        CHECK(!InCone(0, 0, bad, 0, 2, 0, 0));
        CHECK(!InCone(0, 0, 1, bad, 2, 0, 0));
        CHECK(!InCone(0, 0, 1, 0, bad, 0, 0));
        CHECK(!InCone(0, 0, 1, 0, 2, bad, 0));
        CHECK(!InCone(0, 0, 1, 0, 2, 0, bad));
        CHECK(MonsterAttackRules::Reach(bad) == 0);
    }
    CHECK(!InCone(0, 0, 0, 0, 2, 0, 0));
    CHECK(!InCone(0, 0, 1, 0, 0, 0, 0));
    CHECK(!InCone(0, 0, 1, 0, -1, 0, 0));
    const double max = std::numeric_limits<double>::max();
    const double tiny = std::numeric_limits<double>::denorm_min();
    CHECK(!InCone(0, 0, 1, 0, tiny, 0, 0)); // Half length underflows to an invalid zero reach.
    CHECK(InCone(0, 0, tiny, 0, 2, 1, 0));
    CHECK(InCone(0, 0, max, max, max, max / 8, max / 8));
    CHECK(InCone(0, 0, max, 0, max, max / 2, 0));
    CHECK(!InCone(0, 0, max, max, max, max / 2, max / 2));
    CHECK(!InCone(-max, 0, max, 0, max, max, 0));
    CHECK(!InCone(max, 0, -max, 0, max, -max, 0));
    CHECK(InCone(0, 0, 1, 0, 2 * tiny, tiny, 0));
    CHECK(!InCone(0, 0, 1, 0, 2 * tiny, tiny, tiny));
    CHECK(!InCone(0, 0, 1, 0, 8 * tiny, tiny, 2 * tiny)); // ~63.4 degrees, despite subnormal scale.
}

void AllTargetsInTheCone()
{
    // Deliberately test every player, not just a nearest/aggro-selected victim.
    struct Target { double x, y; bool hit; };
    const std::array<Target, 9> players{{{1, 0, true}, {2, 0, true}, {1, 1, true},
        {1, -1, true}, {2, 2, true}, {0, 0, true}, {-1, 0, false}, {0, 1, false}, {4, 0, false}}};
    unsigned hitCount = 0;
    for (const auto& player : players) {
        const bool hit = InCone(0, 0, 7, 0, 6, player.x, player.y);
        CHECK(hit == player.hit);
        if (hit) ++hitCount;
    }
    CHECK(hitCount == 6);
}

void IndependentAngleOracle()
{
    std::mt19937_64 rng(0x4d4d4f434f4e45ULL);
    std::uniform_real_distribution<double> angle(-Pi, Pi), coordinate(-1000, 1000);
    std::uniform_real_distribution<double> length(0.01, 100), ratio(0.01, 1.5), facingScale(0.01, 1000);
    for (unsigned i = 0; i < 20000; ++i) {
        const double mx = coordinate(rng), my = coordinate(rng), face = angle(rng), direction = angle(rng);
        const double body = length(rng), distance = body * 0.5 * ratio(rng), scale = facingScale(rng);
        const double tx = mx + distance * std::cos(direction), ty = my + distance * std::sin(direction);
        const double fx = scale * std::cos(face), fy = scale * std::sin(face);
        // Independent angle/radius calculation, deliberately away from both
        // boundaries so the machine-rounding allowance cannot decide a case.
        const long double dx = static_cast<long double>(tx) - mx, dy = static_cast<long double>(ty) - my;
        const long double d = std::hypot(dx, dy), reach = static_cast<long double>(body) * 0.5L;
        long double diff = std::atan2(dy, dx) - std::atan2(static_cast<long double>(fy), static_cast<long double>(fx));
        diff = std::abs(std::remainder(diff, 2 * std::acos(-1.0L)));
        const long double edge = std::acos(-1.0L) / 3;
        if (std::abs(d - reach) < 1e-8L || std::abs(diff - edge) < 1e-8L) continue;
        const bool expected = d <= reach && diff <= edge;
        CHECK(InCone(mx, my, fx, fy, body, tx, ty) == expected);
    }
}
} // namespace

int main()
{
    CardinalAndBoundaries();
    InvalidAndExtremeInputs();
    AllTargetsInTheCone();
    IndependentAngleOracle();
    std::printf("PASS monster attack cone %u checks\n", checks);
}
