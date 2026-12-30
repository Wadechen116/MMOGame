#pragma once

#include "GameTypes.h"
#include <array>
#include <cstdint>

// Canonical proposed map-3 terrain, version 1. Server map generation/collision
// must adopt this exact grid before a client enables the matching decoration.
// This header grants no safe-zone, NPC, movement, portal, or service authority.
namespace EdinburghCityLayout {
inline constexpr std::uint32_t LayoutVersion = 1;
inline constexpr std::uint32_t MapId = 3, Width = 200, Height = 200;
inline constexpr const char* DisplayName = u8"愛丁堡城";
inline constexpr const char* EnglishName = "Edinburgh Castle City";

struct Point { int x, y; };
// Tile rectangles are half-open: [left,right) x [top,bottom).
struct Rect {
    int left, top, right, bottom;
    constexpr bool Contains(int x, int y) const noexcept
    { return x >= left && x < right && y >= top && y < bottom; }
};
inline constexpr Point Plaza{50,50};
inline constexpr Rect MoatOuter{22,24,78,78}, Island{27,29,73,71};
inline constexpr Rect WestBridge{22,48,27,53}, EastBridge{73,48,78,53};
inline constexpr Rect NorthBridge{48,24,53,29}, SouthBridge{48,71,53,78};
inline constexpr std::array<Rect,4> Bridges{{WestBridge,EastBridge,NorthBridge,SouthBridge}};

struct NpcAnchor { std::uint32_t id; Point position; };
// Read-only migration anchors from the owner's 2026-12-30 town_npcs table.
// Runtime NPC placement still comes from the authoritative NPC registry.
inline constexpr std::array<NpcAnchor,10> ExistingNpcAnchors{{
    {1001,{40,38}}, {1002,{50,38}}, {1003,{60,38}}, {1004,{66,46}},
    {1005,{66,54}}, {1006,{40,62}}, {1007,{50,62}}, {1008,{60,62}},
    {1009,{32,46}}, {1010,{32,54}}
}};
// Existing portal source footprints and town-side arrival anchors.
inline constexpr std::array<Rect,2> ExistingPortalAreas{{{10,46,18,54},{90,46,98,54}}};
inline constexpr std::array<Point,2> ExistingArrivalAnchors{{{26,50},{82,50}}};

constexpr bool InBounds(int x, int y) noexcept
{ return x >= 0 && y >= 0 && x < static_cast<int>(Width) && y < static_cast<int>(Height); }
constexpr bool OnBridge(int x, int y) noexcept
{
    for (const auto& bridge : Bridges) if (bridge.Contains(x,y)) return true;
    return false;
}
constexpr bool OnGate(int x, int y) noexcept
{
    return Island.Contains(x,y) &&
        ((x >= 48 && x < 53 && (y == Island.top || y == Island.bottom-1)) ||
         (y >= 48 && y < 53 && (x == Island.left || x == Island.right-1)));
}
constexpr bool OnWall(int x, int y) noexcept
{
    return Island.Contains(x,y) &&
        (x == Island.left || x == Island.right-1 || y == Island.top || y == Island.bottom-1);
}
constexpr TileType TileAt(int x, int y) noexcept
{
    if (!InBounds(x,y) || x == 0 || y == 0 || x == static_cast<int>(Width)-1 || y == static_cast<int>(Height)-1)
        return TileType::Wall;
    if (OnBridge(x,y) || OnGate(x,y)) return TileType::Path;
    if (OnWall(x,y)) return TileType::Wall;
    if (MoatOuter.Contains(x,y) && !Island.Contains(x,y)) return TileType::Water;
    // Public roads connect the plaza, four bridges, all existing NPCs and both
    // existing portals; no building footprint is invented over a walkable tile.
    const bool arterial = (x >= 48 && x < 53) || (y >= 48 && y < 53);
    const bool marketStreet = Island.Contains(x,y) &&
        (((y == 38 || y == 62) && x >= 32 && x <= 66) ||
         ((x == 32 || x == 40 || x == 60 || x == 66) && y >= 38 && y <= 62));
    return arterial || marketStreet ? TileType::Path : TileType::Grass;
}
constexpr bool Walkable(TileType tile) noexcept
{ return tile == TileType::Grass || tile == TileType::Path; }

// Call once after receiving a complete grid, then cache against that grid's
// revision. A matching map id or dimensions alone never admits decoration.
// Lookup receives only in-bounds int coordinates. An exception propagates;
// callers should leave their previous accepted-layout decision unchanged.
template<class Lookup>
bool Matches(std::uint32_t mapId, std::uint32_t width, std::uint32_t height, Lookup lookup)
{
    if (mapId != MapId || width != Width || height != Height) return false;
    for (int y = 0; y < static_cast<int>(Height); ++y)
        for (int x = 0; x < static_cast<int>(Width); ++x)
            if (static_cast<std::uint32_t>(lookup(x,y)) != static_cast<std::uint32_t>(TileAt(x,y))) return false;
    return true;
}
} // namespace EdinburghCityLayout
