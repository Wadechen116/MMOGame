// Bot-side latency injection for the load tools (owner: Claude). Design decision X1,
// build-reports/design-20261228/lag-compensation.md ("bot load: delay queue, no admin rights").
//
// Header-only and socket-free so it is unit-tested by tests/persistence/bot_delay_queue_tests.cpp.
// One DelayQueue per direction per bot. Rules:
//  * release time = now + fixed delay + jitter, jitter uniform integer in [-jitterUs, +jitterUs] drawn from a
//    splitmix64 RNG seeded per bot (bit-identical on every platform/compiler; no <random> distributions).
//  * TCP in-order delivery: a release time never precedes the previous item's (so order is always preserved).
//  * Release time is never before "now" (negative jitter is clamped).
//  * Bounded memory: at most maxItems queued; pushing into a full queue force-releases the oldest item first
//    (counted in Forced()), which keeps order and caps memory instead of dropping data.
//  * A profile with delay 0 and jitter 0 is Off(): the caller keeps its direct path, so behaviour without the
//    flag is unchanged.
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>

namespace mmo::bench {

struct SplitMix64 {
    std::uint64_t s;
    explicit SplitMix64(std::uint64_t seed = 0) : s(seed) {}
    std::uint64_t Next() {
        std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
};

struct DelayProfile {
    std::int64_t delayUs = 0;   // fixed one-way delay
    std::int64_t jitterUs = 0;  // +- uniform
    std::size_t maxItems = 4096;
    bool On() const { return delayUs > 0 || jitterUs > 0; }
};

template <class T>
class DelayQueue {
public:
    DelayQueue() = default;
    DelayQueue(const DelayProfile& p, std::uint64_t seed) : p_(p), rng_(seed) {}
    void Configure(const DelayProfile& p, std::uint64_t seed) {
        p_ = p;
        rng_ = SplitMix64(seed);
        q_.clear();
        last_ = 0;
        forced_ = 0;
        peak_ = 0;
    }

    // Next release time for an item submitted at `now` (advances the RNG once when jitter is on).
    std::int64_t NextRelease(std::int64_t now) {
        std::int64_t t = now + p_.delayUs;
        if (p_.jitterUs > 0) {
            const std::uint64_t span = static_cast<std::uint64_t>(p_.jitterUs) * 2 + 1;
            t += static_cast<std::int64_t>(rng_.Next() % span) - p_.jitterUs;
        }
        if (t < now) t = now;
        if (t < last_) t = last_;
        last_ = t;
        return t;
    }

    // Queues v. If the queue is full, the oldest item is handed to releaseNow first (order preserved).
    template <class F>
    void Push(std::int64_t now, T v, F&& releaseNow) {
        const std::size_t cap = p_.maxItems ? p_.maxItems : 1;
        while (q_.size() >= cap) {
            T head = std::move(q_.front().second);
            q_.pop_front();
            ++forced_;
            releaseNow(std::move(head));
        }
        q_.emplace_back(NextRelease(now), std::move(v));
        if (q_.size() > peak_) peak_ = q_.size();
    }

    // Hands every item due at `now` to release, oldest first. Returns the number released.
    template <class F>
    std::size_t PopDue(std::int64_t now, F&& release) {
        std::size_t n = 0;
        while (!q_.empty() && q_.front().first <= now) {
            T v = std::move(q_.front().second);
            q_.pop_front();
            ++n;
            release(std::move(v));
        }
        return n;
    }

    bool Empty() const { return q_.empty(); }
    std::size_t Size() const { return q_.size(); }
    std::size_t Peak() const { return peak_; }
    std::uint64_t Forced() const { return forced_; }
    std::int64_t FrontAt() const { return q_.empty() ? INT64_MAX : q_.front().first; }
    const DelayProfile& Profile() const { return p_; }

private:
    DelayProfile p_;
    SplitMix64 rng_;
    std::deque<std::pair<std::int64_t, T>> q_;
    std::int64_t last_ = 0;
    std::uint64_t forced_ = 0;
    std::size_t peak_ = 0;
};

}  // namespace mmo::bench
