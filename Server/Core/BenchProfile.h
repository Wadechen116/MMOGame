#pragma once
// Scoped per-phase tick timing for bot-load profiling (owner: Claude lane). Compiled only with MMO_ENABLE_BENCH
// (a bench build); otherwise MMO_BENCH_SCOPE expands to nothing and there is no runtime cost.
// Game-thread only. Emitted as one '[PROFILE] {json}' line per metrics window (separate from the [METRICS] schema).
#include <cstdint>
#include <string>

namespace mmo::core::bench {

enum Phase : int {
    Monsters, MarkMoved, GroundItems, ApplyMotion, InterestTick, GroundViews, MovedLoop,
    MotionMonsterAoi, MotionObservers, MotionBuild, FlushOutbox, Ingress, PhaseCount
};

inline const char* PhaseName(int p)
{
    static const char* const names[PhaseCount] = { "monsters", "mark_moved", "ground_items", "apply_motion",
        "interest_tick", "ground_views", "moved_loop", "motion_monster_aoi", "motion_observers", "motion_build",
        "flush_outbox", "ingress" };
    return p >= 0 && p < PhaseCount ? names[p] : "?";
}

struct Profile {
    uint64_t totalNs[PhaseCount] = {};
    uint64_t calls[PhaseCount] = {};
    static Profile& Get() { static Profile p; return p; }
    void Reset() { *this = Profile{}; }
    std::string Json(uint64_t ticks) const
    {
        std::string s = "{\"ticks\":" + std::to_string(ticks);
        for (int i = 0; i < PhaseCount; ++i)
            s += std::string(",\"") + PhaseName(i) + "_us_per_tick\":" +
                 std::to_string(ticks ? (double)totalNs[i] / 1000.0 / (double)ticks : 0.0);
        return s + "}";
    }
};

} // namespace mmo::core::bench

#ifdef MMO_ENABLE_BENCH
#include <chrono>
namespace mmo::core::bench {
struct Scope {
    int phase;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    explicit Scope(int p) : phase(p) {}
    ~Scope()
    {
        auto& pr = Profile::Get();
        pr.totalNs[phase] += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        pr.calls[phase]++;
    }
};
} // namespace mmo::core::bench
#define MMO_BENCH_CAT2(a, b) a##b
#define MMO_BENCH_CAT(a, b) MMO_BENCH_CAT2(a, b)
#define MMO_BENCH_SCOPE(phase) ::mmo::core::bench::Scope MMO_BENCH_CAT(mmoBenchScope_, __LINE__)(::mmo::core::bench::phase)
#else
#define MMO_BENCH_SCOPE(phase) ((void)0)
#endif
