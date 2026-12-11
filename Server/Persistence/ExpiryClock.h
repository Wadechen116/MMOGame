#pragma once
// Fail-closed DB-clock expiry arithmetic shared by every lease / admission / proof / ticket writer (owner: Claude).
//
// CheckedExpiry: expiry = nowMs + ttlMs, computed only when
//   nowMs > 0 (a zero or negative DB clock is a broken clock, never a valid base),
//   1 <= ttlMs <= maxTtlMs (the caller's own contract bound), and
//   nowMs + ttlMs <= INT64_MAX (no signed overflow: checked BEFORE the addition).
// Otherwise it returns false and the caller refuses BEFORE any write. It never saturates: a clamped far-future
// expiry would be an authority grant nobody asked for.
//
// ObserveDbClock: FIXTURE-ONLY seam. Every backend passes its fresh DB clock reading through it; with no
// ScopedTestDbClock alive (always, in production) it returns the reading unchanged. Tests use it to stand a
// synthetic clock near INT64_MAX (or a negative one) in front of the real DB clock; the DB clock itself is never
// near INT64_MAX in any test.
#include <atomic>
#include <cstdint>
#include <limits>

namespace mmo::persist::expiry {

inline bool CheckedExpiry(int64_t nowMs, uint32_t ttlMs, uint32_t maxTtlMs, int64_t& out)
{
    if (nowMs <= 0 || ttlMs == 0 || ttlMs > maxTtlMs) return false;
    if (nowMs > std::numeric_limits<int64_t>::max() - int64_t(ttlMs)) return false;
    out = nowMs + int64_t(ttlMs);
    return true;
}

namespace detail {
inline std::atomic<bool> g_testClockSet{false};
inline std::atomic<int64_t> g_testClockMs{0};
} // namespace detail

inline int64_t ObserveDbClock(int64_t dbMs)
{
    return detail::g_testClockSet.load(std::memory_order_acquire) ? detail::g_testClockMs.load(std::memory_order_relaxed)
                                                                    : dbMs;
}

// Test fixtures only. Not nestable; Set() may move the synthetic clock while the guard is alive.
class ScopedTestDbClock {
public:
    explicit ScopedTestDbClock(int64_t ms) { Set(ms); }
    ~ScopedTestDbClock() { detail::g_testClockSet.store(false, std::memory_order_release); }
    ScopedTestDbClock(const ScopedTestDbClock&) = delete;
    ScopedTestDbClock& operator=(const ScopedTestDbClock&) = delete;
    void Set(int64_t ms)
    {
        detail::g_testClockMs.store(ms, std::memory_order_relaxed);
        detail::g_testClockSet.store(true, std::memory_order_release);
    }
};

} // namespace mmo::persist::expiry
