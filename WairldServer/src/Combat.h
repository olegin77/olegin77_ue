// Combat.h — server-authoritative hit registration for WairldServer (P-combat-1: hitscan vs CURRENT positions).
// Grounded in the combat blueprint (_combat_layer_blueprint.md): Valve lag-comp (rewind added in P-combat-2),
// Overwatch favor-the-shooter, danieljimenezmorales hit-registration. This file is the trace + damage math;
// P-combat-2 adds HitboxHistory + SampleAt (rewind). All damage is server-only — never trust the client.
#pragma once
#include <cstdint>
#include <cmath>
#include <unordered_map>
#include <vector>
#include <entt/entt.hpp>
#include "Components.h"
#include "AOIGrid.h"

namespace wairld::combat {

constexpr float LEEWAY   = 1.15f;   // client-side hit leeway on the capsule radius (ref: vorixo)
constexpr float MAX_RANGE = 100000.f; // cm — hitscan max range (1 km)

// hitKind wire values
enum HitKind : uint8_t { HK_MISS = 0, HK_BODY = 1, HK_HEAD = 2, HK_KILL = 3 };

// Weapon -> {base damage, headshot mult, max range cm, projectile?, projectile speed cm/s}. Server-authoritative.
struct WeaponDef { float damage; float headMult; float range; bool projectile; float projSpeed; };
inline WeaponDef GetWeapon(uint16_t w) {
    static const WeaponDef kTable[] = {
        {  25.f, 2.0f, 100000.f, false,     0.f }, // 0 rifle    (hitscan)
        {  50.f, 1.5f,  40000.f, false,     0.f }, // 1 shotgun  (hitscan, short)
        { 100.f, 1.0f, 150000.f, false,     0.f }, // 2 sniper   (hitscan)
        { 100.f, 1.0f, 150000.f, true,   6000.f }, // 3 rocket   (projectile, travel time)
    };
    const int n = (int)(sizeof(kTable) / sizeof(kTable[0]));
    return kTable[(w < (uint16_t)n) ? w : 0];
}

// ---- vector helpers ----
inline Vec3 Sub(const Vec3& a, const Vec3& b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
inline Vec3 Add(const Vec3& a, const Vec3& b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
inline Vec3 Mul(const Vec3& a, float s)       { return { a.x * s, a.y * s, a.z * s }; }
inline float Dot(const Vec3& a, const Vec3& b){ return a.x * b.x + a.y * b.y + a.z * b.z; }
inline float Len(const Vec3& a)               { return std::sqrt(Dot(a, a)); }
inline Vec3 Norm(const Vec3& a) { float l = Len(a); return l > 1e-6f ? Mul(a, 1.f / l) : Vec3{ 0,0,0 }; }
inline float Clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// Closest squared distance between segment [p1,q1] and segment [p2,q2]; outputs params s,t and points c1,c2.
// (Ericson, Real-Time Collision Detection.)
inline float ClosestPtSegSeg(const Vec3& p1, const Vec3& q1, const Vec3& p2, const Vec3& q2,
                             float& s, float& t, Vec3& c1, Vec3& c2) {
    Vec3 d1 = Sub(q1, p1), d2 = Sub(q2, p2), r = Sub(p1, p2);
    float a = Dot(d1, d1), e = Dot(d2, d2), f = Dot(d2, r);
    const float EPS = 1e-8f;
    if (a <= EPS && e <= EPS) { s = t = 0.f; c1 = p1; c2 = p2; Vec3 dc = Sub(c1, c2); return Dot(dc, dc); }
    if (a <= EPS) { s = 0.f; t = Clampf(f / e, 0.f, 1.f); }
    else {
        float c = Dot(d1, r);
        if (e <= EPS) { t = 0.f; s = Clampf(-c / a, 0.f, 1.f); }
        else {
            float b = Dot(d1, d2), denom = a * e - b * b;
            s = denom > EPS ? Clampf((b * f - c * e) / denom, 0.f, 1.f) : 0.f;
            t = (b * s + f) / e;
            if (t < 0.f)      { t = 0.f; s = Clampf(-c / a, 0.f, 1.f); }
            else if (t > 1.f) { t = 1.f; s = Clampf((b - c) / a, 0.f, 1.f); }
        }
    }
    c1 = Add(p1, Mul(d1, s));
    c2 = Add(p2, Mul(d2, t));
    Vec3 dc = Sub(c1, c2);
    return Dot(dc, dc);
}

// Ray (origin, unit dir, up to range) vs a vertical capsule (center, radius, halfHeight).
// Returns true on hit; outputs distance along the ray and whether it struck the top (head) band.
inline bool RayCapsule(const Vec3& origin, const Vec3& dir, float range,
                       const Vec3& center, float radius, float halfHeight,
                       float& outDist, bool& outHead) {
    const Vec3 rayEnd = Add(origin, Mul(dir, range));
    const Vec3 capA = { center.x, center.y, center.z - halfHeight }; // spine bottom
    const Vec3 capB = { center.x, center.y, center.z + halfHeight }; // spine top
    float s, t; Vec3 c1, c2;
    const float d2 = ClosestPtSegSeg(origin, rayEnd, capA, capB, s, t, c1, c2);
    const float rad = radius * LEEWAY;
    if (d2 > rad * rad) return false;
    outDist = s * range;                          // distance along the ray to closest approach
    outHead = (c2.z >= center.z + halfHeight * 0.45f); // top ~1/3 of the capsule = headshot band
    return true;
}

// Resolve a hitscan shot against the CURRENT positions of AOI candidates (P-combat-1, no rewind).
struct FireResult { uint32_t targetNetId = 0; Vec3 impact{}; uint8_t kind = HK_MISS; float dist = 0.f; float damage = 0.f; };

inline FireResult ResolveFireCurrent(entt::registry& reg, const AOIGrid& aoi,
                                     const std::unordered_map<uint32_t, entt::entity>& idToEnt,
                                     uint32_t shooterNetId, const Vec3& origin, const Vec3& dir, uint16_t weapon) {
    FireResult best; best.dist = 1e30f;
    const WeaponDef wd = GetWeapon(weapon);
    const Vec3 nd = Norm(dir);

    // Candidate set = the shooter's nine-grid AOI cell only — bounds cost to <=~150 entities, not O(world).
    std::vector<uint32_t> cand;
    aoi.QueryNineGrid(origin.x, origin.y, cand);

    bool found = false;
    for (uint32_t nid : cand) {
        if (nid == shooterNetId) continue;
        auto it = idToEnt.find(nid);
        if (it == idToEnt.end()) continue;
        entt::entity e = it->second;
        if (!reg.all_of<Position, Health, HitCapsuleShape>(e)) continue;
        const Health& h = reg.get<Health>(e);
        if (!h.alive) continue;
        const Position& p = reg.get<Position>(e);
        const HitCapsuleShape& shp = reg.get<HitCapsuleShape>(e);
        const Vec3 c = { p.v.x, p.v.y, p.v.z + shp.halfHeight }; // capsule center (Position is feet)

        float dist; bool head;
        if (RayCapsule(origin, nd, wd.range, c, shp.radius, shp.halfHeight, dist, head) && dist < best.dist) {
            found = true;
            best.targetNetId = nid;
            best.dist   = dist;
            best.impact = Add(origin, Mul(nd, dist));
            best.kind   = head ? HK_HEAD : HK_BODY;
            best.damage = wd.damage * (head ? wd.headMult : 1.f);
        }
    }
    if (!found) { best = FireResult{}; }
    return best;
}

// ---- P-combat-2: server-side rewind (lag compensation) ----
constexpr float TICK_MS          = 1000.f / 30.f;  // 33.33
constexpr float MAX_REWIND_MS    = 250.f;          // Overwatch/BF4 cap (favor-the-shooter, anti-abuse)
constexpr float CLIENT_INTERP_MS = 100.f;          // Source cl_interp default

// Sample an entity's capsule center at server time `t` by LERPing the two bracketing history samples (vorixo).
// Returns false if `t` is older than the buffer covers. A teleport on the newer sample breaks interpolation
// across it (clamp to the nearer sample) so a warp never smears the hitbox across the map.
inline bool SampleAt(const HitboxHistory& h, float t, Vec3& outCenter) {
    if (h.count == 0) return false;
    const HitCapsuleSample& newest = h.At(0);
    if (t >= newest.time) { outCenter = newest.center; return true; }      // newest/future -> clamp
    const HitCapsuleSample& oldest = h.At(h.count - 1);
    if (t < oldest.time) return false;                                     // older than history -> not rewindable
    for (int i = 0; i < h.count - 1; ++i) {
        const HitCapsuleSample& nw = h.At(i);      // more recent
        const HitCapsuleSample& od = h.At(i + 1);  // older
        if (t <= nw.time && t >= od.time) {
            if (nw.teleported) { outCenter = (t - od.time <= nw.time - t) ? od.center : nw.center; return true; }
            const float span = nw.time - od.time;
            const float a = span > 1e-6f ? (t - od.time) / span : 0.f;
            outCenter = Add(Mul(od.center, 1.f - a), Mul(nw.center, a));    // LERP between the bracket
            return true;
        }
    }
    outCenter = oldest.center; return true;
}

// Rewind the AOI candidates to (serverTime − rewindMs) and trace. rewindMs = clamp(rtt/2 + interp, 0, MAX).
inline FireResult ResolveFireRewound(entt::registry& reg, const AOIGrid& aoi,
                                     const std::unordered_map<uint32_t, entt::entity>& idToEnt,
                                     uint32_t shooterNetId, const Vec3& origin, const Vec3& dir, uint16_t weapon,
                                     float serverTime, float shooterRttMs) {
    FireResult best; best.dist = 1e30f;
    const WeaponDef wd = GetWeapon(weapon);
    const Vec3 nd = Norm(dir);
    const float rewindMs   = Clampf(shooterRttMs * 0.5f + CLIENT_INTERP_MS, 0.f, MAX_REWIND_MS);
    const float targetTime = serverTime - rewindMs / 1000.f;

    std::vector<uint32_t> cand;
    aoi.QueryNineGrid(origin.x, origin.y, cand);
    bool found = false;
    for (uint32_t nid : cand) {
        if (nid == shooterNetId) continue;
        auto it = idToEnt.find(nid);
        if (it == idToEnt.end()) continue;
        entt::entity e = it->second;
        if (!reg.all_of<Health, HitCapsuleShape, HitboxHistory>(e)) continue;
        if (!reg.get<Health>(e).alive) continue;
        const HitCapsuleShape& shp = reg.get<HitCapsuleShape>(e);
        Vec3 c;
        if (!SampleAt(reg.get<HitboxHistory>(e), targetTime, c)) continue;  // can't rewind this entity that far
        float dist; bool head;
        if (RayCapsule(origin, nd, wd.range, c, shp.radius, shp.halfHeight, dist, head) && dist < best.dist) {
            found = true;
            best.targetNetId = nid; best.dist = dist; best.impact = Add(origin, Mul(nd, dist));
            best.kind = head ? HK_HEAD : HK_BODY; best.damage = wd.damage * (head ? wd.headMult : 1.f);
        }
    }
    if (!found) best = FireResult{};
    return best;
}

// ---- P-combat-3: server-simulated projectiles (travel time + continuous sweep, no tunneling) ----
inline entt::entity SpawnProjectile(entt::registry& reg, uint32_t owner, const Vec3& origin,
                                    const Vec3& dir, uint16_t weapon, float speed) {
    entt::entity e = reg.create();
    reg.emplace<Position>(e, Position{ origin });
    Projectile pr; pr.owner = owner; pr.weapon = weapon; pr.vel = Mul(Norm(dir), speed); pr.prevPos = origin;
    reg.emplace<Projectile>(e, pr);
    return e;
}

struct ProjHit { uint32_t owner = 0, target = 0; float damage = 0.f; bool head = false; Vec3 impact{}; };

// Advance every projectile one tick: integrate, sweep the [prevPos -> pos] segment vs AOI target capsules (continuous
// so a fast projectile can't tunnel through a thin target), apply damage on the nearest hit, expire on hit/life.
inline void StepProjectiles(entt::registry& reg, const AOIGrid& aoi,
                            const std::unordered_map<uint32_t, entt::entity>& idToEnt,
                            float dt, std::vector<ProjHit>& outHits) {
    std::vector<entt::entity> toKill;
    for (entt::entity pe : reg.view<Projectile, Position>()) {
        auto& pr = reg.get<Projectile>(pe);
        auto& pp = reg.get<Position>(pe);
        pr.prevPos = pp.v;
        pp.v.x += pr.vel.x * dt; pp.v.y += pr.vel.y * dt; pp.v.z += pr.vel.z * dt;
        pr.life -= dt;

        const Vec3 seg = Sub(pp.v, pr.prevPos);
        const float segLen = Len(seg);
        const Vec3 dir = segLen > 1e-6f ? Mul(seg, 1.f / segLen) : Vec3{ 1,0,0 };
        const WeaponDef wd = GetWeapon(pr.weapon);

        std::vector<uint32_t> cand; aoi.QueryNineGrid(pp.v.x, pp.v.y, cand);
        float bestDist = 1e30f; uint32_t bestTgt = 0; bool bestHead = false; Vec3 bestImp{};
        for (uint32_t nid : cand) {
            if (nid == pr.owner) continue;
            auto it = idToEnt.find(nid); if (it == idToEnt.end()) continue;
            entt::entity te = it->second;
            if (!reg.all_of<Position, Health, HitCapsuleShape>(te)) continue;
            if (!reg.get<Health>(te).alive) continue;
            const Position& tp = reg.get<Position>(te);
            const HitCapsuleShape& shp = reg.get<HitCapsuleShape>(te);
            const Vec3 c = { tp.v.x, tp.v.y, tp.v.z + shp.halfHeight };
            float dist; bool head;
            if (RayCapsule(pr.prevPos, dir, segLen, c, shp.radius, shp.halfHeight, dist, head) && dist < bestDist) {
                bestDist = dist; bestTgt = nid; bestHead = head; bestImp = Add(pr.prevPos, Mul(dir, dist));
            }
        }
        if (bestTgt) {
            outHits.push_back({ pr.owner, bestTgt, wd.damage * (bestHead ? wd.headMult : 1.f), bestHead, bestImp });
            pr.alive = false;
        }
        if (pr.life <= 0.f || !pr.alive) toKill.push_back(pe);
    }
    for (entt::entity e : toKill) reg.destroy(e);
}

} // namespace wairld::combat
