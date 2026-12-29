// Portable regression for the empty near/far macros exposed by Windows headers.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>
#include <cstdio>
#include <string_view>
#define near
#define far
#include "CollisionRules.h"
#ifndef near
#error CollisionRules must preserve the caller near macro
#endif
#ifndef far
#error CollisionRules must preserve the caller far macro
#endif
#define COLLISION_MACRO_SPELL_IMPL(x) #x
#define COLLISION_MACRO_SPELL(x) COLLISION_MACRO_SPELL_IMPL(x)
// A sentinel keeps the expanded argument nonempty for MSVC's traditional preprocessor.
static_assert(std::string_view(COLLISION_MACRO_SPELL(sentinel near)) == "sentinel", "near replacement changed");
static_assert(std::string_view(COLLISION_MACRO_SPELL(sentinel far)) == "sentinel", "far replacement changed");
int main()
{
    using namespace TerrainCollision;
    unsigned checks = 0, failures = 0;
    const auto check = [&](bool value) { ++checks; if (!value) ++failures; };
    std::vector<uint8_t> cells(36);
    for (unsigned y = 0; y < 6; ++y) for (unsigned x = 0; x < 6; ++x)
        if (x == 0 || y == 0 || x == 5 || y == 5) cells[y * 6 + x] = kPlayer | kMonster;
    cells[3 * 6 + 3] = kPlayer | kMonster;
    const CollisionView view{CollisionGrid::Create(1, 1, 6, 6, cells)};
    check(bool(view.grid));
    check(CanStand(view, {160, 160}));
    check(!CanStand(view, {224, 224}));
    const auto wall = SweepAabb(view, PlanMove({160, 224}, {260, 224}, 128));
    check(wall.GetStatus() == Status::Accepted && wall.Hit() && wall.Position() == Point{171, 224});
    const auto clear = SweepAabb(view, PlanMove({160, 160}, {260, 160}, 128));
    check(clear.GetStatus() == Status::Accepted && !clear.Hit() && clear.Position() == Point{260, 160});
    std::printf("collision_windows_macro_tests: %u checks, %u failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
