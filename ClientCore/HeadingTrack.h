#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace mmo::client {

// Caller-owned accepted connection/world and AOI identity. actorGeneration is a
// presentation lifecycle epoch, not an inferred database monster generation.
// Players normally start at 1; callers increment it on same-ID respawn/re-entry.
struct HeadingContext {
    std::uint64_t connectionGeneration = 0;
    std::uint32_t worldGeneration = 0;
    std::uint8_t kind = 0; // existing MotionEntity namespace: 1 player, 2 monster
    std::uint32_t id = 0;
    std::uint64_t actorGeneration = 1;
};
inline bool operator==(const HeadingContext& a, const HeadingContext& b) noexcept
{
    return a.connectionGeneration == b.connectionGeneration && a.worldGeneration == b.worldGeneration &&
        a.kind == b.kind && a.id == b.id && a.actorGeneration == b.actorGeneration;
}
inline bool operator!=(const HeadingContext& a, const HeadingContext& b) noexcept { return !(a == b); }

// Pure world-heading interpolation. snapshotTimeMs/renderTimeMs use the same
// extended server-millisecond timeline passed to the existing RemoteTrack.
// Ticks are ordering watermarks only; this class does not create another clock.
class HeadingTrack {
public:
    static constexpr std::size_t Capacity = 32;
    static constexpr std::uint64_t MaxInterpolationGapMs = 2000;
    enum class Result { Accepted, Snapped, Duplicate, Stale, Conflict, Invalid, ContextMismatch };

    static bool Valid(const HeadingContext& c) noexcept
    { return c.connectionGeneration && c.worldGeneration && c.id && c.actorGeneration && c.kind >= 1 && c.kind <= 2; }

    // Binding is an explicit caller action after accepted identity/AOI metadata.
    // A repeated identical bind is idempotent; a new valid identity starts empty.
    bool Bind(const HeadingContext& c) noexcept
    {
        if (!Valid(c)) return false;
        if (bound_ && context_ == c) return true;
        context_ = c; bound_ = true; count_ = 0;
        return true;
    }
    void Unbind() noexcept { bound_ = false; count_ = 0; context_ = {}; }
    bool Bound() const noexcept { return bound_; }
    std::size_t Samples() const noexcept { return count_; }

    // Exact same-tick duplicates never move the time floor. Older ticks and
    // contradictory tick/time pairs never change accepted history.
    Result Push(const HeadingContext& c, std::uint16_t heading, std::uint32_t tick,
                std::uint64_t snapshotTimeMs) noexcept
    {
        if (!Matches(c)) return Result::ContextMismatch;
        if (count_) {
            const auto& last = samples_[count_ - 1];
            if (tick == last.tick)
                return heading == last.heading && snapshotTimeMs == last.time ? Result::Duplicate : Result::Conflict;
            const auto step = std::uint32_t(tick - last.tick);
            if (step == 0x80000000u) return Result::Invalid;
            if (step > 0x80000000u) return Result::Stale;
            if (snapshotTimeMs <= last.time) return Result::Invalid;
            if (snapshotTimeMs - last.time > MaxInterpolationGapMs) {
                count_ = 0; Append({heading,tick,snapshotTimeMs});
                return Result::Snapped;
            }
        }
        Append({heading,tick,snapshotTimeMs});
        return Result::Accepted;
    }

    // Explicit authoritative relocation: discard interpolation but preserve a
    // tick/time floor so a late pre-relocation packet cannot rebuild old pose.
    Result Relocate(const HeadingContext& c, std::uint16_t heading, std::uint32_t floorTick,
                    std::uint64_t snapshotTimeMs) noexcept
    {
        if (!Matches(c)) return Result::ContextMismatch;
        if (count_) {
            const auto& last = samples_[count_ - 1];
            const auto step = std::uint32_t(floorTick - last.tick);
            if (step == 0x80000000u) return Result::Invalid;
            if (step > 0x80000000u) return Result::Stale;
            if (snapshotTimeMs < last.time || (step && snapshotTimeMs == last.time)) return Result::Invalid;
        }
        count_ = 0; Append({heading,floorTick,snapshotTimeMs});
        return Result::Snapped;
    }

    // No angular-velocity extrapolation. Before/after the available timeline,
    // hold its first/last heading. Death is not connection/AOI invalidation.
    std::uint16_t At(const HeadingContext& c, std::uint64_t renderTimeMs,
                     std::uint16_t fallback) const noexcept
    {
        if (!Matches(c) || !count_) return fallback;
        if (renderTimeMs <= samples_[0].time) return samples_[0].heading;
        for (std::size_t i = 1; i < count_; ++i) {
            const auto& b = samples_[i];
            if (renderTimeMs > b.time) continue;
            const auto& a = samples_[i - 1];
            const auto span = b.time - a.time;
            const auto elapsed = renderTimeMs - a.time;
            const auto delta = ShortestArc(a.heading,b.heading);
            const auto magnitude = std::uint64_t(delta < 0 ? -delta : delta);
            // Adjacent accepted samples span <=2000ms: these products/additions
            // are bounded. Round nearest with half steps away from zero.
            const auto units = std::int32_t((magnitude * elapsed + span / 2) / span);
            return std::uint16_t(std::int32_t(a.heading) + (delta < 0 ? -units : units));
        }
        return samples_[count_ - 1].heading;
    }

    static std::int32_t ShortestArc(std::uint16_t from, std::uint16_t to) noexcept
    {
        const auto d = (std::uint32_t(to) + 65536u - from) & 65535u;
        return d >= 32768u ? std::int32_t(d) - 65536 : std::int32_t(d);
    }

private:
    struct Sample { std::uint16_t heading; std::uint32_t tick; std::uint64_t time; };
    bool Matches(const HeadingContext& c) const noexcept { return bound_ && Valid(c) && c == context_; }
    void Append(Sample sample) noexcept
    {
        if (count_ == Capacity) {
            for (std::size_t i = 1; i < Capacity; ++i) samples_[i - 1] = samples_[i];
            --count_;
        }
        samples_[count_++] = sample;
    }
    std::array<Sample,Capacity> samples_{};
    HeadingContext context_{};
    std::size_t count_ = 0;
    bool bound_ = false;
};
} // namespace mmo::client
