cmake_minimum_required(VERSION 3.20)
project(RaymanRavingRabbidsRecomp VERSION 0.0.1 LANGUAGES C CXX)
set(GBARECOMP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/gbarecomp" CACHE PATH "Shared engine")
include("${GBARECOMP_ROOT}/cmake/GbaGame.cmake")

gbarecomp_add_game(RaymanRavingRabbidsRecomp
    CONFIG game.toml
    DEBUG_PORT 19880
    WINDOW_TITLE "RaymanRavingRabbidsRecomp"
    SOURCES src/main.cpp src/widescreen.cpp)
