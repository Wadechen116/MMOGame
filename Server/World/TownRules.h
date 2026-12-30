#pragma once
// TownRules (lane p1town): the safe town map. Pure policy, no state, no I/O.
// Map 3 is the town ("Harbor of Embers", original name). One GameServer process serves one map (--map-id), so the
// town process is started with --map-id 3 --map-size 200 --portals Server/Data/portals_town.txt --enable-portals.
// Rules on a safe map:
//   - no monster spawns (MonsterManager::Initialize forces 0 whatever --monsters says);
//   - every player is untargetable by monsters (whole map is a safe zone: no aggro, no chase, no monster attack);
//   - no PvP. The server has no player-vs-player attack path today (CheckAttack/CheckSkill target monsters only);
//     AllowPvp() is the gate any future PvP path must consult.
// Monsters never cross maps: portals move players only. A monster chasing a player who steps through a portal loses
// its target (the player leaves the map's PlayerManager) and leashes on its own map.
#include <cstdint>

namespace mmo::world::town {

constexpr uint32_t kTownMapId = 3;
constexpr float kTownMapSize = 200.0f;  // --map-size 200
// Spawn / respawn point: the default safe-zone centre (MonsterManager::SAFE_ZONE_X/Y), the town plaza.
constexpr float kTownSpawnX = 50.0f, kTownSpawnY = 50.0f;

constexpr bool IsSafeMap(uint32_t mapId) { return mapId == kTownMapId; }
constexpr bool AllowMonsterSpawn(uint32_t mapId) { return !IsSafeMap(mapId); }
constexpr bool AllowPvp(uint32_t mapId) { return !IsSafeMap(mapId); }  // no map allows PvP yet; town never does
constexpr bool MonstersMayTarget(uint32_t mapId) { return !IsSafeMap(mapId); }

} // namespace mmo::world::town
