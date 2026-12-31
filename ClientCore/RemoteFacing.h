#pragma once

#include "HeadingTrack.h"
#include "Motion.h"
#include <cmath>

namespace mmo::client {
// Optional presentation consumer for Motion v1, whose snapshots have no continuous heading.
// Facing is derived from accepted displacement, never treated as server heading
// or combat authority. Position and heading share one caller-owned timeline.
class RemoteFacingTrack {
public:
    using Result = HeadingTrack::Result;
    struct Pose { Point position; std::uint16_t heading; };
    static std::uint16_t Cardinal(std::uint8_t direction) noexcept
    {
        return direction == 0 ? 49152 : direction == 1 ? 16384 : direction == 2 ? 32768 : 0;
    }
    bool Bind(const HeadingContext& context) noexcept
    {
        if (!HeadingTrack::Valid(context)) return false;
        const bool same = heading_.Bound() && context_ == context;
        if (!heading_.Bind(context)) return false;
        if (!same) { position_ = {}; have_ = false; }
        context_ = context;
        return true;
    }
    void Unbind() noexcept { heading_.Unbind(); position_ = {}; have_ = false; context_ = {}; }
    const HeadingContext& Context() const noexcept { return context_; }
    std::size_t Samples() const noexcept { return heading_.Samples(); }
    Result Push(const HeadingContext& context,Point point,std::uint8_t initialDirection,
                std::uint32_t tick,std::uint64_t snapshotTimeMs)
    {
        if (!heading_.Bound() || context != context_) return Result::ContextMismatch;
        if (initialDirection > 3 || !std::isfinite(point.x) || !std::isfinite(point.y)) return Result::Invalid;
        if (have_ && tick == lastTick_ && snapshotTimeMs == lastTime_ &&
            (point.x != lastPoint_.x || point.y != lastPoint_.y)) return Result::Conflict;
        std::uint16_t facing = have_ ? lastHeading_ : Cardinal(initialDirection);
        const float dx = point.x-lastPoint_.x,dy = point.y-lastPoint_.y;
        if (have_ && (dx != 0 || dy != 0)) {
            const auto direction = std::abs(dx) > std::abs(dy) ? (dx < 0 ? 2 : 3) : (dy < 0 ? 0 : 1);
            facing = Cardinal(std::uint8_t(direction));
        }
        const auto result = heading_.Push(context,facing,tick,snapshotTimeMs);
        if (result != Result::Accepted && result != Result::Snapped) return result;
        // Match RemoteTrack's relocation threshold, and also cut position
        // history when HeadingTrack snaps on its >2000ms adjacency policy.
        const bool relocated = have_ && std::hypot(dx,dy) > 3.0f;
        if (relocated || result == Result::Snapped) {
            position_ = {};
            if (relocated) heading_.Relocate(context,facing,tick,snapshotTimeMs);
        }
        position_.Push(point,snapshotTimeMs);
        lastPoint_ = point; lastTick_ = tick; lastTime_ = snapshotTimeMs; lastHeading_ = facing; have_ = true;
        return relocated ? Result::Snapped : result;
    }
    Pose At(const HeadingContext& context,std::uint64_t renderTimeMs,Point fallback,
            std::uint16_t fallbackHeading) const
    {
        if (!heading_.Bound() || context != context_) return {fallback,fallbackHeading};
        return {position_.At(renderTimeMs,fallback),heading_.At(context,renderTimeMs,fallbackHeading)};
    }
private:
    RemoteTrack position_;
    HeadingTrack heading_;
    HeadingContext context_{};
    Point lastPoint_{};
    std::uint64_t lastTime_ = 0;
    std::uint32_t lastTick_ = 0;
    std::uint16_t lastHeading_ = 0;
    bool have_ = false;
};
} // namespace mmo::client
