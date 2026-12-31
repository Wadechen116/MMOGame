#include "../Server/World/TownTerrainGate.h"
#include <EdinburghOutskirtsProfile.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>

namespace L = EdinburghOutskirtsLayout;
namespace V1 = EdinburghCityLayout;
namespace tc = TerrainCollision;
namespace world = mmo::world;
namespace {
std::uint64_t checks = 0;
#define CHECK(condition) do { ++checks; if (!(condition)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); std::exit(1); } } while (false)
struct RestoreWorld {
    bool enabled = world::g_edinburghOutskirtsEnabled;
    std::shared_ptr<const tc::CollisionGrid> placement = world::g_placementGrid;
    ~RestoreWorld() { world::g_edinburghOutskirtsEnabled = enabled; world::g_placementGrid = placement; }
};
// Frozen legacy formula from the existing Edinburgh server-layout regression.
// The assertions below call the actual World header implementation directly.
std::uint8_t LegacyTile(int x, int y, int width, int height)
{
    if (x == 0 || y == 0 || x == width - 1 || y == height - 1) return std::uint8_t(TileType::Wall);
    if (x % 20 == 0 || y % 20 == 0) return std::uint8_t(TileType::Path);
    if ((x * 7 + y * 13) % 37 == 0) return std::uint8_t(TileType::Tree);
    if ((x * 11 + y * 17) % 53 == 0) return std::uint8_t(TileType::Rock);
    if ((x * 3 + y * 5) % 71 == 0) return std::uint8_t(TileType::Water);
    return std::uint8_t(TileType::Grass);
}
tc::Point Centre(int x, int y)
{ return {std::int64_t(x) * tc::kScale + tc::kScale / 2, std::int64_t(y) * tc::kScale + tc::kScale / 2}; }
void SelectorAndLegacyBytes()
{
    CHECK(!world::g_edinburghOutskirtsEnabled);
    RestoreWorld restore;
    struct Case { std::uint32_t map; int width, height; };
    constexpr std::array<Case, 8> legacy{{
        {1,600,600}, {2,600,600}, {4,600,600}, {3,599,600},
        {3,600,599}, {3,256,256}, {3,200,199}, {3,199,200}
    }};
    for (const bool enabled : {false, true}) {
        world::g_edinburghOutskirtsEnabled = enabled;
        for (const auto sample : legacy) {
            CHECK(!world::UsesEdinburghOutskirtsLayout(sample.map, sample.width, sample.height));
            CHECK(!world::UsesEdinburghLayout(sample.map, sample.width, sample.height));
            for (int y = 0; y < sample.height; ++y) for (int x = 0; x < sample.width; ++x)
                CHECK(world::MapTile(sample.map, x, y, sample.width, sample.height) == LegacyTile(x,y,sample.width,sample.height));
        }
        CHECK(world::UsesEdinburghLayout(3,200,200));
        CHECK(!world::UsesEdinburghOutskirtsLayout(3,200,200));
        const auto original = world::BuildFormulaGrid(3,200,200);
        CHECK(original && original->Width() == 200 && original->Height() == 200);
        for (int y = 0; y < 200; ++y) for (int x = 0; x < 200; ++x) {
            CHECK(world::MapTile(3,x,y,200,200) == std::uint8_t(V1::TileAt(x,y)));
            CHECK(original->Blocked(x,y,tc::kPlayer) == !V1::Walkable(V1::TileAt(x,y)));
        }
    }
    world::g_edinburghOutskirtsEnabled = false;
    CHECK(!world::UsesEdinburghOutskirtsLayout(3,600,600));
    const auto off = world::BuildFormulaGrid(3,600,600);
    CHECK(off && off->Width() == 600 && off->Height() == 600);
    std::size_t differentFromExpanded = 0;
    for (int y = 0; y < 600; ++y) for (int x = 0; x < 600; ++x) {
        const auto tile = LegacyTile(x,y,600,600);
        CHECK(world::MapTile(3,x,y,600,600) == tile && world::FormulaTile(x,y,600,600) == tile);
        CHECK(off->Blocked(x,y,tc::kPlayer) == ((world::CellByte(tile) & tc::kPlayer) != 0));
        differentFromExpanded += tile != std::uint8_t(L::TileAt(x,y));
    }
    CHECK(differentFromExpanded > 10000);
}
void ExpandedGridAndStandability()
{
    RestoreWorld restore;
    world::g_edinburghOutskirtsEnabled = true;
    CHECK(world::UsesEdinburghOutskirtsLayout(3,600,600));
    const auto grid = world::BuildFormulaGrid(3,600,600);
    CHECK(grid && grid->Map() == 3 && grid->Width() == 600 && grid->Height() == 600 && grid->Revision() == 1);
    tc::CollisionView view{grid};
    world::TerrainPassability pathing(view);
    CHECK(pathing.Width() == 600 && pathing.Height() == 600);
    world::g_placementGrid = grid;
    std::size_t standable = 0;
    for (int y = 0; y < 600; ++y) for (int x = 0; x < 600; ++x) {
        const auto tile = L::TileAt(x,y); const bool free = L::Walkable(tile);
        const auto raw = std::uint8_t(tile);
        CHECK(world::MapTile(3,x,y,600,600) == raw);
        const auto encoded = std::uint8_t(raw | (free ? 0 : tc::kPlayer | tc::kMonster) |
            (tile == TileType::Wall ? tc::kSight : 0));
        CHECK(world::CellByte(raw) == encoded);
        CHECK(grid->Blocked(x,y,tc::kPlayer) == !free);
        CHECK(grid->Blocked(x,y,tc::kMonster) == !free);
        CHECK(grid->Blocked(x,y,tc::kSight) == (tile == TileType::Wall));
        CHECK(tc::CanStand(view,Centre(x,y),tc::kPlayer) == free);
        CHECK(tc::CanStand(view,Centre(x,y),tc::kMonster) == free);
        CHECK(pathing.Walkable(x,y) == free);
        standable += free;
    }
    CHECK(standable == 356470);
    CHECK(world::StandableHere(300.5f,300.5f,tc::kPlayer));
    CHECK(world::StandableHere(300.5f,300.5f,tc::kMonster));
    CHECK(!world::StandableHere(272.5f,290.5f,tc::kPlayer));
    CHECK(!world::StandableHere(277.5f,290.5f,tc::kMonster));
    const float nan = (std::numeric_limits<float>::quiet_NaN)();
    const float inf = (std::numeric_limits<float>::infinity)();
    for (const float value : std::array<float, 6>{{nan,inf,-inf,-1000.f,1000.f,(std::numeric_limits<float>::max)()}}) {
        CHECK(!world::StandableHere(value,300.5f,tc::kPlayer));
        CHECK(!world::StandableHere(300.5f,value,tc::kMonster));
    }
    // Built grids are immutable; changing the startup selector does not relabel
    // an already captured collision/placement view as the old formula.
    world::g_edinburghOutskirtsEnabled = false;
    CHECK(grid->Blocked(272,290,tc::kPlayer));
    CHECK(!world::StandableHere(272.5f,290.5f,tc::kPlayer));
}
void TownGateAndSweeps()
{
    RestoreWorld restore;
    for (const bool enabled : {false,true}) {
        world::g_edinburghOutskirtsEnabled = enabled;
        CHECK(!world::BuildTownTerrainGrid(false,3,600,600));
        CHECK(bool(world::BuildTownTerrainGrid(true,3,600,600)) == enabled);
        CHECK(world::BuildTownTerrainGrid(true,3,200,200) != nullptr);
        CHECK(!world::BuildTownTerrainGrid(false,3,200,200));
        for (const auto map : {1u,2u,4u}) {
            CHECK(!world::BuildTownTerrainGrid(true,map,600,600));
            CHECK(!world::BuildTownTerrainGrid(true,map,200,200));
        }
        CHECK(!world::BuildTownTerrainGrid(true,3,599,600));
        CHECK(!world::BuildTownTerrainGrid(true,3,600,599));
        CHECK(!world::BuildTownTerrainGrid(true,3,0,600));
        CHECK(!world::BuildTownTerrainGrid(true,3,-1,600));
    }
    world::g_edinburghOutskirtsEnabled = true;
    const auto grid = world::BuildTownTerrainGrid(true,3,600,600);
    CHECK(grid != nullptr);
    CHECK(!world::TownTerrainMoveAllowed(grid.get(),271.f,290.5f,271.8f,290.5f));
    CHECK(!world::TownTerrainMoveAllowed(grid.get(),278.6f,290.5f,278.f,290.5f));
    // Both endpoints are standable, but the swept body crosses moat + wall.
    CHECK(world::placement::Standable(grid.get(),271.5f,290.5f,tc::kPlayer));
    CHECK(world::placement::Standable(grid.get(),278.5f,290.5f,tc::kPlayer));
    CHECK(!world::TownTerrainMoveAllowed(grid.get(),271.5f,290.5f,278.5f,290.5f));
    CHECK(!world::TownTerrainMoveAllowed(grid.get(),278.5f,290.5f,271.5f,290.5f));
    struct Segment { float sx,sy,ex,ey; };
    constexpr std::array<Segment,4> bridges{{
        {271.5f,300.5f,278.5f,300.5f}, {321.5f,300.5f,328.5f,300.5f},
        {300.5f,273.5f,300.5f,280.5f}, {300.5f,319.5f,300.5f,328.5f}
    }};
    for (const auto step : bridges) {
        CHECK(world::placement::Standable(grid.get(),step.sx,step.sy,tc::kPlayer));
        CHECK(world::placement::Standable(grid.get(),step.ex,step.ey,tc::kPlayer));
        CHECK(world::TownTerrainMoveAllowed(grid.get(),step.sx,step.sy,step.ex,step.ey));
        CHECK(world::TownTerrainMoveAllowed(grid.get(),step.ex,step.ey,step.sx,step.sy));
    }
    CHECK(world::TownTerrainMoveAllowed(grid.get(),249.5f,300.5f,250.5f,300.5f));
    CHECK(world::TownTerrainMoveAllowed(grid.get(),249.5f,249.5f,250.5f,250.5f));
    CHECK(!world::TownTerrainMoveAllowed(grid.get(),1.5f,100.5f,0.5f,100.5f));
    CHECK(!world::TownTerrainMoveAllowed(grid.get(),598.5f,100.5f,599.5f,100.5f));
    CHECK(world::TownTerrainMoveAllowed(grid.get(),274.5f,290.5f,271.f,290.5f)); // existing blocked-start escape policy
    CHECK(world::TownTerrainMoveAllowed(nullptr,271.f,290.5f,274.f,290.5f)); // grid gate OFF only
    CHECK(!world::TownTerrainMoveAllowed(grid.get(),300.5f,300.5f,
        (std::numeric_limits<float>::quiet_NaN)(),300.5f));
    CHECK(!world::TownTerrainMoveAllowed(grid.get(),300.5f,300.5f,
        300.5f,(std::numeric_limits<float>::infinity)()));
}
void ProfileIsolation()
{
    namespace P = EdinburghOutskirtsProfile;
    constexpr auto enabled = P::Profile::DevelopmentEdinburghV1;
    for (const auto local : {2u,3u,4u,5u,6u,7u,8u}) {
        CHECK(P::LocalEnabled(enabled,local) == (local == 7));
        CHECK(!P::LocalEnabled(P::Profile::Disabled,local));
        for (const auto protocol : {0u,1u,2u}) for (const auto accepted : {2u,5u,6u,7u,8u})
            CHECK(P::SessionAccepted(enabled,local,protocol,accepted) == (local == 7 && protocol == 1 && accepted == 7));
    }
    CHECK(!TownFeatureProfile::SessionAccepted(TownFeatureProfile::Profile::DevelopmentTownV1,5,1,7));
    CHECK(!TownAdvancedProfile::SessionAccepted(TownAdvancedProfile::Profile::DevelopmentTownV2,6,1,7));
    CHECK(!TownFeatureProfile::LocalEnabled(TownFeatureProfile::Profile::DevelopmentTownV1,7));
    CHECK(!TownAdvancedProfile::LocalEnabled(TownAdvancedProfile::Profile::DevelopmentTownV2,7));
    CHECK(P::AllowsClientFrame(enabled,7,85,TownAdvancedWire::kGoddessRestoreSize));
    CHECK(P::AllowsClientFrame(enabled,7,86,TownAdvancedWire::kPetBuySize));
    CHECK(P::AllowsClientFrame(enabled,7,87,TownAdvancedWire::kPetSummonSize));
    CHECK(P::AllowsClientFrame(enabled,7,88,TownAdvancedWire::kPetDismissSize));
    CHECK(!P::AllowsClientFrame(enabled,7,80,TownServicesWire::kCapabilitiesSize));
    CHECK(!P::AllowsClientFrame(enabled,7,59,1));
    CHECK(!P::AllowsClientFrame(enabled,7,85,TownAdvancedWire::kGoddessRestoreSize + 1));
    CHECK(P::AllowsServerFrame(enabled,7,1111,TownAdvancedWire::kNpcSpawnV2Size));
    CHECK(P::AllowsServerFrame(enabled,7,1108,TownAdvancedWire::kGoddessResultSize));
    CHECK(P::AllowsServerFrame(enabled,7,1109,TownAdvancedWire::kPetRosterHeaderSize));
    CHECK(P::AllowsServerFrame(enabled,7,1110,TownAdvancedWire::kPetCatalogHeaderSize));
    CHECK(P::AllowsServerFrame(enabled,7,1113,TownAdvancedWire::kPetResultSize));
    CHECK(!P::AllowsServerFrame(enabled,7,1049,1));
    CHECK(!P::AllowsServerFrame(enabled,7,1060,1));
    CHECK(!P::AllowsServerFrame(enabled,7,1114,1));
    CHECK(!P::AllowsServerFrame(enabled,6,1111,TownAdvancedWire::kNpcSpawnV2Size));
}
}
int main()
{
    SelectorAndLegacyBytes(); ExpandedGridAndStandability(); TownGateAndSweeps(); ProfileIsolation();
    CHECK(!world::g_edinburghOutskirtsEnabled && !world::g_placementGrid);
    std::printf("PASS Edinburgh outskirts actual World: %llu checks\n", static_cast<unsigned long long>(checks));
}
