# WairldServer — headless authoritative simulation tier for WAIRLD (UE 5.8 client).
# Phase 1 foundation: EnTT ECS core + uniform-grid AOI + fixed-timestep sim loop.
# Transport (Valve GameNetworkingSockets) and binary snapshot protocol are wired next.
cmake_minimum_required(VERSION 3.20)
project(WairldServer CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)

# EnTT — header-only ECS (MIT). The authoritative world is an EnTT registry.
FetchContent_Declare(
  entt
  GIT_REPOSITORY https://github.com/skypjack/entt.git
  GIT_TAG v3.16.0
)
FetchContent_MakeAvailable(entt)

add_executable(WairldServer
  src/main.cpp
)
target_include_directories(WairldServer PRIVATE src)
target_link_libraries(WairldServer PRIVATE EnTT::EnTT)

if (MSVC)
  target_compile_options(WairldServer PRIVATE /O2 /W3)
else()
  target_compile_options(WairldServer PRIVATE -O2 -Wall)
endif()

# --- Next phase (commented until vendored/built) ---
# FetchContent GameNetworkingSockets (BSD-3) for the UDP transport, built without WebRTC.
# Recast/Detour for headless navmesh.
