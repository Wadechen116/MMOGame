#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

namespace mmo::client {

struct FollowPoint { double x = 0,y = 0; };
struct FollowMove { FollowPoint position; uint8_t direction = 0; };

// Local movement intent only. Membership, liveness, AOI and transport gates
// belong to GameSession; every result still goes through normal prediction.
class PartyFollow {
public:
    static constexpr uint64_t IntervalMs = 100;
    static constexpr double StopDistance = 1.5;

    bool Start(uint32_t target,uint32_t party,uint32_t map,uint64_t now)
    {
        Stop();
        if (!target || !party || !map) return false;
        target_ = target; party_ = party; map_ = map; last_ = now;
        return true;
    }
    void Stop() { target_ = party_ = map_ = 0; last_ = 0; nearby_ = false; }
    uint32_t Target() const { return target_; }
    uint32_t Party() const { return party_; }
    uint32_t Map() const { return map_; }
    bool Nearby() const { return nearby_; }

    std::optional<FollowMove> Step(FollowPoint origin,FollowPoint target,uint64_t now,double speed)
    {
        if (!target_) return std::nullopt;
        if (now < last_) { last_ = now; return std::nullopt; }
        const uint64_t elapsed = now-last_;
        if (elapsed < IntervalMs) return std::nullopt;
        last_ = now;
        if (!std::isfinite(origin.x) || !std::isfinite(origin.y) || !std::isfinite(target.x) ||
            !std::isfinite(target.y) || !std::isfinite(speed) || speed <= 0) return std::nullopt;
        const double dx = target.x-origin.x,dy = target.y-origin.y;
        const double distance = std::hypot(dx,dy);
        nearby_ = distance <= StopDistance+1e-4;
        if (nearby_ || !std::isfinite(distance)) return std::nullopt;
        // A delayed timer never earns catch-up movement. The ordinary movement
        // predictor and server time budget remain the final bounds.
        const double step = std::min(distance-StopDistance,speed*double(std::min(elapsed,IntervalMs))/1000.0);
        if (step <= 0) return std::nullopt;
        FollowMove move{{origin.x+dx*step/distance,origin.y+dy*step/distance},0};
        if (move.position.x == origin.x && move.position.y == origin.y) return std::nullopt;
        move.direction = std::abs(dx) > std::abs(dy) ? uint8_t(dx < 0 ? 2 : 3) : uint8_t(dy < 0 ? 0 : 1);
        return move;
    }
private:
    uint32_t target_ = 0,party_ = 0,map_ = 0;
    uint64_t last_ = 0;
    bool nearby_ = false;
};
} // namespace mmo::client
