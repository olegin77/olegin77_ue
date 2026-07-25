// Match.h — in-process deathmatch game-mode for WairldServer (P-mode-1). Grounded in _gamemode_instance_plan.md
// (Valve CS Deathmatch: perpetual round, frag/time limit, short-delay respawn, spawn protection; NockyCZ spawn-point
// model). Pure ECS state + systems on the existing 30 Hz tick loop — zero new dependencies. Server-authoritative.
#pragma once
#include <cstdint>
#include <vector>
#include <entt/entt.hpp>
#include "Components.h"

namespace wairld {

// --- game-mode components ---
struct Team           { uint8_t id = 0; };            // 0 = FFA/unassigned; 1..K = teams
struct RespawnTimer   { float remaining = 0.f; };     // seconds until respawn (present only while dead)
struct SpawnProtection{ float remaining = 0.f; };     // post-respawn invulnerability window
struct Score          { uint32_t frags = 0, deaths = 0; };
struct SpawnPoint     { Vec3 pos; float yaw = 0.f; uint8_t team = 0; };

} // namespace wairld

namespace wairld::match {

enum class Phase : uint8_t { Warmup = 0, Live = 1, Ended = 2 };

struct MatchState {
    Phase    phase        = Phase::Warmup;
    float    phaseTime    = 0.f;    // seconds elapsed in the current phase
    float    warmupSecs   = 10.f;
    float    roundSecs    = 600.f;  // LIVE time limit (0 = unlimited)
    uint32_t fragLimit    = 50;     // first to N frags -> ENDED (0 = time-only)
    float    respawnDelay = 3.f;
    float    protectSecs  = 2.f;
    uint32_t winnerNetId  = 0;
    int      nextSpawn    = 0;
    std::vector<SpawnPoint> spawns;
};

inline bool IsProtected(entt::registry& reg, entt::entity e) {
    return reg.valid(e) && reg.all_of<SpawnProtection>(e) && reg.get<SpawnProtection>(e).remaining > 0.f;
}

// Server-authoritative kill: shooter scores, victim dies + is queued to respawn. (Caller has already confirmed a
// lethal hit and that the victim is NOT spawn-protected — see the damage guard in the RunServerPred kill hook.)
inline void ApplyKill(entt::registry& reg, entt::entity shooter, entt::entity victim, const MatchState& m) {
    if (reg.valid(shooter) && reg.all_of<Score>(shooter)) reg.get<Score>(shooter).frags++;
    if (!reg.valid(victim)) return;
    if (reg.all_of<Score>(victim))  reg.get<Score>(victim).deaths++;
    if (reg.all_of<Health>(victim)) { auto& h = reg.get<Health>(victim); h.alive = false; h.hp = 0.f; }
    reg.emplace_or_replace<RespawnTimer>(victim, RespawnTimer{ m.respawnDelay });
}

// Advance the match one tick: phase machine (WARMUP->LIVE->ENDED), respawns, spawn-protection countdown, win check.
inline void TickMatch(entt::registry& reg, MatchState& m, float dt) {
    m.phaseTime += dt;
    if (m.phase == Phase::Warmup) {
        if (m.phaseTime >= m.warmupSecs) { m.phase = Phase::Live; m.phaseTime = 0.f; }
    } else if (m.phase == Phase::Live) {
        uint32_t bestFrags = 0, bestNet = 0;
        for (auto e : reg.view<Score, NetId>()) {
            const uint32_t f = reg.get<Score>(e).frags;
            if (f > bestFrags) { bestFrags = f; bestNet = reg.get<NetId>(e).id; }
        }
        if ((m.fragLimit > 0 && bestFrags >= m.fragLimit) || (m.roundSecs > 0.f && m.phaseTime >= m.roundSecs)) {
            m.phase = Phase::Ended; m.winnerNetId = bestNet;
        }
    }

    // Respawns (collect expired first — never mutate a view mid-iteration).
    std::vector<entt::entity> toRespawn;
    for (auto e : reg.view<RespawnTimer>()) {
        auto& rt = reg.get<RespawnTimer>(e);
        rt.remaining -= dt;
        if (rt.remaining <= 0.f) toRespawn.push_back(e);
    }
    for (auto e : toRespawn) {
        Vec3 sp{ 0,0,0 }; float syaw = 0.f;
        if (!m.spawns.empty()) { const auto& s = m.spawns[m.nextSpawn % (int)m.spawns.size()]; sp = s.pos; syaw = s.yaw; ++m.nextSpawn; }
        if (reg.all_of<Position>(e)) reg.get<Position>(e).v = sp;
        if (reg.all_of<Yaw>(e))      reg.get<Yaw>(e).radians = syaw;
        if (reg.all_of<Health>(e))   { auto& h = reg.get<Health>(e); h.alive = true; h.hp = h.maxHp; }
        // Break lag-comp interpolation across the respawn teleport (the teleported flag already exists).
        if (reg.all_of<HitboxHistory>(e)) {
            const float hz = reg.all_of<HitCapsuleShape>(e) ? reg.get<HitCapsuleShape>(e).halfHeight : 90.f;
            HitCapsuleSample smp; smp.center = Vec3{ sp.x, sp.y, sp.z + hz }; smp.teleported = true;
            reg.get<HitboxHistory>(e).Push(smp);
        }
        reg.emplace_or_replace<SpawnProtection>(e, SpawnProtection{ m.protectSecs });
        reg.remove<RespawnTimer>(e);
    }

    // Spawn-protection countdown.
    std::vector<entt::entity> toUnprotect;
    for (auto e : reg.view<SpawnProtection>()) {
        auto& p = reg.get<SpawnProtection>(e);
        p.remaining -= dt;
        if (p.remaining <= 0.f) toUnprotect.push_back(e);
    }
    for (auto e : toUnprotect) reg.remove<SpawnProtection>(e);
}

} // namespace wairld::match
