#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace mmo::client {

// A presentation policy, not a server-clock synchronizer. Call ObserveComplete
// only after a multipart snapshot has been completely assembled and accepted.
// The protocol supplies tickHz but no snapshot cadence: cadence is estimated
// from repeated short tick gaps, never treated as negotiated information.
class SnapshotTiming {
public:
    bool Reset(uint16_t tickHz)
    {
        *this = SnapshotTiming{};
        if (!tickHz || tickHz > 120) return false;
        tickHz_ = tickHz;
        enabled_ = true;
        RecomputeDelay();
        return true;
    }

    void ObserveComplete(uint32_t tick, uint64_t arrivalMs, bool hasAcceptedRemoteSamples)
    {
        if (!enabled_) return;
        if (haveAnchor_) {
            const uint32_t delta = tick - anchorTick_;
            // Duplicates, old ticks and a clock which moved backwards do not
            // change either the clock anchor or the sampling pair.
            if (!delta || delta >= 0x80000000u || arrivalMs < anchorArrivalMs_) return;
            timelineTicks_ = SaturatingAdd(timelineTicks_, delta);
        }
        haveAnchor_ = true;
        anchorTick_ = tick;
        anchorArrivalMs_ = arrivalMs;

        if (!hasAcceptedRemoteSamples) {
            DiscardPair();
            return;
        }

        if (havePair_) {
            const uint32_t delta = tick - pairTick_;
            if (delta >= 1 && delta <= MaxCadenceTicks) {
                ConsiderCadence(static_cast<uint8_t>(delta));
                if (cadenceTicks_ == delta) {
                    const uint64_t expected = uint64_t(delta) * 1000 / tickHz_;
                    const uint64_t elapsed = arrivalMs - pairArrivalMs_;
                    const uint64_t excess = elapsed > expected ? elapsed - expected : 0;
                    jitter_[jitterCursor_] = static_cast<uint16_t>((std::min)(uint64_t(MaxDelayMs), excess));
                    jitterCursor_ = (jitterCursor_ + 1) % jitter_.size();
                    jitterCount_ = (std::min)(jitter_.size(), jitterCount_ + 1);
                    RecomputeDelay();
                }
            } else {
                // Sparse keyframes can still contain entities. A large server
                // tick gap is not a network-jitter observation. Start a fresh
                // pair at this complete snapshot, retaining learned cadence.
                ClearCandidate();
            }
        }
        pairTick_ = tick;
        pairArrivalMs_ = arrivalMs;
        havePair_ = true;
    }

    uint32_t DelayMs() const { return delayMs_; }
    bool CadenceKnown() const { return cadenceTicks_ != 0; }
    uint8_t EstimatedCadenceTicks() const { return cadenceTicks_; } // 0 means unknown.

    uint64_t RenderTimeMs(uint64_t nowMs)
    {
        if (!enabled_ || !haveAnchor_) return 0;
        const uint64_t elapsed = nowMs >= anchorArrivalMs_ ? nowMs - anchorArrivalMs_ : 0;
        const uint64_t estimate = SaturatingAdd(TicksToMs(timelineTicks_), (std::min)(uint64_t(200), elapsed));
        const uint64_t desired = estimate > delayMs_ ? estimate - delayMs_ : 0;
        // Increasing delay, a late packet or a backwards caller clock may
        // pause presentation, but must never rewind it. Repeated calls for
        // multiple entities at the same nowMs do not advance this clock.
        lastRenderMs_ = (std::max)(lastRenderMs_, desired);
        return lastRenderMs_;
    }

    // Cut a jitter pair without relocating/resetting the presentation timeline.
    // A caller which resets its snapshot time origin must instead call Reset.
    void DiscardPair()
    {
        havePair_ = false;
        ClearCandidate();
    }

private:
    static constexpr uint32_t MaxDelayMs = 250;
    static constexpr uint8_t MaxCadenceTicks = 4;
    static constexpr uint8_t CadenceConfirmations = 3;

    static uint64_t SaturatingAdd(uint64_t a, uint64_t b)
    {
        const uint64_t maximum = (std::numeric_limits<uint64_t>::max)();
        return b > maximum - a ? maximum : a + b;
    }

    uint64_t TicksToMs(uint64_t ticks) const
    {
        // Avoid overflowing ticks*1000 before dividing. Saturation matters
        // only for impossible session lifetimes, but keeps all inputs defined.
        const uint64_t whole = ticks / tickHz_;
        const uint64_t maximum = (std::numeric_limits<uint64_t>::max)();
        if (whole > maximum / 1000) return maximum;
        return SaturatingAdd(whole * 1000, (ticks % tickHz_) * 1000 / tickHz_);
    }

    void ClearCandidate() { candidateTicks_ = candidateCount_ = 0; }

    void ConsiderCadence(uint8_t delta)
    {
        if (cadenceTicks_ && delta >= cadenceTicks_) {
            ClearCandidate();
            return; // Larger gaps may be suppressed deltas; never learn them as a slower cadence.
        }
        if (candidateTicks_ == delta) ++candidateCount_;
        else { candidateTicks_ = delta; candidateCount_ = 1; }
        if (candidateCount_ != CadenceConfirmations) return;
        cadenceTicks_ = delta;
        ClearCandidate();
        jitterCount_ = jitterCursor_ = 0;
        RecomputeDelay();
    }

    void RecomputeDelay()
    {
        if (!enabled_) { delayMs_ = 100; return; }
        const uint64_t interval = cadenceTicks_ ? cadenceTicks_ : 1;
        // The two-snapshot floor can exceed 250ms (iv4 at 30Hz, or low
        // tickHz). The hard presentation cap wins; do not use an invalid
        // std::clamp range with its lower bound above the upper bound.
        const uint32_t floor = static_cast<uint32_t>((std::min)(uint64_t(MaxDelayMs),
            (2000 * interval + tickHz_ - 1) / tickHz_));
        if (!cadenceTicks_) {
            delayMs_ = (std::max)(uint32_t(100), floor);
            return;
        }
        uint32_t p95 = 0;
        if (jitterCount_) {
            auto sorted = jitter_; // Fixed-size scratch; no allocation.
            const std::size_t rank = (95 * jitterCount_ + 99) / 100 - 1;
            std::nth_element(sorted.begin(), sorted.begin() + rank, sorted.begin() + jitterCount_);
            p95 = sorted[rank];
        }
        delayMs_ = (std::min)(MaxDelayMs, floor + p95);
    }

    std::array<uint16_t, 64> jitter_{};
    std::size_t jitterCount_ = 0, jitterCursor_ = 0;
    uint64_t timelineTicks_ = 0, anchorArrivalMs_ = 0, pairArrivalMs_ = 0, lastRenderMs_ = 0;
    uint32_t anchorTick_ = 0, pairTick_ = 0, delayMs_ = 100;
    uint16_t tickHz_ = 0;
    uint8_t cadenceTicks_ = 0, candidateTicks_ = 0, candidateCount_ = 0;
    bool enabled_ = false, haveAnchor_ = false, havePair_ = false;
};

} // namespace mmo::client
