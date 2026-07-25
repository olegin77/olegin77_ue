// Race.h — on-foot race game-mode for WairldServer (P-race-1). Sibling of Match.h; reuses the WARMUP->LIVE->ENDED
// phase machine. Grounded in _race_mode_plan.md (Xonotic Race/CTS ordered-checkpoint model + Trackmania corner-cut
// rule: only the player's OWN next checkpoint is active). Server-authoritative: clients only send MSG_INPUT; the
// server validates checkpoint order + radius, so a client cannot skip/cut. No vehicle physics (v1 = on foot).
#pragma once
#include <cstdint>
#include <vector>
#include <entt/entt.hpp>
#include "Components.h"
#include "Match.h"   // reuse wairld::match::Phase

namespace wairld {

struct Checkpoint { int index = 0; Vec3 pos; float radius = 300.f; }; // an ordered gate on the course
struct RaceProgress {
    int   nextCP     = 0;      // the ONLY checkpoint this player may advance through next (order invariant)
    int   lap        = 0;
    float lastCPtime = 0.f;
    bool  started    = false;
    bool  finished   = false;
    float finishTime = 0.f;
    std::vector<float> splits; // time between checkpoints
};

} // namespace wairld

namespace wairld::race {

struct RaceState {
    match::Phase phase      = match::Phase::Warmup;
    float        phaseTime  = 0.f;
    float        warmupSecs = 5.f;
    float        raceSecs   = 300.f;  // time limit (0 = none)
    int          totalLaps  = 3;
    uint32_t     winnerNetId = 0;
    std::vector<Checkpoint> course;   // ordered; course[0] = start/finish line
    std::vector<uint32_t>   finishers;
};

inline bool InRadiusXY(const Vec3& a, const Vec3& b, float r) {
    const float dx = a.x - b.x, dy = a.y - b.y;
    return dx * dx + dy * dy <= r * r;
}

// Advance the race one tick: phase machine + per-racer checkpoint validation. A racer advances IFF they are inside
// the XY radius of THEIR OWN course[nextCP] — any other gate (a later one reached by cutting, or an already-passed
// one) does nothing. nextCP only ever steps +1 (wrap -> lap++). Finish when lap>=totalLaps on the wrap.
inline void TickRace(entt::registry& reg, RaceState& rs, float dt) {
    rs.phaseTime += dt;
    if (rs.phase == match::Phase::Warmup) { if (rs.phaseTime >= rs.warmupSecs) { rs.phase = match::Phase::Live; rs.phaseTime = 0.f; } return; }
    if (rs.phase != match::Phase::Live || rs.course.empty()) return;
    const int N = (int)rs.course.size();

    for (auto e : reg.view<RaceProgress, Position, NetId>()) {
        auto& rp = reg.get<RaceProgress>(e);
        if (rp.finished) continue;
        const Vec3& p = reg.get<Position>(e).v;
        const Checkpoint& cp = rs.course[rp.nextCP % N];
        if (!InRadiusXY(p, cp.pos, cp.radius)) continue;   // not at their next gate -> no progress (order enforced)
        rp.splits.push_back(rs.phaseTime - rp.lastCPtime);
        rp.lastCPtime = rs.phaseTime; rp.started = true;
        if (rp.nextCP == N - 1) {                          // wrapping past the last gate = a completed lap
            rp.nextCP = 0; rp.lap++;
            if (rp.lap >= rs.totalLaps) {
                rp.finished = true; rp.finishTime = rs.phaseTime;
                rs.finishers.push_back(reg.get<NetId>(e).id);
                if (rs.winnerNetId == 0) rs.winnerNetId = reg.get<NetId>(e).id;  // first to finish wins
            }
        } else {
            rp.nextCP++;
        }
    }

    if (rs.winnerNetId != 0 || (rs.raceSecs > 0.f && rs.phaseTime >= rs.raceSecs)) rs.phase = match::Phase::Ended;
}

} // namespace wairld::race
