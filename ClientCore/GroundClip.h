#pragma once

#include <array>
#include <cmath>
#include <cstddef>

namespace mmo::client {
struct GroundClipPoint { double x,y; };
inline constexpr double GroundClipMarginPixels = 2.0;

// Presentation-only conservative screen-AABB rejection. The ground is drawn
// with NoPen; retain two extra screen pixels for raster antialiasing. An
// invalid/empty viewport or nonfinite geometry stays on the original path.
// Decoration rooted in this cell must be handled independently of the result.
inline bool GroundQuadMayTouchViewport(const std::array<GroundClipPoint,4>& quad,
                                      double width,double height,double margin = GroundClipMarginPixels)
{
    if (!std::isfinite(width) || !std::isfinite(height) || !std::isfinite(margin) ||
        width <= 0 || height <= 0 || margin < 0) return true;
    double minX = quad[0].x,maxX = minX,minY = quad[0].y,maxY = minY;
    for (std::size_t i = 0; i < quad.size(); ++i) {
        const auto point = quad[i];
        if (!std::isfinite(point.x) || !std::isfinite(point.y)) return true;
        if (point.x < minX) minX = point.x;
        if (point.x > maxX) maxX = point.x;
        if (point.y < minY) minY = point.y;
        if (point.y > maxY) maxY = point.y;
    }
    return maxX >= -margin && minX <= width+margin && maxY >= -margin && minY <= height+margin;
}
} // namespace mmo::client
