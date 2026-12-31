#include "EdinburghOutskirtsLayout.h"
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <queue>
#include <stdexcept>
#include <string>
#include <vector>

namespace L = EdinburghOutskirtsLayout;
namespace V1 = EdinburghCityLayout;
namespace {
std::uint64_t checks = 0;
#define CHECK(condition) do { ++checks; if (!(condition)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); std::exit(1); } } while (false)
using Visited = std::vector<std::uint8_t>;
std::size_t Index(int x, int y) { return std::size_t(y) * L::Width + std::size_t(x); }
template<class Passable>
Visited Reach(L::Point start, Passable passable)
{
    Visited visited(std::size_t(L::Width) * L::Height);
    std::queue<L::Point> pending;
    CHECK(passable(start.x, start.y));
    visited[Index(start.x, start.y)] = 1; pending.push(start);
    constexpr std::array<L::Point, 4> steps{{{1,0}, {-1,0}, {0,1}, {0,-1}}};
    while (!pending.empty()) {
        const auto p = pending.front(); pending.pop();
        for (const auto d : steps) {
            const int x = p.x + d.x, y = p.y + d.y;
            if (L::InBounds(x, y) && !visited[Index(x, y)] && passable(x, y)) {
                visited[Index(x, y)] = 1; pending.push({x, y});
            }
        }
    }
    return visited;
}
void GridAndReachability()
{
    static_assert(L::Width == 600 && L::Height == 600 && L::MapId == 3);
    static_assert(L::Width == 3 * V1::Width && L::Height == 3 * V1::Height);
    static_assert(L::Width * L::Height == 9 * V1::Width * V1::Height);
    static_assert(L::Plaza.x == 300 && L::Plaza.y == 300);
    static_assert(L::LayoutVersion == 2 && V1::LayoutVersion == 1);
    const auto reached = Reach(L::Plaza, [](int x, int y) { return L::Walkable(L::TileAt(x, y)); });
    std::size_t water = 0, walls = 0, paths = 0, grass = 0, beginner = 0;
    for (int y = 0; y < int(L::Height); ++y) for (int x = 0; x < int(L::Width); ++x) {
        const auto tile = L::TileAt(x, y);
        const bool border = x == 0 || y == 0 || x == int(L::Width) - 1 || y == int(L::Height) - 1;
        CHECK(tile == TileType::Grass || tile == TileType::Path || tile == TileType::Water || tile == TileType::Wall);
        CHECK(bool(reached[Index(x, y)]) == L::Walkable(tile));
        CHECK(L::SafePosition(x + 0.5, y + 0.5) == L::SafeArea.Contains(x, y));
        CHECK(L::IsBeginnerField(x, y) == (!L::SafeArea.Contains(x, y) && L::Walkable(tile)));
        if (border) CHECK(tile == TileType::Wall && !L::IsBeginnerField(x, y));
        else if (!L::SafeArea.Contains(x, y)) CHECK(L::Walkable(tile));
        if (tile == TileType::Water) CHECK(L::MoatOuter.Contains(x, y) && !L::Island.Contains(x, y) && !L::OnBridge(x, y));
        if (tile == TileType::Wall && !border) CHECK(L::OnWall(x, y) && !L::OnGate(x, y));
        if (L::MoatOuter.Contains(x, y) && !L::Island.Contains(x, y) && !L::OnBridge(x, y)) CHECK(tile == TileType::Water);
        if (L::OnWall(x, y) && !L::OnGate(x, y)) CHECK(tile == TileType::Wall);
        water += tile == TileType::Water; walls += tile == TileType::Wall;
        paths += tile == TileType::Path; grass += tile == TileType::Grass;
        beginner += L::IsBeginnerField(x, y);
    }
    // Independent geometric counts: 982 moat-water cells, 152 island-wall
    // cells plus 2396 outer-border cells. No other field obstacles are allowed.
    CHECK(water == 982 && walls == 2548);
    CHECK(paths > 0 && grass > 0 && paths + grass == 356470);
    CHECK(beginner == 352564 && beginner > 8 * V1::Width * V1::Height);
    for (const auto p : std::array<L::Point, 4>{{{50,50}, {550,50}, {50,550}, {550,550}}}) {
        CHECK(L::IsBeginnerField(p.x, p.y));
        CHECK(reached[Index(p.x, p.y)]);
    }
    for (const auto& npc : L::ExistingNpcAnchors) CHECK(reached[Index(npc.position.x, npc.position.y)]);
    for (const auto p : L::ExistingArrivalAnchors) CHECK(reached[Index(p.x, p.y)]);
    for (const auto rect : L::ExistingPortalAreas)
        for (int y = rect.top; y < rect.bottom; ++y)
            for (int x = rect.left; x < rect.right; ++x) CHECK(reached[Index(x, y)]);
    for (const auto bridge : L::Bridges)
        for (int y = bridge.top; y < bridge.bottom; ++y)
            for (int x = bridge.left; x < bridge.right; ++x)
                CHECK(L::OnBridge(x, y) && L::TileAt(x, y) == TileType::Path);
    const auto closed = Reach(L::Plaza, [](int x, int y) {
        return !L::OnBridge(x, y) && L::Walkable(L::TileAt(x, y));
    });
    for (const auto p : std::array<L::Point, 4>{{{263,300}, {336,300}, {300,265}, {300,336}}})
        CHECK(!closed[Index(p.x, p.y)]);
    for (std::size_t bridge = 0; bridge < L::Bridges.size(); ++bridge) {
        const auto single = Reach(L::Plaza, [bridge](int x, int y) {
            return L::Walkable(L::TileAt(x, y)) && (!L::OnBridge(x, y) || L::Bridges[bridge].Contains(x, y));
        });
        for (const auto p : std::array<L::Point, 4>{{{50,50}, {550,50}, {50,550}, {550,550}}})
            CHECK(single[Index(p.x, p.y)]);
    }
}
void TranslationAndLegacyIsolation()
{
    CHECK(V1::Width == 200 && V1::Height == 200 && V1::Plaza.x == 50 && V1::Plaza.y == 50);
    for (int y = 1; y < int(V1::Height) - 1; ++y)
        for (int x = 1; x < int(V1::Width) - 1; ++x)
            CHECK(L::TileAt(x + L::CoreOffsetX, y + L::CoreOffsetY) == V1::TileAt(x, y));
    for (int i = 0; i < 200; ++i) {
        CHECK(V1::TileAt(0, i) == TileType::Wall && V1::TileAt(199, i) == TileType::Wall &&
              V1::TileAt(i, 0) == TileType::Wall && V1::TileAt(i, 199) == TileType::Wall);
        CHECK(L::Walkable(L::TileAt(L::CoreOffsetX, L::CoreOffsetY + i)) && L::Walkable(L::TileAt(L::CoreOffsetX + 199, L::CoreOffsetY + i)) &&
              L::Walkable(L::TileAt(L::CoreOffsetX + i, L::CoreOffsetY)) && L::Walkable(L::TileAt(L::CoreOffsetX + i, L::CoreOffsetY + 199)));
    }
    CHECK(L::MoatOuter.left == 272 && L::MoatOuter.top == 274 && L::MoatOuter.right == 328 && L::MoatOuter.bottom == 328);
    CHECK(L::SafeArea.left == L::MoatOuter.left - 8 && L::SafeArea.top == L::MoatOuter.top - 8 &&
          L::SafeArea.right == L::MoatOuter.right + 8 && L::SafeArea.bottom == L::MoatOuter.bottom + 8);
    CHECK(L::ExistingNpcAnchors.size() == V1::ExistingNpcAnchors.size());
    for (std::size_t i = 0; i < L::ExistingNpcAnchors.size(); ++i) {
        const auto& old = V1::ExistingNpcAnchors[i]; const auto& moved = L::ExistingNpcAnchors[i];
        CHECK(moved.id == old.id && moved.position.x == old.position.x + L::CoreOffsetX && moved.position.y == old.position.y + L::CoreOffsetY);
        CHECK(L::SafePosition(moved.position.x, moved.position.y));
    }
    // Generic translation includes anchors added after the original ten-NPC
    // migration table, such as Goddess/Pet services near legacy 50,56.
    constexpr auto extra = L::Translate(L::Point{50, 56});
    CHECK(extra.x == 300 && extra.y == 306 && L::Walkable(L::TileAt(extra.x, extra.y)));
    constexpr auto area = L::Translate(L::Rect{10, 46, 18, 54});
    CHECK(area.left == 260 && area.top == 296 && area.right == 268 && area.bottom == 304);
    for (int x = L::FieldLoopOuter.left; x < L::FieldLoopOuter.right; ++x) {
        CHECK(L::TileAt(x, L::FieldLoopOuter.top) == TileType::Path);
        CHECK(L::TileAt(x, L::FieldLoopOuter.bottom - 1) == TileType::Path);
    }
    for (int y = L::FieldLoopOuter.top; y < L::FieldLoopOuter.bottom; ++y) {
        CHECK(L::TileAt(L::FieldLoopOuter.left, y) == TileType::Path);
        CHECK(L::TileAt(L::FieldLoopOuter.right - 1, y) == TileType::Path);
    }
    CHECK(std::string(V1::DisplayName) == u8"愛丁堡城" && std::string(L::DisplayName) == u8"愛丁堡城與新手原野");
}
void SafetyAndAdmission()
{
    const auto nan = (std::numeric_limits<double>::quiet_NaN)();
    const auto inf = (std::numeric_limits<double>::infinity)();
    const auto max = (std::numeric_limits<double>::max)();
    CHECK(L::SafePosition(264,266) && L::SafePosition(335.999,335.999));
    CHECK(!L::SafePosition(263.999,266) && !L::SafePosition(264,265.999));
    CHECK(!L::SafePosition(336,300) && !L::SafePosition(300,336));
    for (const auto value : std::array<double, 7>{{nan, inf, -inf, max, -max, -1, 600}}) {
        CHECK(!L::SafePosition(value, 300)); CHECK(!L::SafePosition(300, value));
    }
    for (const auto p : std::array<L::Point, 8>{{{-1,300}, {300,-1}, {600,300}, {300,600},
            {(std::numeric_limits<int>::min)(), 300}, {300,(std::numeric_limits<int>::max)()},
            {0,0}, {599,599}}}) {
        CHECK(L::TileAt(p.x, p.y) == TileType::Wall && !L::IsBeginnerField(p.x, p.y));
    }
    for (const auto p : std::array<L::Point, 4>{{{264,300}, {335,300}, {300,266}, {300,335}}})
        CHECK(L::SafePosition(p.x, p.y) && !L::IsBeginnerField(p.x, p.y));
    for (const auto p : std::array<L::Point, 4>{{{263,300}, {336,300}, {300,265}, {300,336}}})
        CHECK(!L::SafePosition(p.x, p.y) && L::IsBeginnerField(p.x, p.y));
    std::size_t calls = 0;
    const auto exact = [&](int x, int y) { ++calls; CHECK(L::InBounds(x, y)); return L::TileAt(x, y); };
    CHECK(L::IsExpanded(3,600,600) && L::Matches(3,600,600,exact)); CHECK(calls == 360000);
    calls = 0;
    for (const auto map : std::array<std::uint32_t, 5>{{0,1,2,4,(std::numeric_limits<std::uint32_t>::max)()}})
        CHECK(!L::Matches(map,600,600,exact));
    CHECK(!L::Matches(3,200,200,exact) && !L::Matches(3,599,600,exact) && !L::Matches(3,600,601,exact));
    CHECK(!L::Matches(3,0,600,exact) && !L::Matches(3,600,(std::numeric_limits<std::uint32_t>::max)(),exact));
    CHECK(calls == 0);
    for (const auto p : std::array<L::Point, 8>{{{0,0}, {599,599}, {300,300}, {272,300},
            {272,274}, {450,450}, {250,250}, {449,449}}})
        CHECK(!L::Matches(3,600,600,[p](int x, int y) {
            return x == p.x && y == p.y ? std::uint32_t{255} : static_cast<std::uint32_t>(L::TileAt(x,y));
        }));
    CHECK(!L::Matches(3,600,600,[](int,int) { return TileType::Grass; }));
    CHECK(!V1::Matches(3,600,600,exact) && calls == 0);
    volatile std::size_t throwAt = 17; std::size_t visits = 0; bool threw = false;
    try {
        L::Matches(3,600,600,[&](int x, int y) -> TileType {
            if (++visits == throwAt) throw std::runtime_error("lookup fixture");
            return L::TileAt(x,y);
        });
    } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw && visits == 17);
}
}
int main()
{
    GridAndReachability(); TranslationAndLegacyIsolation(); SafetyAndAdmission();
    std::printf("PASS Edinburgh outskirts layout: %llu checks\n", static_cast<unsigned long long>(checks));
}
