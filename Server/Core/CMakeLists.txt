# Game core modules (owner: Claude). Root does: add_subdirectory(Server/Core) and links mmo_core into MMOGameServer.
# Only portable, network-free modules live in mmo_core; the network transport target is linked by the root.
cmake_minimum_required(VERSION 3.16)
project(mmo_core LANGUAGES CXX)

set(MMO_ROOT ${CMAKE_CURRENT_LIST_DIR}/../..)

if(NOT TARGET mmo_persistence)
  add_subdirectory(${MMO_ROOT}/Server/Persistence ${CMAKE_CURRENT_BINARY_DIR}/persistence)
endif()

add_library(mmo_core STATIC
  SaveCoordinator.cpp
  GuildReconcile.cpp
  CharacterLease.cpp
  RegistrationGate.cpp
  WorldAuthority.cpp
  WorldService.cpp
  RegionStandby.cpp
  Aoi.cpp
  TickMetrics.cpp
  MotionCore.cpp
  VitalsCore.cpp
  PortalTable.cpp
  PartyCore.cpp
)
target_compile_features(mmo_core PUBLIC cxx_std_17)
target_include_directories(mmo_core PUBLIC ${CMAKE_CURRENT_LIST_DIR} ${MMO_ROOT}/Server/Platform)
target_link_libraries(mmo_core PUBLIC mmo_persistence mmo_store_factory)
# Bench builds: scoped per-phase tick timing ([PROFILE] lines, BenchProfile.h). No effect on normal builds.
if(MMO_ENABLE_BENCH)
  target_compile_definitions(mmo_core PUBLIC MMO_ENABLE_BENCH=1)
endif()
# Windows: timeBeginPeriod fallback of the game-loop tick timer (HighResTickTimer).
if(WIN32)
  target_link_libraries(mmo_core PUBLIC winmm)
endif()
if(MSVC)
  target_compile_options(mmo_core PRIVATE /W4 /WX /utf-8)
else()
  target_compile_options(mmo_core PRIVATE -Wall -Wextra -Werror)
endif()

if(BUILD_TESTING OR PROJECT_IS_TOP_LEVEL)
  enable_testing()
  add_executable(core_tests ${MMO_ROOT}/tests/persistence/core_tests.cpp)
  target_link_libraries(core_tests PRIVATE mmo_core mmo_sqlite)
  add_test(NAME core_tests COMMAND core_tests ${CMAKE_CURRENT_BINARY_DIR})
  add_executable(stale_reload_tests ${MMO_ROOT}/tests/persistence/stale_reload_tests.cpp)
  target_link_libraries(stale_reload_tests PRIVATE mmo_core mmo_sqlite)
  add_test(NAME stale_reload_tests COMMAND stale_reload_tests ${CMAKE_CURRENT_BINARY_DIR})
  # Socket-free GameServer guild/economy reconciliation (GuildReconcile + GuildCache over GameData's managers).
  add_executable(guild_reconcile_tests ${MMO_ROOT}/tests/persistence/guild_reconcile_tests.cpp)
  target_include_directories(guild_reconcile_tests PRIVATE ${MMO_ROOT}/Shared)
  target_link_libraries(guild_reconcile_tests PRIVATE mmo_core mmo_sqlite)
  add_test(NAME guild_reconcile_tests COMMAND guild_reconcile_tests ${CMAKE_CURRENT_BINARY_DIR})
  add_executable(character_lease_tests ${MMO_ROOT}/tests/persistence/character_lease_tests.cpp)
  target_link_libraries(character_lease_tests PRIVATE mmo_core mmo_sqlite)
  # Live shared-world authority: decisions + WorldService end to end on a SQLite file.
  add_executable(world_authority_tests ${MMO_ROOT}/tests/persistence/world_authority_tests.cpp)
  target_link_libraries(world_authority_tests PRIVATE mmo_core mmo_sqlite)
  add_test(NAME world_authority_tests COMMAND world_authority_tests ${CMAKE_CURRENT_BINARY_DIR})
  add_test(NAME character_lease_tests COMMAND character_lease_tests ${CMAKE_CURRENT_BINARY_DIR})
  # Hot standby state machine (fake reader/clock) + standby takeover against a real SQLite owner.
  add_executable(region_standby_tests ${MMO_ROOT}/tests/persistence/region_standby_tests.cpp)
  target_link_libraries(region_standby_tests PRIVATE mmo_core mmo_sqlite)
  add_test(NAME region_standby_tests COMMAND region_standby_tests ${CMAKE_CURRENT_BINARY_DIR})
  # Startup registration / heartbeat fail-stop decisions with a fake registrar + enforcement via the openers.
  add_executable(registration_gate_tests ${MMO_ROOT}/tests/persistence/registration_gate_tests.cpp)
  target_link_libraries(registration_gate_tests PRIVATE mmo_core mmo_sqlite)
  add_test(NAME registration_gate_tests COMMAND registration_gate_tests ${CMAKE_CURRENT_BINARY_DIR})
  # Deterministic in-process GameServer (header) with a fake transport and fault-injected SQLite stores: event
  # interleavings (packets sent, OnReceive gates, lost replies, kill grants, guild admin, lease loss, fail-stop).
  add_executable(gameserver_interleave_tests ${MMO_ROOT}/tests/persistence/gameserver_interleave_tests.cpp)
  target_include_directories(gameserver_interleave_tests PRIVATE ${MMO_ROOT}/Shared)
  target_compile_definitions(gameserver_interleave_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(gameserver_interleave_tests PRIVATE mmo_core mmo_sqlite)
  if(MSVC)
    target_compile_options(gameserver_interleave_tests PRIVATE /utf-8 /bigobj)
  endif()
  add_test(NAME gameserver_interleave_tests COMMAND gameserver_interleave_tests ${CMAKE_CURRENT_BINARY_DIR})
  set_tests_properties(gameserver_interleave_tests PROPERTIES TIMEOUT 180)
  # Map-side reliable social delivery wired into GameServer (fake IMapSocialBridge, same in-process harness).
  add_executable(map_social_core_tests ${MMO_ROOT}/tests/persistence/map_social_core_tests.cpp)
  target_include_directories(map_social_core_tests PRIVATE ${MMO_ROOT}/Shared)
  target_compile_definitions(map_social_core_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(map_social_core_tests PRIVATE mmo_core mmo_sqlite)
  if(MSVC)
    target_compile_options(map_social_core_tests PRIVATE /utf-8 /bigobj)
  endif()
  add_test(NAME map_social_core_tests COMMAND map_social_core_tests ${CMAKE_CURRENT_BINARY_DIR})
  set_tests_properties(map_social_core_tests PROPERTIES TIMEOUT 180)
  # Combat input validation ordering: rejected casts/attacks spend no MP and start no cooldown (same harness).
  add_executable(gameserver_combat_tests ${MMO_ROOT}/tests/persistence/gameserver_combat_tests.cpp)
  target_include_directories(gameserver_combat_tests PRIVATE ${MMO_ROOT}/Shared)
  target_compile_definitions(gameserver_combat_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(gameserver_combat_tests PRIVATE mmo_core mmo_sqlite)
  if(MSVC)
    target_compile_options(gameserver_combat_tests PRIVATE /utf-8 /bigobj)
  endif()
  add_test(NAME gameserver_combat_tests COMMAND gameserver_combat_tests ${CMAKE_CURRENT_BINARY_DIR})
  set_tests_properties(gameserver_combat_tests PROPERTIES TIMEOUT 180)
  # Motion v1 wired into GameServer: opt-in, MoveInput/SelfAck, AOI WorldSnapshot, ActionResult/CombatEvent (same harness).
  add_executable(gameserver_motion_tests ${MMO_ROOT}/tests/persistence/gameserver_motion_tests.cpp)
  target_include_directories(gameserver_motion_tests PRIVATE ${MMO_ROOT}/Shared)
  target_compile_definitions(gameserver_motion_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(gameserver_motion_tests PRIVATE mmo_core mmo_sqlite)
  if(MSVC)
    target_compile_options(gameserver_motion_tests PRIVATE /utf-8 /bigobj)
  endif()
  add_test(NAME gameserver_motion_tests COMMAND gameserver_motion_tests ${CMAKE_CURRENT_BINARY_DIR})
  set_tests_properties(gameserver_motion_tests PROPERTIES TIMEOUT 180)
  # Player vitals wired into GameServer: HP notifications, death gates, respawn (C2S 34 / S2C 1039).
  add_executable(gameserver_vitals_tests ${MMO_ROOT}/tests/persistence/gameserver_vitals_tests.cpp)
  target_include_directories(gameserver_vitals_tests PRIVATE ${MMO_ROOT}/Shared)
  target_compile_definitions(gameserver_vitals_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(gameserver_vitals_tests PRIVATE mmo_core mmo_sqlite)
  if(MSVC)
    target_compile_options(gameserver_vitals_tests PRIVATE /utf-8 /bigobj)
  endif()
  add_test(NAME gameserver_vitals_tests COMMAND gameserver_vitals_tests ${CMAKE_CURRENT_BINARY_DIR})
  set_tests_properties(gameserver_vitals_tests PROPERTIES TIMEOUT 180)
  # Motion v1 pure helpers: input queue, quantization, multipart snapshot builder, reply builders.
  add_executable(motion_core_tests ${MMO_ROOT}/tests/persistence/motion_core_tests.cpp)
  target_include_directories(motion_core_tests PRIVATE ${MMO_ROOT}/Shared)
  target_link_libraries(motion_core_tests PRIVATE mmo_core)
  if(MSVC)
    target_compile_options(motion_core_tests PRIVATE /utf-8)
  endif()
  add_test(NAME motion_core_tests COMMAND motion_core_tests)
  # WrongMap admission: a character on another map gets 421, never enters, lease freed at once (same harness).
  add_executable(gameserver_admission_tests ${MMO_ROOT}/tests/persistence/gameserver_admission_tests.cpp)
  target_include_directories(gameserver_admission_tests PRIVATE ${MMO_ROOT}/Shared)
  target_compile_definitions(gameserver_admission_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(gameserver_admission_tests PRIVATE mmo_core mmo_sqlite)
  if(MSVC)
    target_compile_options(gameserver_admission_tests PRIVATE /utf-8 /bigobj)
  endif()
  add_test(NAME gameserver_admission_tests COMMAND gameserver_admission_tests ${CMAKE_CURRENT_BINARY_DIR})
  set_tests_properties(gameserver_admission_tests PROPERTIES TIMEOUT 180)
  # Map portals: table parser/validation/lookup, transfer actor state machines, GameServer portal flow (same harness).
  add_executable(portal_table_tests ${MMO_ROOT}/tests/persistence/portal_table_tests.cpp)
  target_link_libraries(portal_table_tests PRIVATE mmo_core)
  target_compile_definitions(portal_table_tests PRIVATE MMO_PORTAL_SAMPLE_TABLE="${MMO_ROOT}/Server/Data/portals_two_maps.txt")
  add_test(NAME portal_table_tests COMMAND portal_table_tests ${CMAKE_CURRENT_BINARY_DIR})
  add_executable(transfer_actor_tests ${MMO_ROOT}/tests/persistence/transfer_actor_tests.cpp)
  target_link_libraries(transfer_actor_tests PRIVATE mmo_core)
  add_test(NAME transfer_actor_tests COMMAND transfer_actor_tests)
  add_executable(gameserver_portal_tests ${MMO_ROOT}/tests/persistence/gameserver_portal_tests.cpp)
  target_include_directories(gameserver_portal_tests PRIVATE ${MMO_ROOT}/Shared)
  target_compile_definitions(gameserver_portal_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(gameserver_portal_tests PRIVATE mmo_core mmo_sqlite)
  if(MSVC)
    target_compile_options(portal_table_tests PRIVATE /utf-8)
    target_compile_options(transfer_actor_tests PRIVATE /utf-8)
    target_compile_options(gameserver_portal_tests PRIVATE /utf-8 /bigobj)
  endif()
  add_test(NAME gameserver_portal_tests COMMAND gameserver_portal_tests ${CMAKE_CURRENT_BINARY_DIR})
  set_tests_properties(gameserver_portal_tests PROPERTIES TIMEOUT 180)
  add_executable(gameserver_portal_wire_tests ${MMO_ROOT}/tests/persistence/gameserver_portal_wire_tests.cpp)
  target_include_directories(gameserver_portal_wire_tests PRIVATE ${MMO_ROOT}/Shared)
  target_compile_definitions(gameserver_portal_wire_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(gameserver_portal_wire_tests PRIVATE mmo_core mmo_sqlite)
  if(MSVC)
    target_compile_options(gameserver_portal_wire_tests PRIVATE /utf-8 /bigobj)
  endif()
  add_test(NAME gameserver_portal_wire_tests COMMAND gameserver_portal_wire_tests ${CMAKE_CURRENT_BINARY_DIR})
  set_tests_properties(gameserver_portal_wire_tests PROPERTIES TIMEOUT 180)
endif()

# Legacy-protocol load baseline: N players in one AOI, downstream bytes per player/type + tick time (manual run;
# NOT registered with ctest). Configure with -DMMO_ENABLE_BENCH=ON (option declared in Server/Persistence).
if(MMO_ENABLE_BENCH)
  add_executable(gameserver_load_bench ${MMO_ROOT}/tests/persistence/gameserver_load_bench.cpp)
  target_include_directories(gameserver_load_bench PRIVATE ${MMO_ROOT}/Shared)
  target_compile_definitions(gameserver_load_bench PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(gameserver_load_bench PRIVATE mmo_core mmo_sqlite)
  if(MSVC)
    target_compile_options(gameserver_load_bench PRIVATE /utf-8 /bigobj)
  endif()
  # Real-network bot load (spawns a real MMOGameServer, bots over loopback TCP). Manual run, NOT in ctest.
  find_package(Threads REQUIRED)
  add_executable(net_bot_load ${MMO_ROOT}/tests/persistence/net_bot_load.cpp)
  target_include_directories(net_bot_load PRIVATE ${MMO_ROOT}/Shared)
  target_link_libraries(net_bot_load PRIVATE Threads::Threads)
  target_compile_features(net_bot_load PRIVATE cxx_std_17)
  if(WIN32)
    target_compile_definitions(net_bot_load PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(net_bot_load PRIVATE ws2_32 psapi winmm)
  endif()
  if(MSVC)
    target_compile_options(net_bot_load PRIVATE /utf-8)
  endif()
endif()

# MMOGameServer --social-* CLI validation (child process). MMOGameServer is defined later by the root, so the
# test is registered at the end of the root directory, only when that target exists.
if((BUILD_TESTING OR PROJECT_IS_TOP_LEVEL) AND NOT PROJECT_IS_TOP_LEVEL)
  add_executable(server_cli_social_tests ${MMO_ROOT}/tests/persistence/server_cli_social_tests.cpp)
  function(mmo_core_register_server_cli_social_test)
    if(TARGET MMOGameServer)
      add_test(NAME server_cli_social COMMAND server_cli_social_tests $<TARGET_FILE:MMOGameServer>)
      set_tests_properties(server_cli_social PROPERTIES TIMEOUT 120)
    endif()
  endfunction()
  cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL mmo_core_register_server_cli_social_test)
endif()

# Player vitals (HP/MP coalescing, death, respawn): pure module (VitalsCore.cpp is also in mmo_core, wired into GameServer).
if(BUILD_TESTING OR PROJECT_IS_TOP_LEVEL)
  add_executable(vitals_core_tests ${MMO_ROOT}/tests/persistence/vitals_core_tests.cpp ${CMAKE_CURRENT_LIST_DIR}/VitalsCore.cpp)
  target_compile_features(vitals_core_tests PRIVATE cxx_std_17)
  target_include_directories(vitals_core_tests PRIVATE ${CMAKE_CURRENT_LIST_DIR})
  if(MSVC)
    target_compile_options(vitals_core_tests PRIVATE /W4 /WX /utf-8)
  else()
    target_compile_options(vitals_core_tests PRIVATE -Wall -Wextra -Werror)
  endif()
  add_test(NAME vitals_core_tests COMMAND vitals_core_tests)
endif()

# Same-map party membership: pure module (PartyCore.cpp is in mmo_core, not wired into GameServer yet).
if(BUILD_TESTING OR PROJECT_IS_TOP_LEVEL)
  add_executable(party_core_tests ${MMO_ROOT}/tests/persistence/party_core_tests.cpp ${CMAKE_CURRENT_LIST_DIR}/PartyCore.cpp)
  target_compile_features(party_core_tests PRIVATE cxx_std_17)
  target_include_directories(party_core_tests PRIVATE ${CMAKE_CURRENT_LIST_DIR})
  if(MSVC)
    target_compile_options(party_core_tests PRIVATE /W4 /WX /utf-8)
  else()
    target_compile_options(party_core_tests PRIVATE -Wall -Wextra -Werror)
  endif()
  add_test(NAME party_core_tests COMMAND party_core_tests)
endif()
