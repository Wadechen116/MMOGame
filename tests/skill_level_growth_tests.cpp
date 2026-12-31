#include "SkillLevelGrowth.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace {
using namespace SkillLevelGrowth;
unsigned checks = 0;
void Check(bool condition, int line)
{
    ++checks;
    if (!condition) { std::fprintf(stderr, "FAIL skill level growth line %d\n", line); std::exit(1); }
}
#define CHECK(value) Check(bool(value), __LINE__)

bool Same(const Resolved& a, const Resolved& b)
{
    return a.skillId == b.skillId && a.level == b.level && a.castRange == b.castRange &&
        a.areaRadius == b.areaRadius && a.anchor == b.anchor && a.damaging == b.damaging;
}

void CatalogAndMonotonicGrowth()
{
    const std::array<double, 16> radius{{0,3,0,0,0,2.5,0,3.5,0,1.75,0,3,0,0,0,0}};
    for (uint32_t id = 1; id <= 16; ++id) {
        const double baseRadius = radius[id - 1];
        const bool support = id == 3 || id == 7 || id == 11 || id == 14;
        const Anchor anchor = id == 2 ? Anchor::Caster : (baseRadius > 0 ? Anchor::Target : Anchor::None);
        Resolved previous;
        CHECK(Resolve(id, 1, 10, previous));
        CHECK(previous.skillId == id && previous.level == 1);
        CHECK(previous.castRange == 10 && previous.areaRadius == baseRadius);
        for (uint32_t level = 1; level <= 1000; ++level) {
            Resolved current;
            CHECK(Resolve(id, level, 10, current));
            CHECK(current.skillId == id && current.level == level);
            CHECK(current.anchor == anchor && current.damaging == !support);
            CHECK(current.castRange >= previous.castRange && current.castRange <= 15);
            CHECK(current.areaRadius >= previous.areaRadius && current.areaRadius <= 6.125);
            if (!baseRadius) CHECK(current.areaRadius == 0 && current.anchor == Anchor::None);
            if (level > 1) {
                CHECK(current.castRange > previous.castRange);
                if (baseRadius) CHECK(current.areaRadius > previous.areaRadius);
            }
            previous = current;
        }
        CHECK(previous.castRange == 15);
        CHECK(previous.areaRadius == baseRadius * 1.75);
        CHECK(previous.damaging == !support);
        for (uint32_t level : {100u, 101u, 999u, 1000u}) {
            Resolved current, before;
            CHECK(Resolve(id, level, MaxBaseCastRange, current));
            CHECK(Resolve(id, level - 1, MaxBaseCastRange, before));
            CHECK(current.castRange > before.castRange && current.castRange <= 1536);
        }
    }
    Resolved poison;
    CHECK(Resolve(15, 1000, 1.5, poison));
    CHECK(poison.damaging && poison.areaRadius == 0 && poison.anchor == Anchor::None);
    Resolved zero;
    CHECK(Resolve(2, 1000, 0, zero));
    CHECK(zero.castRange == 0 && zero.areaRadius == 5.25 && zero.anchor == Anchor::Caster);
}

void InvalidResolutionPreservesOutput()
{
    Resolved out;
    CHECK(Resolve(8, 900, 7, out));
    const auto original = out;
    for (uint32_t invalid : {0u, 17u, std::numeric_limits<uint32_t>::max()}) {
        CHECK(!Resolve(invalid, 1, 2, out)); CHECK(Same(out, original));
    }
    for (uint32_t invalid : {0u, 1001u, std::numeric_limits<uint32_t>::max()}) {
        CHECK(!Resolve(1, invalid, 2, out)); CHECK(Same(out, original));
    }
    for (double invalid : {-1.0, MaxBaseCastRange + 0.001, std::numeric_limits<double>::max(),
                           std::numeric_limits<double>::infinity(),
                           -std::numeric_limits<double>::infinity(),
                           std::numeric_limits<double>::quiet_NaN()}) {
        CHECK(!Resolve(2, 1, invalid, out)); CHECK(Same(out, original));
    }
    CHECK(Resolve(1, 1, std::numeric_limits<double>::denorm_min(), out));
    CHECK(out.castRange == std::numeric_limits<double>::denorm_min());
}

// Independent floor oracle uses quotient/remainder before applying growth,
// avoiding the implementation's combined numerator arithmetic.
int32_t Expected(int32_t base, int32_t multiplier, uint32_t level)
{
    const int64_t product = static_cast<int64_t>(base) * multiplier;
    constexpr int64_t denominator = 99900;
    const int64_t growth = static_cast<int64_t>(level) + 998;
    const int64_t value = (product / denominator) * growth +
        ((product % denominator) * growth) / denominator;
    return value > MaxDamage ? MaxDamage : static_cast<int32_t>(value);
}

void DamageFloorSaturationAndMonotonicity()
{
    int32_t out = -1;
    CHECK(ScaleDamage(1, 99, 1, out) && out == 0);
    CHECK(ScaleDamage(1, 99, 1000, out) && out == 1); // Do not floor baseline first.
    CHECK(ScaleDamage(101, 150, 1, out) && out == 151);
    CHECK(ScaleDamage(101, 150, 1000, out) && out == 303);
    CHECK(ScaleDamage(12345, 100, 1, out) && out == 12345);
    CHECK(ScaleDamage(12345, 100, 1000, out) && out == 24690);
    CHECK(ScaleDamage(MaxDamage, 100, 1, out) && out == MaxDamage);
    CHECK(ScaleDamage(std::numeric_limits<int32_t>::max(), 10000, 1000, out) && out == MaxDamage);
    CHECK(ScaleDamage(0, 10000, 1000, out) && out == 0);
    CHECK(ScaleDamage(std::numeric_limits<int32_t>::max(), 0, 1000, out) && out == 0);
    for (int32_t base : {0, 1, 3, 101, 505, 10001, 499999999, MaxDamage, std::numeric_limits<int32_t>::max()}) {
        for (int32_t multiplier : {0, 1, 99, 100, 110, 150, 500, 9999, 10000}) {
            int32_t previous = -1;
            for (uint32_t level = 1; level <= 1000; ++level) {
                CHECK(ScaleDamage(base, multiplier, level, out));
                CHECK(out == Expected(base, multiplier, level));
                CHECK(out >= previous && out >= 0 && out <= MaxDamage);
                previous = out;
            }
        }
    }
    // The input and output may alias without changing the numeric result.
    out = 101;
    CHECK(ScaleDamage(out, 150, 1000, out) && out == 303);
}

void InvalidDamagePreservesOutput()
{
    int32_t out = 7654321;
    for (int32_t invalid : {-1, std::numeric_limits<int32_t>::min()}) {
        CHECK(!ScaleDamage(invalid, 100, 1, out) && out == 7654321);
    }
    for (int32_t invalid : {-1, 10001, std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max()}) {
        CHECK(!ScaleDamage(100, invalid, 1, out) && out == 7654321);
    }
    for (uint32_t invalid : {0u, 1001u, std::numeric_limits<uint32_t>::max()}) {
        CHECK(!ScaleDamage(100, 100, invalid, out) && out == 7654321);
    }
}
} // namespace

int main()
{
    CatalogAndMonotonicGrowth();
    InvalidResolutionPreservesOutput();
    DamageFloorSaturationAndMonotonicity();
    InvalidDamagePreservesOutput();
    std::printf("PASS skill level growth: %u checks\n", checks);
}
