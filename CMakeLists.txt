cmake_minimum_required(VERSION 3.20)
project(RaymanRavingRabbidsRecomp VERSION 0.0.1 LANGUAGES C CXX)
set(GBARECOMP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/gbarecomp" CACHE PATH "Shared engine")
include("${GBARECOMP_ROOT}/cmake/GbaGame.cmake")

# The bootstrapped host recompiler configure inherits this process environment.
# On Windows/MSYS2 the MinGW64 prefix is not on CMAKE_PREFIX_PATH by default,
# so FindZLIB in the shared cores cannot locate libz.dll.a without this hint.
if(CMAKE_C_COMPILER)
    get_filename_component(_tool_bin "${CMAKE_C_COMPILER}" DIRECTORY)
    get_filename_component(_tool_prefix "${_tool_bin}" DIRECTORY)
    if(EXISTS "${_tool_prefix}/include/zlib.h")
        set(ENV{CMAKE_PREFIX_PATH} "${_tool_prefix};$ENV{CMAKE_PREFIX_PATH}")
    endif()
endif()

gbarecomp_add_game(RaymanRavingRabbidsRecomp
    CONFIG game.toml
    DEBUG_PORT 19880
    WINDOW_TITLE "RaymanRavingRabbidsRecomp"
    SOURCES src/main.cpp src/widescreen.cpp)

# Local engine fix: bake the absolute engine source path into GBARECOMP_SRC_DIR
# so runtime self-heal compilation finds the overlay shim headers regardless of
# the working directory the executable is launched from.
get_target_property(_runtime_defs gbarecomp_runtime COMPILE_DEFINITIONS)
list(FILTER _runtime_defs EXCLUDE REGEX "^GBARECOMP_SRC_DIR=")
list(APPEND _runtime_defs "GBARECOMP_SRC_DIR=\"${GBARECOMP_ROOT}\"")
set_property(TARGET gbarecomp_runtime PROPERTY COMPILE_DEFINITIONS ${_runtime_defs})
