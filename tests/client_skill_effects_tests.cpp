#include "SkillEffects.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <set>

namespace {
using namespace mmo::client;
unsigned checks = 0;
void Check(bool condition, int line)
{
    ++checks;
    if (!condition) { std::fprintf(stderr, "FAIL skill effects line %d\n", line); std::exit(1); }
}
#define CHECK(value) Check(bool(value), __LINE__)

SkillEffectEvent Event(int characterClass = 0, int slot = 0, uint64_t started = 100)
{
    SkillEffectEvent event;
    event.actorId = 7;
    event.characterClass = characterClass;
    event.slot = slot;
    event.skillId = static_cast<uint32_t>(characterClass * 4 + slot + 1);
    event.originX = -12.5; event.originY = 0.25;
    event.targetX = 4; event.targetY = -5;
    event.startedMs = started;
    return event;
}

void CatalogAndGrowth()
{
    std::set<uint32_t> colors;
    SkillEffectQueue queue;
    for (int characterClass = 0; characterClass < 4; ++characterClass) {
        for (int slot = 0; slot < 4; ++slot) {
            auto previous = DescribeSkillEffect(characterClass, slot, 1);
            CHECK(previous.lifetimeMs > 0);
            CHECK(colors.insert(previous.primaryRgb).second);
            CHECK(previous.primaryRgb <= 0xffffff && previous.secondaryRgb <= 0xffffff);
            for (int level = 1; level <= 1000; ++level) {
                const auto current = DescribeSkillEffect(characterClass, slot, level);
                CHECK(current.radiusTiles >= previous.radiusTiles && current.radiusTiles <= 4.5);
                CHECK(current.particles >= previous.particles && current.particles <= 144);
                CHECK(current.layers >= previous.layers && current.layers <= 5);
                CHECK(current.brightness >= previous.brightness && current.brightness <= 1.0);
                CHECK(current.lifetimeMs >= previous.lifetimeMs && current.lifetimeMs <= 1400);
                CHECK(current.primaryRgb == previous.primaryRgb && current.secondaryRgb == previous.secondaryRgb);
                auto event = Event(characterClass, slot);
                event.level = level;
                CHECK(queue.Add(event, 100) != 0);
                CHECK(queue.Events().back().skillId == static_cast<uint32_t>(characterClass * 4 + slot + 1));
                previous = current;
            }
            const auto low = DescribeSkillEffect(characterClass, slot, std::numeric_limits<int>::min());
            const auto high = DescribeSkillEffect(characterClass, slot, std::numeric_limits<int>::max());
            CHECK(low.radiusTiles == DescribeSkillEffect(characterClass, slot, 1).radiusTiles);
            CHECK(high.radiusTiles == previous.radiusTiles);
            CHECK(high.radiusTiles > low.radiusTiles && high.particles > low.particles);
            CHECK(high.layers > low.layers && high.brightness > low.brightness);
            for (int level : {100, 101, 999, 1000}) {
                const auto current = DescribeSkillEffect(characterClass, slot, level);
                const auto before = DescribeSkillEffect(characterClass, slot, level - 1);
                CHECK(current.radiusTiles > before.radiusTiles);
                CHECK(current.brightness > before.brightness);
            }
            const auto beyond = DescribeSkillEffect(characterClass, slot, 1001);
            CHECK(beyond.radiusTiles == high.radiusTiles && beyond.particles == high.particles);
            CHECK(beyond.layers == high.layers && beyond.brightness == high.brightness);
        }
    }
    CHECK(queue.Events().size() == SkillEffectQueue::MaxEntries);
    for (const int invalid : {-1, 4, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()}) {
        CHECK(DescribeSkillEffect(invalid, 0, 1).lifetimeMs == 0);
        CHECK(DescribeSkillEffect(0, invalid, 1).lifetimeMs == 0);
    }
}

void ValidationAndGenericImpact()
{
    SkillEffectQueue queue;
    CHECK(queue.Add(Event(), 100) == 1);
    auto reject = [&queue](SkillEffectEvent event) {
        CHECK(queue.Add(event, 100) == 0);
        CHECK(queue.Events().size() == 1 && queue.Events().front().serial == 1);
    };
    auto event = Event(); event.actorId = 0; reject(event);
    event = Event(); event.skillId = 0; reject(event); // Normal attack never enters.
    event = Event(); event.skillId = 2; reject(event); // No cross-slot identity.
    event = Event(); event.characterClass = 4; reject(event);
    event = Event(); event.characterClass = -1; reject(event);
    event = Event(); event.slot = 4; reject(event);
    event = Event(); event.slot = -1; reject(event);
    event = Event(); event.phase = static_cast<SkillEffectPhase>(255); reject(event);
    for (double invalid : {std::numeric_limits<double>::infinity(),
                           -std::numeric_limits<double>::infinity(),
                           std::numeric_limits<double>::quiet_NaN(),
                           SkillEffectQueue::MaxCoordinate + 1, -SkillEffectQueue::MaxCoordinate - 1}) {
        event = Event(); event.originX = invalid; reject(event);
        event = Event(); event.originY = invalid; reject(event);
        event = Event(); event.targetX = invalid; reject(event);
        event = Event(); event.targetY = invalid; reject(event);
    }
    event = Event(); event.genericImpact = true; reject(event); // Neither a cast nor exact ID.
    event.skillId = 0; reject(event); // Generic cast still forbidden.
    event.phase = SkillEffectPhase::Impact;
    CHECK(queue.Add(event, 100) == 2);
    CHECK(queue.Events().back().genericImpact && queue.Events().back().skillId == 0);
    queue.Remove(2);
    event.slot = 1; reject(event);
    event = Event(); event.level = -9; event.serial = 999;
    event.originX = -SkillEffectQueue::MaxCoordinate; event.targetY = SkillEffectQueue::MaxCoordinate;
    CHECK(queue.Add(event, 100) == 3);
    CHECK(queue.Events().back().level == 1 && queue.Events().back().serial == 3);
    event.level = 1001; event.phase = SkillEffectPhase::Impact;
    CHECK(queue.Add(event, 100) == 4);
    CHECK(queue.Events().back().level == 1000 && queue.Events().back().phase == SkillEffectPhase::Impact);
}

bool Near(double actual, double expected, double tolerance = 1e-12)
{ return std::abs(actual - expected) <= tolerance; }

void WorldFacingGeometryAndSnapshots()
{
    static constexpr std::array<uint32_t, 5> anchored{{2, 3, 7, 11, 14}};
    for (uint32_t skill = 1; skill <= 16; ++skill)
        CHECK(IsCasterAnchoredSkillEffect(skill) ==
              (std::find(anchored.begin(), anchored.end(), skill) != anchored.end()));
    for (const uint32_t invalid : {uint32_t(0), uint32_t(17), std::numeric_limits<uint32_t>::max()})
        CHECK(!IsCasterAnchoredSkillEffect(invalid));
    CHECK(NormalizeSkillFacing(0) == 0);
    CHECK(Near(NormalizeSkillFacing(2 * SkillEffectPi), 0));
    CHECK(Near(NormalizeSkillFacing(-2 * SkillEffectPi), 0));
    CHECK(Near(NormalizeSkillFacing(3 * SkillEffectPi), -SkillEffectPi));
    CHECK(Near(NormalizeSkillFacing(-3 * SkillEffectPi), SkillEffectPi));
    CHECK(std::isfinite(NormalizeSkillFacing(std::numeric_limits<double>::max())));
    for (const double invalid : {std::numeric_limits<double>::quiet_NaN(),
                                 std::numeric_limits<double>::infinity(),
                                 -std::numeric_limits<double>::infinity()}) {
        CHECK(!std::isfinite(NormalizeSkillFacing(invalid)));
        SkillEffectQueue queue;
        auto event = Event(); event.facingRadians = invalid;
        CHECK(queue.Add(event, 100) == 0);
        CHECK(queue.Events().empty());
    }
    // One origin and eight compass points: facing remains in world coordinates
    // and is independent of an arbitrary camera yaw.
    static constexpr std::array<std::array<double, 2>, 8> directions{{
        {{1, 0}}, {{1, 1}}, {{0, 1}}, {{-1, 1}},
        {{-1, 0}}, {{-1, -1}}, {{0, -1}}, {{1, -1}}
    }};
    for (std::size_t i = 0; i < directions.size(); ++i) {
        const double expected = NormalizeSkillFacing(double(i) * SkillEffectPi / 4);
        const auto& direction = directions[i];
        const double heading = ResolveSkillFacing(15, -4, 15 + direction[0], -4 + direction[1], 0.73);
        CHECK(Near(NormalizeSkillFacing(heading - expected), 0));
        const auto forward = SkillEffectOffset(1, 0, heading);
        const auto side = SkillEffectOffset(0, 1, heading);
        CHECK(Near(forward[0], std::cos(expected)));
        CHECK(Near(forward[1], std::sin(expected)));
        CHECK(Near(side[0], -std::sin(expected)));
        CHECK(Near(side[1], std::cos(expected)));
        CHECK(Near(forward[0] * side[0] + forward[1] * side[1], 0));
        const auto point = SkillEffectOffset(2.5, -1.75, heading);
        const auto inverse = SkillEffectOffset(point[0], point[1], -heading);
        CHECK(Near(inverse[0], 2.5)); CHECK(Near(inverse[1], -1.75));
        CHECK(Near(std::hypot(point[0], point[1]), std::hypot(2.5, 1.75)));
    }
    CHECK(Near(ResolveSkillFacing(3, 4, 3, 4, SkillEffectPi / 3), SkillEffectPi / 3));
    CHECK(Near(ResolveSkillFacing(3, 4, 3, 4, 2 * SkillEffectPi + 0.47), 0.47));
    CHECK(Near(ResolveSkillFacing(0, 0, 0.001, 0, -SkillEffectPi / 2), -SkillEffectPi / 2));
    CHECK(Near(ResolveSkillFacing(0, 0, 0.001001, 0, -SkillEffectPi / 2), 0));
    CHECK(!std::isfinite(ResolveSkillFacing(0, 0, 0, 0, std::numeric_limits<double>::quiet_NaN())));
    CHECK(!std::isfinite(ResolveSkillFacing(0, 0, std::numeric_limits<double>::infinity(), 0, 0)));

    SkillEffectQueue queue;
    auto event = Event(); event.facingRadians = 2 * SkillEffectPi + 0.625;
    CHECK(queue.Add(event, 100) != 0);
    CHECK(Near(queue.Events().front().facingRadians, 0.625));
    event.facingRadians = -SkillEffectPi / 2;
    event.originX = 999; // Caller movement and later turns cannot mutate the accepted cast.
    CHECK(Near(queue.Events().front().facingRadians, 0.625));
    CHECK(queue.Events().front().originX == -12.5);
    CHECK(queue.Add(event, 100) != 0);
    CHECK(Near(queue.Events().back().facingRadians, -SkillEffectPi / 2));
    for (std::size_t i = 0; i < 1000; ++i) {
        event.facingRadians = double(i) * SkillEffectPi / 17;
        CHECK(queue.Add(event, 100) != 0);
        CHECK(queue.Events().size() <= SkillEffectQueue::MaxEntries);
        CHECK(queue.Events().back().facingRadians >= -SkillEffectPi);
        CHECK(queue.Events().back().facingRadians <= SkillEffectPi);
    }
}

void TimeAndExpiration()
{
    SkillEffectQueue queue;
    const auto lifetime = DescribeSkillEffect(0, 0, 1).lifetimeMs;
    CHECK(queue.Add(Event(), 99) == 0); // Future timestamp.
    CHECK(queue.Add(Event(), 100 + lifetime) == 0); // Already expired.
    CHECK(queue.Add(Event(), 100 + lifetime - 1) != 0);
    CHECK(queue.Events().front().startedMs == 100); // Do not rejuvenate old events.
    queue.Prune(100 + lifetime);
    CHECK(queue.Events().empty());

    // Queue order need not be expiry order (slot/lifetime differ).
    auto longEffect = Event(1, 3, 1000); longEffect.level = 1000;
    CHECK(queue.Add(longEffect, 1000) != 0);
    CHECK(queue.Add(Event(0, 0, 1000), 1000) != 0);
    queue.Prune(1650);
    CHECK(queue.Events().size() == 1 && queue.Events().front().skillId == 8);
    queue.Prune(1649); // Rewind removes even the still-old event.
    CHECK(queue.Events().empty());
    CHECK(queue.Add(Event(0, 0, 1649), 1649) != 0);
    queue.Prune(0);
    CHECK(queue.Events().empty());

    const uint64_t maximum = std::numeric_limits<uint64_t>::max();
    CHECK(queue.Add(Event(0, 0, maximum - 10), maximum) != 0);
    queue.Prune(maximum);
    CHECK(queue.Events().size() == 1);
    queue.Prune(0); // Timestamp wrap cannot keep effects alive.
    CHECK(queue.Events().empty());
    CHECK(queue.Add(Event(0, 0, 0), maximum) == 0); // Subtraction cannot overflow.
    CHECK(queue.Add(Event(0, 0, maximum), 0) == 0);
}

void BoundAndRetirement()
{
    SkillEffectQueue queue;
    for (uint64_t index = 1; index <= 10000; ++index) {
        auto event = Event(); event.actorId = static_cast<uint32_t>(index % 3 + 1);
        CHECK(queue.Add(event, 100) == index);
        CHECK(queue.Events().size() <= 64);
    }
    CHECK(queue.Events().front().serial == 9937);
    CHECK(!queue.Remove(1)); // Evicted cast cannot remove a replacement.
    CHECK(!queue.Remove(0));
    CHECK(queue.Remove(9999));
    CHECK(!queue.Remove(9999));
    queue.RemoveActor(2);
    for (const auto& event : queue.Events()) CHECK(event.actorId != 2);
    const auto size = queue.Events().size();
    queue.RemoveActor(0); CHECK(queue.Events().size() == size);
    queue.Clear(); CHECK(queue.Events().empty());
    CHECK(queue.Add(Event(), 100) == 10001); // Clear does not recycle serials.
    CHECK(!queue.Remove(10000));
    queue.RemoveActor(7); CHECK(queue.Events().empty());
}
} // namespace

int main()
{
    CatalogAndGrowth();
    ValidationAndGenericImpact();
    WorldFacingGeometryAndSnapshots();
    TimeAndExpiration();
    BoundAndRetirement();
    std::printf("PASS client skill effects: %u checks\n", checks);
}
