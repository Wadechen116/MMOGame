// Lane p1town: safe town map (map 3), NPC registry, town portals. Usage: town_tests <repo root>
// Real MonsterManager (GameData.h) through the AI test seam; real PortalTable; NpcRegistry.
// Mutant (WILL_FAIL): TOWN_MUTANT_SPAWN_MONSTERS (the safe map no longer forces zero monsters).
#define MMO_GAMESERVER_TEST_SEAM 1
#include "GameData.h"
#include "PortalTable.h"
#include <NpcRegistry.h>
#include <TownRules.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {
unsigned checks = 0;
void Check(bool ok, int line)
{
    ++checks;
    if (!ok) { std::fprintf(stderr, "FAIL town_tests line %d\n", line); std::exit(1); }
}
#define CHECK(c) Check(bool(c), __LINE__)

using mmo::world::NpcError;
using mmo::world::NpcRegistry;
namespace town = mmo::world::town;

NpcRegistry::Config TownCfg()
{
    NpcRegistry::Config c;
    c.mapSizes[3] = {200.0f, 200.0f};
    return c;
}

void ExpectErr(const std::string& text, NpcError e, size_t line)
{
    NpcRegistry r;
    const auto res = r.LoadText(text, TownCfg());
    if (res.error != e || res.line != line)
        std::fprintf(stderr, "  got %s for: %s\n", res.Describe().c_str(), text.c_str());
    CHECK(res.error == e && res.line == line);
    CHECK(res.Describe().find(text.substr(0, 3) == "npc" ? "Armsmaster" : "\x01") == std::string::npos);
}

void ParserCases()
{
    NpcRegistry r;
    auto ok = r.LoadText("# c\n\nnpc 7 3 10 20.5 90 Potion 2.5 Healer  Ann\r\nnpc 5 1 900 900 0 Mount 4 Stable Bo\n", TownCfg());
    CHECK(ok.ok() && r.Size() == 2);
    CHECK(r.All()[0].id == 5 && r.All()[1].id == 7);  // sorted by id
    const auto* a = r.ById(7);
    CHECK(a && a->map == 3 && a->x == 10.0f && a->y == 20.5f && a->facing == 90 && a->radius == 2.5f);
    CHECK(a->kind == mmo::world::NpcKind::Potion && a->name == "Healer Ann");
    CHECK(r.OnMap(3).size() == 1 && r.OnMap(1).size() == 1 && r.OnMap(2).empty());
    CHECK(r.LoadText("", TownCfg()).ok() && r.Size() == 0);

    ExpectErr("npc 1 3 10 10 0 Potion 2\n", NpcError::Syntax, 1);                       // missing name
    ExpectErr("# x\nnpx 1 3 10 10 0 Potion 2 A\n", NpcError::Syntax, 2);
    ExpectErr("npc 0 3 10 10 0 Potion 2 A\n", NpcError::BadId, 1);
    ExpectErr("npc 70000 3 10 10 0 Potion 2 A\n", NpcError::BadId, 1);
    ExpectErr("npc -1 3 10 10 0 Potion 2 A\n", NpcError::BadId, 1);
    ExpectErr("npc 1 3 10 10 0 Potion 2 A\nnpc 1 3 20 20 0 Potion 2 B\n", NpcError::DuplicateId, 2);
    ExpectErr("npc 1 0 10 10 0 Potion 2 A\n", NpcError::BadMap, 1);
    ExpectErr("npc 1 3 nan 10 0 Potion 2 A\n", NpcError::BadCoord, 1);
    ExpectErr("npc 1 3 1e3 10 0 Potion 2 A\n", NpcError::BadCoord, 1);
    ExpectErr("npc 1 3 -1 10 0 Potion 2 A\n", NpcError::BadCoord, 1);
    ExpectErr("npc 1 3 10. 10 0 Potion 2 A\n", NpcError::BadCoord, 1);
    ExpectErr("npc 1 3 200 10 0 Potion 2 A\n", NpcError::OutOfMap, 1);                  // town is 200x200
    ExpectErr("npc 1 3 10 10 360 Potion 2 A\n", NpcError::BadFacing, 1);
    ExpectErr("npc 1 3 10 10 0 potion 2 A\n", NpcError::BadKind, 1);
    ExpectErr("npc 1 3 10 10 0 Potion 0.5 A\n", NpcError::BadRadius, 1);
    ExpectErr("npc 1 3 10 10 0 Potion 9 A\n", NpcError::BadRadius, 1);
    ExpectErr("npc 1 3 10 10 0 Potion 2 ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456\n", NpcError::BadName, 1);  // 33
    ExpectErr("npc 1 3 10 10 0 Potion 2 A\xc3\xa9\n", NpcError::BadName, 1);
    ExpectErr("npc 1 3 10 10 0 Potion 2 A\nnpc 2 3 10.5 10 0 Potion 2 B\n", NpcError::TooClose, 2);
    ExpectErr(std::string("npc 1 3 10 10 0 Potion 2 ") + std::string(250, 'x') + "\n", NpcError::LineTooLong, 1);
    // a failed load keeps the previous table
    NpcRegistry keep;
    CHECK(keep.LoadText("npc 9 3 10 10 0 Potion 2 A\n", TownCfg()).ok());
    CHECK(!keep.LoadText("npc 1 3 10 10 0 Bogus 2 A\n", TownCfg()).ok() && keep.Size() == 1 && keep.ById(9));
}

void InteractCases(const NpcRegistry& r)
{
    using mmo::world::InteractResult;
    const auto* kael = r.ById(1001);
    CHECK(kael && kael->name == "Armsmaster Kael" && kael->kind == mmo::world::NpcKind::WeaponShop);
    CHECK(r.CanInteract(kael->x, kael->y, 3, 1001));
    CHECK(r.CanInteract(kael->x + kael->radius, kael->y, 3, 1001));          // edge inclusive
    CHECK(r.Check(kael->x + kael->radius + 0.01f, kael->y, 3, 1001) == InteractResult::OutOfRange);
    CHECK(r.Check(kael->x, kael->y, 1, 1001) == InteractResult::WrongMap);    // same coords, other map
    CHECK(r.Check(kael->x, kael->y, 3, 4242) == InteractResult::UnknownNpc);
    CHECK(r.Check(NAN, kael->y, 3, 1001) == InteractResult::BadPosition);
    CHECK(r.Check(kael->x, INFINITY, 3, 1001) == InteractResult::BadPosition);
}

void DataFiles(const std::string& root, NpcRegistry& npcs, mmo::core::PortalTable& portals)
{
    mmo::core::PortalTable::Config pc;
    pc.mapSizes[1] = {1000.f, 1000.f};
    pc.mapSizes[2] = {1000.f, 1000.f};
    pc.mapSizes[3] = {town::kTownMapSize, town::kTownMapSize};
    const auto pr = portals.LoadFile(root + "/Server/Data/portals_town.txt", pc);
    if (!pr.ok()) std::fprintf(stderr, "portals_town: %s\n", pr.Describe().c_str());
    CHECK(pr.ok() && portals.Size() == 6);
    const auto nr = npcs.LoadFile(root + "/Server/Data/town_npcs.txt", TownCfg());
    if (!nr.ok()) std::fprintf(stderr, "town_npcs: %s\n", nr.Describe().c_str());
    CHECK(nr.ok() && npcs.Size() == 10 && npcs.OnMap(town::kTownMapId).size() == 10);
    bool kinds[11] = {};
    for (const auto& d : npcs.All()) {
        kinds[(int)d.kind] = true;
        CHECK(!portals.Find(d.map, d.x, d.y));  // no NPC stands in a portal
        // the town spawn point does not let a fresh arrival use any NPC by accident... except none: plaza is clear
        CHECK(!npcs.CanInteract(town::kTownSpawnX, town::kTownSpawnY, 3, d.id));
    }
    for (int k = 1; k <= 9; ++k) CHECK(kinds[k]);  // every service kind is present (10 = Goddess staged separately, lane comp)
    CHECK(!portals.Find(3, town::kTownSpawnX, town::kTownSpawnY));
}

void PortalRoundTrip(const mmo::core::PortalTable& portals)
{
    // map 1 -> town: step into map 1 south gate
    const auto* in = portals.Find(1, 504.f, 904.f);
    CHECK(in && in->id == 102 && in->map == town::kTownMapId && in->world == 1 && in->region == 1);
    CHECK(!portals.Find(in->map, in->tx, in->ty));  // arrival is not inside a town portal (no ping-pong)
    // walk from the arrival to the town west gate, take it back to map 1
    const auto* out = portals.Find(3, 14.f, 50.f);
    CHECK(out && out->id == 301 && out->map == 1);
    CHECK(!portals.Find(1, out->tx, out->ty));
    const float dx = out->tx - 504.f, dy = out->ty - 904.f;
    CHECK(std::sqrt(dx * dx + dy * dy) < 30.f);  // back near the gate the player left from
    // map 2 <-> town and the unchanged map 1 <-> map 2 links
    const auto* in2 = portals.Find(2, 504.f, 904.f);
    CHECK(in2 && in2->map == 3 && !portals.Find(3, in2->tx, in2->ty));
    const auto* out2 = portals.Find(3, 94.f, 50.f);
    CHECK(out2 && out2->map == 2 && !portals.Find(2, out2->tx, out2->ty));
    CHECK(portals.ById(101) && portals.ById(101)->map == 2 && portals.ById(201) && portals.ById(201)->map == 1);
}

PlayerEntity& AddPlayer(uint32_t sid, float x, float y)
{
    PlayerEntity* p = PlayerManager::GetInstance().CreatePlayer(sid, sid);
    p->characterCreated = true;
    p->hp = 100;
    p->x = x;
    p->y = y;
    return *p;
}

MonsterEntity& AddMonster(float x, float y, uint32_t target)
{
    auto& ms = MonsterManager::GetInstance().GetMonsters();
    MonsterEntity m;
    m.id = (uint32_t)ms.size() + 1;
    m.x = m.patrolX = x;
    m.y = m.patrolY = y;
    m.attack = 50;
    m.aggroTarget = target;
    ms.push_back(m);
    return ms.back();
}

void SafeTown()
{
    auto& mm = MonsterManager::GetInstance();
    // the town map: full spawn table requested, zero monsters, still zero after ticks
    MonsterManager::wholeMapSafe = town::IsSafeMap(3);
    CHECK(MonsterManager::wholeMapSafe && !town::IsSafeMap(1) && !town::IsSafeMap(2));
    mm.Initialize(-1);
    CHECK(mm.GetMonsters().empty());
    for (int i = 0; i < 3; ++i) mm.Update();
    CHECK(mm.GetMonsters().empty());

    // no monster damage in town even if one existed (defence in depth): adjacent, aggroed, cooldown ready
    PlayerEntity& p = AddPlayer(1, 60.f, 60.f);
    MonsterEntity& m = AddMonster(61.f, 60.f, 1);
    mm.StepMonsterAiForTest(m, 100000, 0.1f);
    CHECK(PlayerManager::GetInstance().GetPlayer(1)->hp == 100 && m.aggroTarget == 0);
    m.lastMoveTime = 100000;  // no wander this step: only the aggro scan
    mm.StepMonsterAiForTest(m, 100001, 0.1f);
    CHECK(m.aggroTarget == 0 && !MonsterManager::Targetable(p));
    // no PvP in town: policy gate (no PvP code path exists; any future one must consult AllowPvp)
    CHECK(!town::AllowPvp(3) && !town::AllowMonsterSpawn(3) && !town::MonstersMayTarget(3));
    mm.GetMonsters().clear();
    PlayerManager::GetInstance().RemovePlayer(1);
}

void ChaseStopsAtPortal(const mmo::core::PortalTable& portals)
{
    // map 1: a monster chases a player toward the town gate; the player takes the portal (leaves this map's
    // PlayerManager); the monster drops the target and leashes on map 1. Monsters never use portals.
    auto& mm = MonsterManager::GetInstance();
    MonsterManager::wholeMapSafe = town::IsSafeMap(1);
    mm.Initialize(0);
    CHECK(mm.GetMonsters().empty() && !MonsterManager::wholeMapSafe);
    AddPlayer(2, 504.f, 895.f);
    MonsterEntity& m = AddMonster(504.f, 885.f, 2);
    const float y0 = m.y;
    mm.StepMonsterAiForTest(m, 200000, 0.25f);
    CHECK(m.aggroTarget == 2 && m.y > y0);  // chasing on map 1
    // player steps into the gate -> transfer (server removes the player from map 1)
    CHECK(portals.Find(1, 504.f, 904.f) && portals.Find(1, 504.f, 904.f)->map == 3);
    PlayerManager::GetInstance().RemovePlayer(2);
    const float y1 = m.y;
    m.lastMoveTime = 200001;
    mm.StepMonsterAiForTest(m, 200002, 0.25f);
    CHECK(m.aggroTarget == 0);
    CHECK(!portals.Find(1, m.x, m.y) && m.y <= y1 + 0.5f);  // stays on map 1, outside the gate
    mm.GetMonsters().clear();
}
} // namespace

int main(int argc, char** argv)
{
    if (argc < 2) { std::fprintf(stderr, "usage: town_tests <repo root>\n"); return 2; }
    const std::string root = argv[1];
    ParserCases();
    NpcRegistry npcs;
    mmo::core::PortalTable portals;
    DataFiles(root, npcs, portals);
    InteractCases(npcs);
    PortalRoundTrip(portals);
    SafeTown();
    ChaseStopsAtPortal(portals);
    std::printf("town_tests OK (%u checks)\n", checks);
    return 0;
}
