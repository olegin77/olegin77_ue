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

// --- Combat (P-combat-1). Server-authoritative health + a capsule collision proxy per shootable entity. ---
struct Health {
    float hp    = 100.f;
    float maxHp = 100.f;
    bool  alive = true;
};
// Vertical capsule proxy (cm, UE-ish humanoid). center of the capsule = Position + (0,0,halfHeight).
struct HitCapsuleShape { float radius = 40.f; float halfHeight = 90.f; };

// --- P-combat-2: server-side rewind (lag compensation). Per-entity ring buffer of past transforms. ---
struct HitCapsuleSample {
    uint32_t tick = 0;          // server tick captured
    float    time = 0.f;        // server seconds (sub-tick interpolation)
    Vec3     center;            // capsule center that tick (Position + halfHeight)
    float    yaw = 0.f;
    bool     teleported = false;// discontinuous move -> break interpolation across it
};
// CAP = MAX_REWIND_MS(250)/TICK_MS(33.3) ~= 8 ticks, +interp bracket + jitter => 16 (~0.53 s). ~640 B/entity.
struct HitboxHistory {
    static constexpr int CAP = 16;
    HitCapsuleSample ring[CAP];
    int head = -1;   // index of newest (-1 = empty)
    int count = 0;
    void Push(const HitCapsuleSample& s) {
        head = (head + 1) % CAP;
        ring[head] = s;
        if (count < CAP) ++count;
    }
    // i=0 newest, i=1 previous, ... up to count-1.
    const HitCapsuleSample& At(int i) const { return ring[((head - i) % CAP + CAP) % CAP]; }
};

// --- P-combat-3: server-simulated projectile (rocket/arrow). Has Position but NO NetId (not a snapshot entity). ---
struct Projectile {
    uint32_t owner  = 0;      // shooter netId (skip self)
    uint16_t weapon = 0;
    Vec3     vel;             // cm/s (straight-line for the core; gravity/drag = later refinement)
    float    life   = 3.f;    // seconds remaining
    Vec3     prevPos;         // last-tick position — enables a continuous segment sweep (no tunneling)
    bool     alive  = true;
};

} // namespace wairld
