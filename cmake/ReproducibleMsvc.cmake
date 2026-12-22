# R27 verified Release executables with this toolset and paths without spaces.
# /d1trimfile is undocumented: re-run the two-path product check before adding
# another compiler version. The cache value acknowledges that verification;
# it is not a request for user permission. Debug is outside the verified scope.
option(MMO_REPRODUCIBLE_MSVC "Enable verified Release MSVC reproducible-build flags" OFF)
set(MMO_REPRO_MSVC_VERIFIED_VERSION "" CACHE STRING
    "Exact C/C++ compiler version verified by the R27 two-path product check")

if(MMO_REPRODUCIBLE_MSVC)
    if(NOT WIN32 OR CMAKE_CROSSCOMPILING OR
       NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC" OR
       NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
        message(FATAL_ERROR "MMO_REPRODUCIBLE_MSVC requires native Windows MSVC for both C and C++.")
    endif()
    if(NOT CMAKE_C_COMPILER_VERSION STREQUAL "19.51.36260.0" OR
       NOT CMAKE_CXX_COMPILER_VERSION STREQUAL "19.51.36260.0")
        message(FATAL_ERROR "Unverified MSVC toolset: C=${CMAKE_C_COMPILER_VERSION}, CXX=${CMAKE_CXX_COMPILER_VERSION}. The undocumented /d1trimfile flag requires a new two-path product verification.")
    endif()
    if(NOT MMO_REPRO_MSVC_VERIFIED_VERSION STREQUAL CMAKE_C_COMPILER_VERSION OR
       NOT MMO_REPRO_MSVC_VERIFIED_VERSION STREQUAL CMAKE_CXX_COMPILER_VERSION)
        message(FATAL_ERROR "Set MMO_REPRO_MSVC_VERIFIED_VERSION to the verified exact C/C++ compiler version (${CMAKE_C_COMPILER_VERSION}); this records verification of undocumented /d1trimfile.")
    endif()
    if(CMAKE_SOURCE_DIR MATCHES "[ \t]")
        message(FATAL_ERROR "MMO_REPRODUCIBLE_MSVC requires a source root without spaces or tabs; trailing-backslash quoting has not been verified for those paths.")
    endif()
    file(TO_NATIVE_PATH "${CMAKE_SOURCE_DIR}/" _mmo_repro_source_native)
    add_compile_options("$<$<AND:$<CONFIG:Release>,$<COMPILE_LANGUAGE:C,CXX>>:/d1trimfile:${_mmo_repro_source_native}>")
    add_link_options("$<$<CONFIG:Release>:/Brepro>")
    unset(_mmo_repro_source_native)
    message(STATUS "R27 Release-only reproducible MSVC flags enabled; /d1trimfile is undocumented and toolset changes require re-verification.")
endif()
