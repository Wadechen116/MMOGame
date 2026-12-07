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
  Aoi.cpp
  TickMetrics.cpp
)
target_compile_features(mmo_core PUBLIC cxx_std_17)
target_include_directories(mmo_core PUBLIC ${CMAKE_CURRENT_LIST_DIR} ${MMO_ROOT}/Server/Platform)
target_link_libraries(mmo_core PUBLIC mmo_persistence mmo_store_factory)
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
endif()
