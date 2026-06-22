// ECS components for the authoritative world (EnTT registry).
#pragma once
#include <cstdint>

namespace wairld {

struct Vec3 { float x = 0.f, y = 0.f, z = 0.f; };

// Authoritative transform (server owns this).
struct Position { Vec3 v; };
struct Velocity { Vec3 v; };
struct Yaw      { float radians = 0.f; };

// Network identity stable across the session (sent to clients).
struct NetId    { uint32_t id = 0; };

// Tags
struct PlayerTag {};   // a real connected player avatar
struct NpcTag    {};   // server-driven NPC / crowd agent

} // namespace wairld
