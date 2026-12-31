#pragma once

#include "EdinburghCityLayout.h"
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

// Expanded map-3 terrain only. A server must explicitly adopt these dimensions
// and the complete grid before a client admits the corresponding presentation.
// SafePosition describes a spawn-exclusion area, not player/NPC authorization.
namespace EdinburghOutskirtsLayout {
namespace Legacy = EdinburghCityLayout;
inline constexpr std::uint32_t LayoutVersion = 2;
inline constexpr std::uint32_t MapId = 3, Width = 600, Height = 600;
inline constexpr int CoreOffsetX = 250, CoreOffsetY = 250;
inline constexpr const char* DisplayName = "\xE6\x84\x9B\xE4\xB8\x81\xE5\xA0\xA1\xE5\x9F\x8E\xE8\x88\x87\xE6\x96\xB0\xE6\x89\x8B\xE5\x8E\x9F\xE9\x87\x8E";
inline constexpr const char* EnglishName = "Edinburgh Castle City and Beginner Outskirts";
using Point = Legacy::Point;
using Rect = Legacy::Rect;
using NpcAnchor = Legacy::NpcAnchor;

// Original town data, including future Goddess/Pet anchors, can use the same
// translation. These helpers expect legacy map coordinates, not arbitrary ints.
constexpr Point Translate(Point point) noexcept
{ return {point.x + CoreOffsetX, point.y + CoreOffsetY}; }
constexpr Rect Translate(Rect rect) noexcept
{
    return {rect.left + CoreOffsetX, rect.top + CoreOffsetY,
            rect.right + CoreOffsetX, rect.bottom + CoreOffsetY};
}
template<std::size_t N>
constexpr std::array<Rect, N> TranslateRects(const std::array<Rect, N>& source) noexcept
{
    std::array<Rect, N> result{};
    for (std::size_t i = 0; i < N; ++i) result[i] = Translate(source[i]);
    return result;
}
template<std::size_t N>
constexpr std::array<Point, N> TranslatePoints(const std::array<Point, N>& source) noexcept
{
    std::array<Point, N> result{};
    for (std::size_t i = 0; i < N; ++i) result[i] = Translate(source[i]);
    return result;
}
template<std::size_t N>
constexpr std::array<NpcAnchor, N> TranslateNpcAnchors(const std::array<NpcAnchor, N>& source) noexcept
{
    std::array<NpcAnchor, N> result{};
    for (std::size_t i = 0; i < N; ++i) result[i] = {source[i].id, Translate(source[i].position)};
    return result;
}
inline constexpr Point Plaza = Translate(Legacy::Plaza);
inline constexpr Rect CoreRegion{CoreOffsetX, CoreOffsetY,
    CoreOffsetX + static_cast<int>(Legacy::Width), CoreOffsetY + static_cast<int>(Legacy::Height)};
inline constexpr Rect MoatOuter = Translate(Legacy::MoatOuter);
inline constexpr Rect Island = Translate(Legacy::Island);
inline constexpr Rect WestBridge = Translate(Legacy::WestBridge);
inline constexpr Rect EastBridge = Translate(Legacy::EastBridge);
inline constexpr Rect NorthBridge = Translate(Legacy::NorthBridge);
inline constexpr Rect SouthBridge = Translate(Legacy::SouthBridge);
inline constexpr auto Bridges = TranslateRects(Legacy::Bridges);
inline constexpr auto ExistingNpcAnchors = TranslateNpcAnchors(Legacy::ExistingNpcAnchors);
inline constexpr auto ExistingPortalAreas = TranslateRects(Legacy::ExistingPortalAreas);
inline constexpr auto ExistingArrivalAnchors = TranslatePoints(Legacy::ExistingArrivalAnchors);
// Tile rectangles are half-open. The eight-tile buffer surrounds the whole
// moat and leaves peaceful approach space after crossing any bridge.
inline constexpr Rect SafeArea{MoatOuter.left - 8, MoatOuter.top - 8, MoatOuter.right + 8, MoatOuter.bottom + 8};
// A five-tile outer road loop and the translated town arteries provide visual
// navigation through open grass. They introduce no collision decoration.
inline constexpr Rect FieldLoopOuter{96, 96, 504, 504};
inline constexpr Rect FieldLoopInner{101, 101, 499, 499};

constexpr bool IsExpanded(std::uint32_t mapId, std::uint32_t width, std::uint32_t height) noexcept
{ return mapId == MapId && width == Width && height == Height; }
constexpr bool InBounds(int x, int y) noexcept
{ return x >= 0 && y >= 0 && x < static_cast<int>(Width) && y < static_cast<int>(Height); }
constexpr bool OnBridge(int x, int y) noexcept
{
    for (const auto& bridge : Bridges) if (bridge.Contains(x, y)) return true;
    return false;
}
constexpr bool OnGate(int x, int y) noexcept
{
    if (!InBounds(x, y)) return false;
    return Legacy::OnGate(x - CoreOffsetX, y - CoreOffsetY);
}
constexpr bool OnWall(int x, int y) noexcept
{
    if (!InBounds(x, y)) return false;
    return Legacy::OnWall(x - CoreOffsetX, y - CoreOffsetY);
}
constexpr bool Walkable(TileType tile) noexcept
{ return Legacy::Walkable(tile); }
constexpr TileType TileAt(int x, int y) noexcept
{
    if (!InBounds(x, y) || x == 0 || y == 0 ||
        x == static_cast<int>(Width) - 1 || y == static_cast<int>(Height) - 1)
        return TileType::Wall;
    const int legacyX = x - CoreOffsetX, legacyY = y - CoreOffsetY;
    // Retain the original interior exactly, including moat, gates, streets and
    // all anchors. Its old perimeter is omitted so it cannot box in the city.
    if (legacyX > 0 && legacyY > 0 && legacyX < static_cast<int>(Legacy::Width) - 1 &&
        legacyY < static_cast<int>(Legacy::Height) - 1)
        return Legacy::TileAt(legacyX, legacyY);
    const bool arterial = (x >= Plaza.x - 2 && x < Plaza.x + 3) || (y >= Plaza.y - 2 && y < Plaza.y + 3);
    const bool fieldLoop = FieldLoopOuter.Contains(x, y) && !FieldLoopInner.Contains(x, y);
    return arterial || fieldLoop ? TileType::Path : TileType::Grass;
}
inline bool SafePosition(double x, double y) noexcept
{
    // Compare before any integer conversion. NaN, infinities and arbitrarily
    // large finite network values must not enter tile indexing or casts.
    return std::isfinite(x) && std::isfinite(y) &&
        x >= SafeArea.left && x < SafeArea.right && y >= SafeArea.top && y < SafeArea.bottom;
}
constexpr bool IsBeginnerField(int x, int y) noexcept
{ return InBounds(x, y) && !SafeArea.Contains(x, y) && Walkable(TileAt(x, y)); }

// Lookup is called only for in-bounds coordinates. Exceptions propagate; the
// host must preserve its previous admitted-grid decision if validation fails.
template<class Lookup>
bool Matches(std::uint32_t mapId, std::uint32_t width, std::uint32_t height, Lookup lookup)
{
    if (!IsExpanded(mapId, width, height)) return false;
    for (int y = 0; y < static_cast<int>(Height); ++y)
        for (int x = 0; x < static_cast<int>(Width); ++x)
            if (static_cast<std::uint32_t>(lookup(x, y)) != static_cast<std::uint32_t>(TileAt(x, y))) return false;
    return true;
}
} // namespace EdinburghOutskirtsLayout
