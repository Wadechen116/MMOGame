// Portable MonsterManager checks. The GameServer owns profile/map flag gating
// and authoritative kill rewards; this suite does not simulate a persistence grant.
#define MMO_GAMESERVER_TEST_SEAM 1
#include "../Server/Core/GameData.h"
#include <array>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

namespace {
namespace layout = EdinburghOutskirtsLayout;
std::size_t checks = 0;
void check(bool value) { ++checks; if (!value) throw std::runtime_error("check " + std::to_string(checks)); }
void clearWorld()
{
    auto& manager = MonsterManager::GetInstance();
    manager.GetMonsters().clear(); manager.respawnGate = {}; manager.onPlayerDamaged = {};
    manager.wholeMapSafe = false; manager.edinburghBeginnerMode = false;
    mmo::world::g_placementGrid.reset();
}
void setExpandedGrid()
{
    std::vector<std::uint8_t> cells;
    cells.reserve(std::size_t(layout::Width) * layout::Height);
    for (int y = 0; y < int(layout::Height); ++y)
        for (int x = 0; x < int(layout::Width); ++x)
        {
            const auto tile = layout::TileAt(x, y);
            auto cell = std::uint8_t(tile);
            if (!layout::Walkable(tile)) cell |= TerrainCollision::kMonster | TerrainCollision::kPlayer;
            cells.push_back(cell);
        }
    mmo::world::g_placementGrid = TerrainCollision::CollisionGrid::Create(
        layout::MapId, layout::LayoutVersion, layout::Width, layout::Height, std::move(cells));
    check(bool(mmo::world::g_placementGrid));
    world::g_width = int(layout::Width); world::g_height = int(layout::Height);
}
void validateMonsters()
{
    clearWorld(); setExpandedGrid(); auto& manager = MonsterManager::GetInstance();
    manager.edinburghBeginnerMode = true;
    std::srand(8123); const int expectedRandom = std::rand(); std::srand(8123);
    manager.Initialize(); check(std::rand() == expectedRandom);
    check(manager.GetMonsters().size() == 512);
    const auto points = MonsterManager::BeginnerSpawnAnchors();
    const auto repeat = MonsterManager::BeginnerSpawnAnchors();
    check(points.size() == 512); check(repeat.size() == points.size());
    std::set<std::pair<float,float>> unique;
    std::array<unsigned,36> coverage{};
    for (std::size_t i = 0; i < points.size(); ++i)
    {
        const auto& point = points[i]; const auto& monster = manager.GetMonsters()[i];
        check(point.x == repeat[i].x && point.y == repeat[i].y);
        check(unique.emplace(point.x,point.y).second);
        check(layout::IsBeginnerField(int(std::floor(point.x)),int(std::floor(point.y))));
        check(!MonsterManager::InSafeZone(point.x,point.y));
        check(mmo::world::StandableHere(point.x,point.y,TerrainCollision::kMonster));
        check(!layout::OnBridge(int(point.x),int(point.y)));
        check(monster.id == i + 1 && monster.edinburghBeginner);
        check(monster.type == MonsterType::Slime && monster.level == 1);
        check(monster.hp == 50 && monster.maxHp == 50 && monster.attack == 5 && monster.defense == 2);
        check(monster.expReward == 10 && monster.goldReward == 5);
        check(monster.x == point.x && monster.y == point.y);
        check(monster.patrolX == point.x && monster.patrolY == point.y);
        check(!MonsterManager::CanAggro(monster)); check(!monster.CanAttack());
        ++coverage[std::size_t(int(point.y)/100) * 6 + std::size_t(int(point.x)/100)];
    }
    for (const auto count : coverage) check(count >= 6);
    // The first16 contain a close cluster of four at each bridge approach.
    std::array<unsigned,4> nearExit{};
    for (std::size_t i = 0; i < 16; ++i)
    {
        const auto& point = points[i];
        if (point.x < layout::SafeArea.left && std::abs(point.y-layout::Plaza.y) < 8) ++nearExit[0];
        if (point.x >= layout::SafeArea.right && std::abs(point.y-layout::Plaza.y) < 8) ++nearExit[1];
        if (point.y < layout::SafeArea.top && std::abs(point.x-layout::Plaza.x) < 8) ++nearExit[2];
        if (point.y >= layout::SafeArea.bottom && std::abs(point.x-layout::Plaza.x) < 8) ++nearExit[3];
    }
    for (const auto count : nearExit) check(count == 4);
}
void noAggroOrChase()
{
    auto& manager = MonsterManager::GetInstance();
    auto* player = PlayerManager::GetInstance().CreatePlayer(987654,1);
    player->characterCreated = true; player->hp = 100;
    auto& monster = manager.GetMonsters().front();
    const float homeX = monster.x, homeY = monster.y;
    player->x = homeX + 1; player->y = homeY;
    check(MonsterManager::Targetable(*player));
    unsigned attacks = 0; manager.onPlayerDamaged = [&](uint32_t,PlayerEntity&,int32_t,uint64_t,uint32_t) { ++attacks; };
    for (const auto distance : {0.0f,1.0f,3.0f,6.0f,15.0f})
        for (unsigned tick = 0; tick < 20; ++tick)
        {
            player->x = homeX + distance;
            monster.aggroTarget = player->sessionId; monster.lastAttackTime = 0;
            manager.StepMonsterAiForTest(monster,5000+tick*300,0.25f);
            check(monster.aggroTarget == 0);
            check(monster.x == homeX && monster.y == homeY);
            check(monster.patrolX == homeX && monster.patrolY == homeY);
        }
    check(attacks == 0); check(player->hp == 100);
    manager.DamageMonster(monster.id,5,player->sessionId);
    check(monster.hp == 46); check(monster.aggroTarget == 0);
    manager.StepMonsterAiForTest(monster,99999,0.25f);
    check(monster.x == homeX && monster.y == homeY); check(attacks == 0);
    manager.DamageMonster(monster.id,100,player->sessionId);
    check(!monster.isAlive && monster.hp <= 0 && monster.respawnTime > 0);
    check(monster.aggroTarget == 0); check(monster.expReward == 10 && monster.goldReward == 5);
    monster.Reset(monster.id);
    check(monster.edinburghBeginner && monster.hp == 50 && monster.isAlive && !MonsterManager::CanAggro(monster));
    monster.x = homeX + 2; monster.y = homeY + 2; monster.aggroTarget = player->sessionId;
    manager.Respawn(monster);
    check(monster.x == homeX && monster.y == homeY); check(monster.edinburghBeginner && monster.aggroTarget == 0);
    monster.isAlive = false; monster.respawnTime = 0;
    manager.Update(); check(monster.isAlive && monster.x == homeX && monster.y == homeY);
    check(monster.edinburghBeginner && !MonsterManager::CanAggro(monster));
    // Appended GM monsters retain legacy behavior; the passive flag is per entity.
    const auto extraId = manager.SpawnExtra(MonsterType::Slime,30.5f,30.5f);
    check(extraId != 0); auto* extra = manager.GetMonster(extraId);
    check(extra && !extra->edinburghBeginner && MonsterManager::CanAggro(*extra));
    player->x = extra->x + 5; player->y = extra->y;
    extra->aggroTarget = player->sessionId;
    const auto extraX = extra->x;
    manager.StepMonsterAiForTest(*extra,10000,0.25f); check(extra->x > extraX);
    manager.onPlayerDamaged = {}; PlayerManager::GetInstance().RemovePlayer(987654);
}
void safeZonesAndCaps()
{
    auto& manager = MonsterManager::GetInstance();
    check(MonsterManager::InSafeZone(float(layout::Plaza.x),float(layout::Plaza.y)));
    check(!MonsterManager::InSafeZone(50,50));
    check(!MonsterManager::InSafeZone(std::numeric_limits<float>::infinity(),0));
    for (const auto cap : {0,1,17,511,512,900})
    {
        manager.GetMonsters().clear(); manager.Initialize(cap);
        check(manager.GetMonsters().size() == std::size_t((std::min)(cap,512)));
    }
    manager.GetMonsters().clear(); manager.wholeMapSafe = true; manager.Initialize();
    check(manager.GetMonsters().empty()); check(MonsterManager::InSafeZone(9.5f,9.5f));
    MonsterEntity standard; check(!MonsterManager::CanAggro(standard));
    PlayerEntity player; player.characterCreated = true;player.hp = 100;player.x = 400;player.y = 400;
    check(!MonsterManager::Targetable(player));
    // The off profile keeps the exact old circle and the full old spawn table.
    clearWorld(); manager.edinburghBeginnerMode = false;
    check(MonsterManager::InSafeZone(50,50)); check(MonsterManager::InSafeZone(59,50));
    check(!MonsterManager::InSafeZone(60,50)); check(!MonsterManager::InSafeZone(300,300));
    world::g_width = MAP_WIDTH; world::g_height = MAP_HEIGHT;
    manager.Initialize();
    std::size_t expected = 0; for (const auto& spawn : MonsterManager::SpawnTable()) expected += spawn.count;
    check(manager.GetMonsters().size() == expected);
    bool strongType = false;
    for (const auto& monster : manager.GetMonsters())
    {
        check(!monster.edinburghBeginner && MonsterManager::CanAggro(monster));
        if (monster.type != MonsterType::Slime) strongType = true;
    }
    check(strongType); clearWorld();
}
}
int main()
{
    try {validateMonsters();noAggroOrChase();safeZonesAndCaps();std::cout << "PASS " << checks << " checks\n";return 0;}
    catch(const std::exception& error) {std::cerr << "FAIL " << error.what() << '\n';return 1;}
}
