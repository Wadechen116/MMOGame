#pragma once

#include "MonsterAttackRules.h"
#include "WorldViewRules.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

// Phase one: geometry only. Authoritative target eligibility, resources,
// damage and identity deduplication remain responsibilities of the caller.
namespace AreaShapeRules {
struct Point { double x = 0, y = 0; };
enum class Anchor : uint8_t { Caster, Target, Ground };
enum class Axes : uint8_t { Facing, Map };
enum class Kind : uint8_t { Point, Circle, Rectangle, Cone120, BossVisibleArea };
enum class Source : uint8_t { Unspecified, PlayerSkill, NormalMonster, Boss };
struct Frame { Point origin; Point facing; Axes axes = Axes::Facing; };
struct Anchors {
    std::optional<Frame> caster, target, ground;
};
struct Shape {
    Kind kind = Kind::Point;
    double radius = 0;       // Circle
    Point minimum, maximum; // Rectangle, in the chosen frame
    double bodyLength = 0;   // Cone120: full body length, reach = length/2
};
enum class Error : uint8_t { None, InvalidAnchor, MissingAnchor, InvalidFrame, InvalidShape, InvalidPoint };
struct Decision { Error error = Error::None; bool matches = false; };
inline constexpr int64_t BossSafeZoneBypassLevel = 500;
inline constexpr int64_t MaxBossPolicyLevel = 1000;

// Separate policy, NOT a geometry match or complete permission to hit. Only
// this boss-visible attack at valid level500..1000 bypasses safe-zone protection;
// alive/hidden/portal/fence, personal defense and god/immunity still apply.
inline bool BypassesSafeZone(Kind kind, Source source, int64_t bossLevel)
{
    return kind == Kind::BossVisibleArea && source == Source::Boss &&
           bossLevel >= BossSafeZoneBypassLevel && bossLevel <= MaxBossPolicyLevel;
}

inline bool Finite(Point p) { return std::isfinite(p.x) && std::isfinite(p.y); }
inline bool ValidSource(Source source)
{
    return source == Source::Unspecified || source == Source::PlayerSkill ||
           source == Source::NormalMonster || source == Source::Boss;
}
inline bool ValidFrame(const Frame& f)
{
    return Finite(f.origin) && Finite(f.facing) &&
        (f.axes == Axes::Facing || f.axes == Axes::Map) &&
        (f.facing.x != 0 || f.facing.y != 0);
}
inline Error ResolveFrame(Anchor anchor, const Anchors& anchors, Frame& out)
{
    const std::optional<Frame>* chosen = nullptr;
    switch (anchor) {
    case Anchor::Caster: chosen = &anchors.caster; break;
    case Anchor::Target: chosen = &anchors.target; break;
    case Anchor::Ground: chosen = &anchors.ground; break;
    default: return Error::InvalidAnchor;
    }
    if (!*chosen) return Error::MissingAnchor;
    if (!ValidFrame(**chosen)) return Error::InvalidFrame;
    out = **chosen;
    return Error::None;
}
inline bool ValidShape(const Shape& s, Source source = Source::Unspecified)
{
    if (!ValidSource(source)) return false;
    switch (s.kind) {
    case Kind::Point: return true;
    case Kind::Circle: return std::isfinite(s.radius) && s.radius >= 0;
    case Kind::Rectangle:
        return Finite(s.minimum) && Finite(s.maximum) &&
               s.minimum.x <= s.maximum.x && s.minimum.y <= s.maximum.y;
    case Kind::Cone120: return MonsterAttackRules::Reach(s.bodyLength) > 0;
    case Kind::BossVisibleArea: return source == Source::Boss;
    default: return false;
    }
}

inline Decision Contains(const Shape& s, const Frame& f, Point candidate,
                         Source source = Source::Unspecified)
{
    if (!ValidFrame(f)) return {Error::InvalidFrame, false};
    if (!ValidShape(s, source)) return {Error::InvalidShape, false};
    if (!Finite(candidate)) return {Error::InvalidPoint, false};
    // The legacy normal-monster predicate is retained exactly as the oracle.
    // Map axes means +world-x for a directional cone; Facing uses the anchor.
    if (s.kind == Kind::Cone120)
        return {Error::None, MonsterAttackRules::InCone(f.origin.x, f.origin.y,
            f.axes == Axes::Map ? 1 : f.facing.x,
            f.axes == Axes::Map ? 0 : f.facing.y,
            s.bodyLength, candidate.x, candidate.y)};
    const double dx = candidate.x - f.origin.x, dy = candidate.y - f.origin.y;
    if (!std::isfinite(dx) || !std::isfinite(dy)) return {Error::None, false};
    if (s.kind == Kind::Point) return {Error::None, dx == 0 && dy == 0};
    if (s.kind == Kind::Circle || s.kind == Kind::BossVisibleArea) {
        const double radius = s.kind == Kind::BossVisibleArea ? WorldViewRules::kMinimapRadiusTiles : s.radius;
        // AABB precheck followed by bounded ratios; never square world units.
        if (std::abs(dx) > radius || std::abs(dy) > radius) return {Error::None, false};
        if (radius == 0) return {Error::None, true};
        return {Error::None, std::hypot(dx / radius, dy / radius) <= 1};
    }
    double x = dx, y = dy;
    if (f.axes == Axes::Facing) {
        const double scale = (std::max)(std::abs(f.facing.x), std::abs(f.facing.y));
        const double sx = f.facing.x / scale, sy = f.facing.y / scale;
        const double norm = std::hypot(sx, sy), ux = sx / norm, uy = sy / norm;
        // Divide AFTER the scaled dot/cross sum. Pre-normalizing each heading
        // component introduces independent rounding (e.g. heading3,4 / point6,8
        // spuriously misses a zero-width collinear rectangle) and can round
        // subnormal components before cancellation. No epsilon is added.
        const double dot = dx * sx + dy * sy, cross = dy * sx - dx * sy;
        // A numerator can overflow even though division by norm (1..sqrt2)
        // would yield a finite coordinate; keep the normalized fallback there.
        x = std::isfinite(dot) ? dot / norm : dx * ux + dy * uy;
        y = std::isfinite(cross) ? cross / norm : dy * ux - dx * uy;
        if (!std::isfinite(x) || !std::isfinite(y)) return {Error::None, false};
    }
    return {Error::None, x >= s.minimum.x && x <= s.maximum.x &&
                         y >= s.minimum.y && y <= s.maximum.y};
}
} // namespace AreaShapeRules
