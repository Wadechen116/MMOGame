#pragma once

namespace WorldViewRules {
// World-space circular minimap visibility, independent of camera zoom/pixels.
// Shared with party EXP eligibility; the boundary is inclusive.
inline constexpr double kMinimapRadiusTiles = 18.0;
} // namespace WorldViewRules
