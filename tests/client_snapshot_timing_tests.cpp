#include "SnapshotTiming.h"

#include <cstdio>
#include <cstdlib>
#include <limits>
#include <type_traits>

namespace {
using mmo::client::SnapshotTiming;
unsigned checks = 0;
void Check(bool value, int line)
{
    ++checks;
    if (!value) { std::fprintf(stderr, "FAIL snapshot timing line %d\n", line); std::exit(1); }
}
#define CHECK(value) Check(bool(value), __LINE__)
struct Stream {
    SnapshotTiming timing;
    uint32_t tick = 100;
    uint64_t arrival = 1000;
    Stream(uint16_t hz, uint8_t cadence)
    {
        CHECK(timing.Reset(hz));
        timing.ObserveComplete(tick, arrival, true);
        for (unsigned i = 0; i < 3; ++i) Next(cadence, uint64_t(cadence) * 1000 / hz);
        CHECK(timing.CadenceKnown());
        CHECK(timing.EstimatedCadenceTicks() == cadence);
    }
    void Next(uint32_t ticks, uint64_t elapsed, bool populated = true)
    {
        tick += ticks; arrival += elapsed;
        timing.ObserveComplete(tick, arrival, populated);
    }
};

void ConfigurationAndCadence()
{
    SnapshotTiming timing;
    CHECK(timing.DelayMs() == 100);
    CHECK(!timing.CadenceKnown());
    CHECK(timing.EstimatedCadenceTicks() == 0);
    CHECK(timing.RenderTimeMs(999) == 0);
    for (uint16_t invalid : {uint16_t(0), uint16_t(121), uint16_t(65535)}) {
        CHECK(!timing.Reset(invalid));
        timing.ObserveComplete(100, 0, true);
        timing.ObserveComplete(101, 33, true);
        CHECK(timing.RenderTimeMs(9999) == 0);
        CHECK(timing.DelayMs() == 100 && !timing.CadenceKnown());
    }
    for (uint16_t hz = 1; hz <= 120; ++hz) {
        CHECK(timing.Reset(hz));
        const uint32_t unknownFloor = (std::min)(250u, (2000u + hz - 1) / hz);
        CHECK(timing.DelayMs() == (std::max)(100u, unknownFloor));
        CHECK(timing.RenderTimeMs(100000) == 0);
        for (uint8_t cadence = 1; cadence <= 4; ++cadence) {
            Stream s(hz, cadence);
            CHECK(s.timing.DelayMs() == (std::min)(250u, (2000u * cadence + hz - 1) / hz));
            CHECK(s.timing.DelayMs() <= 250);
        }
    }
    Stream s(30, 4);
    CHECK(s.timing.DelayMs() == 250); // 266.67ms floor cannot override the cap.
    s.Next(2, 66); s.Next(2, 66);
    CHECK(s.timing.EstimatedCadenceTicks() == 4);
    s.Next(2, 66);
    CHECK(s.timing.EstimatedCadenceTicks() == 2);
    CHECK(s.timing.DelayMs() == 134);
    for (unsigned i = 0; i < 10; ++i) s.Next(4, 133);
    CHECK(s.timing.EstimatedCadenceTicks() == 2); // Suppressed deltas cannot increase cadence.
}

void EmptyAndSparseSnapshots()
{
    Stream s(30, 1);
    CHECK(s.timing.DelayMs() == 67);
    s.Next(1, 5000, false); // Empty complete snapshot still reanchors time, not jitter.
    s.Next(1, 5000);
    CHECK(s.timing.DelayMs() == 67); // No pair across empty.
    for (unsigned i = 0; i < 100; ++i) s.Next(30, 1000);
    CHECK(s.timing.DelayMs() == 67);
    CHECK(s.timing.EstimatedCadenceTicks() == 1);
    s.Next(1, 33);
    CHECK(s.timing.DelayMs() == 67);
    s.timing.DiscardPair();
    s.Next(1, 10000);
    CHECK(s.timing.DelayMs() == 67); // No pair across relocation/discard either.

    SnapshotTiming unknown;
    CHECK(unknown.Reset(30));
    for (uint32_t tick = 0; tick < 900; tick += 30)
        unknown.ObserveComplete(tick, uint64_t(tick) * 1000 / 30, true);
    CHECK(!unknown.CadenceKnown() && unknown.DelayMs() == 100);
    // Candidate evidence is broken by empty snapshots and large tick gaps.
    unknown.ObserveComplete(901, 31000, true);
    unknown.ObserveComplete(902, 31033, true);
    unknown.ObserveComplete(903, 31066, false);
    unknown.ObserveComplete(904, 31099, true);
    unknown.ObserveComplete(905, 31132, true);
    CHECK(!unknown.CadenceKnown());
}

void JitterWindowAndBounds()
{
    Stream s(30, 1);
    for (unsigned i = 0; i < 64; ++i) s.Next(1, 100);
    CHECK(s.timing.DelayMs() == 134); // 67ms floor + (100-33)ms excess.
    for (unsigned i = 0; i < 64; ++i) s.Next(1, 33);
    CHECK(s.timing.DelayMs() == 67); // Fixed ring expires old samples.
    for (unsigned i = 0; i < 64; ++i) s.Next(1, 0);
    CHECK(s.timing.DelayMs() == 67); // TCP bunching is not negative jitter.
    for (unsigned i = 0; i < 3; ++i) s.Next(1, 1000);
    CHECK(s.timing.DelayMs() == 67); // Three of 64 outliers remain above nearest-rank p95.
    s.Next(1, 1000);
    CHECK(s.timing.DelayMs() == 250); // Real HOL stalls with consecutive server ticks count, but are capped.
    for (unsigned i = 0; i < 64; ++i) s.Next(1, 33);
    CHECK(s.timing.DelayMs() == 67);

    // A large arrival time cannot overflow subtraction, quantile or target delay.
    s.arrival = (std::numeric_limits<uint64_t>::max)();
    s.timing.ObserveComplete(++s.tick, s.arrival, true);
    CHECK(s.timing.DelayMs() >= 67 && s.timing.DelayMs() <= 250);
    const uint64_t render = s.timing.RenderTimeMs(s.arrival);
    CHECK(s.timing.RenderTimeMs(0) >= render);
}

void OrderingWrapAndRenderClock()
{
    SnapshotTiming timing;
    CHECK(timing.Reset(30));
    const uint32_t start = (std::numeric_limits<uint32_t>::max)() - 2;
    timing.ObserveComplete(start, 1000, true);
    CHECK(timing.RenderTimeMs(1000) == 0);
    CHECK(timing.RenderTimeMs(1200) == 100); // First completed snapshot maps to zero.
    for (uint32_t i = 1; i <= 3; ++i)
        timing.ObserveComplete(start + i, 1200 + uint64_t(i) * 33, true);
    CHECK(timing.CadenceKnown() && timing.EstimatedCadenceTicks() == 1);
    const uint64_t prior = timing.RenderTimeMs(1400);
    CHECK(timing.RenderTimeMs(1400) == prior);
    CHECK(timing.RenderTimeMs(1300) == prior);
    timing.ObserveComplete(start + 3, 999999, false); // Duplicate cannot erase the pair or move the anchor.
    timing.ObserveComplete(start + 2, 999999, false); // Old tick likewise ignored.
    timing.ObserveComplete(start + 4, 1200, false); // New tick with backwards arrival ignored.
    CHECK(timing.RenderTimeMs(1400) == prior);
    timing.ObserveComplete(start + 4, 1401, true);
    CHECK(timing.RenderTimeMs(1401) >= prior);

    Stream s(30, 1);
    uint64_t last = 0;
    for (unsigned i = 0; i < 500; ++i) {
        const uint64_t delay = i % 7 == 0 ? 300 : 33;
        s.Next(1, delay);
        for (uint64_t elapsed : {uint64_t(0), uint64_t(17), uint64_t(200), uint64_t(500)}) {
            const uint64_t now = s.arrival + elapsed;
            const uint64_t render = s.timing.RenderTimeMs(now);
            CHECK(render >= last);
            CHECK(s.timing.RenderTimeMs(now) == render); // Every entity shares the same frame time.
            last = render;
        }
        CHECK(s.timing.DelayMs() >= 67 && s.timing.DelayMs() <= 250);
        s.timing.DiscardPair();
        CHECK(s.timing.RenderTimeMs(s.arrival) >= last);
    }
    CHECK(s.timing.Reset(30)); // Reset changes time origin; monotonicity is per timeline only.
    s.timing.ObserveComplete(5, 100, true);
    CHECK(s.timing.RenderTimeMs(100) == 0);
    CHECK(!s.timing.CadenceKnown());
    CHECK(!s.timing.Reset(0));
    CHECK(s.timing.RenderTimeMs((std::numeric_limits<uint64_t>::max)()) == 0);
}
} // namespace

int main()
{
    static_assert(std::is_trivially_copyable<SnapshotTiming>::value, "Timing policy owns no heap state");
    ConfigurationAndCadence();
    EmptyAndSparseSnapshots();
    JitterWindowAndBounds();
    OrderingWrapAndRenderClock();
    std::printf("PASS snapshot timing %u checks\n", checks);
    return 0;
}
