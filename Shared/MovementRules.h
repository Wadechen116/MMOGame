#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace MovementRules
{
// Credit is measured in distance, accumulated from server time only. A burst of
// packets at one timestamp shares the same credit instead of earning it anew.
struct Budget
{
    uint64_t updatedAt = 0;
    double distance = 0;

    void Reset(uint64_t now) { updatedAt = now; distance = 0; }
};

inline bool Move(Budget& budget, float& x, float& y, float requestedX, float requestedY,
                 uint64_t now, int32_t hp, float speed, float minX, float minY,
                 float maxX, float maxY)
{
    if (hp <= 0) { budget.Reset(now); return false; }
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(requestedX) ||
        !std::isfinite(requestedY) || !std::isfinite(speed) || speed <= 0 ||
        !std::isfinite(minX) || !std::isfinite(minY) || !std::isfinite(maxX) ||
        !std::isfinite(maxY) || minX > maxX || minY > maxY)
        return false;
    if (now < budget.updatedAt) { budget.Reset(now); return false; }
    const uint64_t elapsed = std::min<uint64_t>(now - budget.updatedAt, 250);
    budget.updatedAt = now;
    const double limit = static_cast<double>(speed) * 0.25;
    budget.distance = std::min(limit, budget.distance + static_cast<double>(speed) * elapsed / 1000.0);

    const double targetX = std::max(minX, std::min(maxX, requestedX));
    const double targetY = std::max(minY, std::min(maxY, requestedY));
    const double dx = targetX - x;
    const double dy = targetY - y;
    const double length = std::hypot(dx, dy);
    if (length == 0 || budget.distance <= 0) return true;
    const double travel = std::min(length, budget.distance);
    float nextX = static_cast<float>(x + dx * travel / length);
    float nextY = static_cast<float>(y + dy * travel / length);
    // Deduct the actual rounded movement to avoid accumulating float rounding
    // credit over repeated packets. An unrepresentably small step is a no-op.
    double actual = std::hypot(static_cast<double>(nextX) - x, static_cast<double>(nextY) - y);
    if (actual > budget.distance) {
        // Rounding to float can put the endpoint just beyond the credit.
        // Step toward the start instead of discarding the whole valid move.
        // Charging the resulting distance keeps repeated packets within budget.
        nextX = std::nextafter(nextX, x);
        nextY = std::nextafter(nextY, y);
        actual = std::hypot(static_cast<double>(nextX) - x, static_cast<double>(nextY) - y);
    }
    if (actual > budget.distance) return true;
    x = nextX;
    y = nextY;
    budget.distance = std::max(0.0, budget.distance - actual);
    return true;
}
}
