cmake_minimum_required(VERSION 3.22)
project(MMOGameQtClient VERSION 0.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
find_package(Qt6 6.2 REQUIRED COMPONENTS Widgets Network)
include(CTest)
if(NOT TARGET mmo_client_core)
    add_subdirectory(../ClientCore ${CMAKE_CURRENT_BINARY_DIR}/ClientCore)
endif()

add_library(mmo_qt_client STATIC WireClient.cpp GameSession.cpp GameWindow.cpp WorldView.cpp)
target_include_directories(mmo_qt_client PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../Shared)
target_link_libraries(mmo_qt_client PUBLIC Qt6::Widgets Qt6::Network mmo_client_core)
if(MSVC)
    target_compile_options(mmo_qt_client PRIVATE /W4 /WX /utf-8)
else()
    target_compile_options(mmo_qt_client PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

qt_add_executable(MMOGameQtClient main.cpp)
target_link_libraries(MMOGameQtClient PRIVATE mmo_qt_client)
set_target_properties(MMOGameQtClient PROPERTIES WIN32_EXECUTABLE ON MACOSX_BUNDLE ON)

include(CTest)
if(BUILD_TESTING)
    find_package(Qt6 REQUIRED COMPONENTS Test)
    add_executable(qt_client_tests tests/qt_client_tests.cpp)
    target_link_libraries(qt_client_tests PRIVATE mmo_qt_client Qt6::Test)
    add_test(NAME qt_client_network_and_state COMMAND qt_client_tests -platform offscreen
        -o "${CMAKE_CURRENT_BINARY_DIR}/qt-client-results.xml,junitxml" -o "-,txt")
    set_tests_properties(qt_client_network_and_state PROPERTIES TIMEOUT 30)
    add_executable(qt_tls_tests tests/qt_tls_tests.cpp)
    target_link_libraries(qt_tls_tests PRIVATE mmo_qt_client Qt6::Test)
    if(MSVC)
        target_compile_options(qt_tls_tests PRIVATE /W4 /WX /utf-8)
    else()
        target_compile_options(qt_tls_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
    add_test(NAME qt_client_tls_profiles COMMAND qt_tls_tests
        -o "${CMAKE_CURRENT_BINARY_DIR}/qt-tls-results.xml,junitxml" -o "-,txt")
    set_tests_properties(qt_client_tls_profiles PROPERTIES TIMEOUT 45)
    foreach(suite IN ITEMS release_hello portal portal_ui party party_loot party_process follow follow_process)
        add_executable(qt_${suite}_tests tests/qt_${suite}_tests.cpp)
        target_link_libraries(qt_${suite}_tests PRIVATE mmo_qt_client Qt6::Test)
        if(MSVC)
            target_compile_options(qt_${suite}_tests PRIVATE /W4 /WX /utf-8)
        else()
            target_compile_options(qt_${suite}_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
        endif()
    endforeach()
    add_test(NAME qt_client_release_hello COMMAND qt_release_hello_tests
        -o "${CMAKE_CURRENT_BINARY_DIR}/qt-release-hello-results.xml,junitxml" -o "-,txt")
    set_tests_properties(qt_client_release_hello PROPERTIES TIMEOUT 30)
    add_test(NAME qt_client_portal_transfer COMMAND qt_portal_tests
        -o "${CMAKE_CURRENT_BINARY_DIR}/qt-portal-results.xml,junitxml" -o "-,txt")
    add_test(NAME qt_client_portal_ui COMMAND qt_portal_ui_tests -platform offscreen
        -o "${CMAKE_CURRENT_BINARY_DIR}/qt-portal-ui-results.xml,junitxml" -o "-,txt")
    add_test(NAME qt_client_party COMMAND qt_party_tests -platform offscreen
        -o "${CMAKE_CURRENT_BINARY_DIR}/qt-party-results.xml,junitxml" -o "-,txt")
    set_tests_properties(qt_client_portal_transfer PROPERTIES TIMEOUT 60)
    set_tests_properties(qt_client_portal_ui PROPERTIES TIMEOUT 30)
    set_tests_properties(qt_client_party PROPERTIES TIMEOUT 40)
    add_test(NAME qt_client_party_loot COMMAND qt_party_loot_tests -platform offscreen
        -o "${CMAKE_CURRENT_BINARY_DIR}/qt-party-loot-results.xml,junitxml" -o "-,txt")
    set_tests_properties(qt_client_party_loot PROPERTIES TIMEOUT 45)
    add_test(NAME qt_client_follow COMMAND qt_follow_tests -platform offscreen
        -o "${CMAKE_CURRENT_BINARY_DIR}/qt-follow-results.xml,junitxml" -o "-,txt")
    set_tests_properties(qt_client_follow PROPERTIES TIMEOUT 60)
    option(MMO_ENABLE_QT_PARTY_PROCESS_TESTS "Run a real SQLite server and two Qt GameSessions for Party v1" OFF)
    set(MMO_QT_PARTY_SERVER_EXE "" CACHE FILEPATH "Matching server executable for the optional Qt party process test")
    if(MMO_ENABLE_QT_PARTY_PROCESS_TESTS OR MMO_QT_PARTY_SERVER_EXE)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        set(_party_server_argument)
        if(MMO_QT_PARTY_SERVER_EXE)
            list(APPEND _party_server_argument --spawn "${MMO_QT_PARTY_SERVER_EXE}")
        endif()
        add_test(NAME qt_client_party_process
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../tests/qt_party_process_smoke.py
                --client $<TARGET_FILE:qt_party_process_tests>
                --junit "${CMAKE_CURRENT_BINARY_DIR}/qt-party-process-results.xml" ${_party_server_argument})
        set_tests_properties(qt_client_party_process PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
        add_test(NAME qt_client_follow_process
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../tests/qt_follow_process_smoke.py
                --client $<TARGET_FILE:qt_follow_process_tests>
                --junit "${CMAKE_CURRENT_BINARY_DIR}/qt-follow-process-results.xml" ${_party_server_argument})
        set_tests_properties(qt_client_follow_process PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
    endif()
    if(WIN32)
        get_target_property(_qt_core_dll Qt6::Core IMPORTED_LOCATION_RELEASE)
        get_filename_component(_qt_bin "${_qt_core_dll}" DIRECTORY)
        set_tests_properties(qt_client_network_and_state PROPERTIES ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${_qt_bin}")
        set_tests_properties(qt_client_tls_profiles PROPERTIES ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${_qt_bin}")
        set_tests_properties(qt_client_release_hello qt_client_portal_transfer qt_client_portal_ui qt_client_party qt_client_party_loot qt_client_follow PROPERTIES
            ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${_qt_bin}")
        if(TEST qt_client_party_process)
            set_tests_properties(qt_client_party_process qt_client_follow_process PROPERTIES
                ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${_qt_bin}")
        endif()
    endif()
endif()

install(TARGETS MMOGameQtClient BUNDLE DESTINATION . RUNTIME DESTINATION bin)
