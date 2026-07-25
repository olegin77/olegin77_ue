// Crowd.h — server-side navigating NPC crowd built on the ADOPTED DetourCrowd (dtCrowd) library — the ready crowd
// simulation (path-following + local avoidance + separation) from recastnavigation. NOT hand-rolled. This is the
// server-authoritative replacement for the UE WorldSpawner crowd that crashed under WP nav streaming.
#pragma once
#include <cstring>
#include "DetourCrowd.h"
#include "DetourNavMesh.h"
#include "DetourNavMeshQuery.h"

namespace wairld::nav {

struct Crowd {
    dtCrowd* crowd = nullptr;
    ~Crowd() { if (crowd) dtFreeCrowd(crowd); }

    bool Init(dtNavMesh* mesh, int maxAgents = 1000, float agentRadius = 40.f) {
        crowd = dtAllocCrowd();
        return crowd && crowd->init(maxAgents, agentRadius, mesh);
    }
    int AddAgent(const float* pos, float radius = 40.f, float height = 200.f, float maxSpeed = 350.f) {
        dtCrowdAgentParams ap; std::memset(&ap, 0, sizeof(ap));
        ap.radius = radius; ap.height = height; ap.maxAcceleration = 800.f; ap.maxSpeed = maxSpeed;
        ap.collisionQueryRange = radius * 12.f; ap.pathOptimizationRange = radius * 30.f;
        ap.updateFlags = DT_CROWD_ANTICIPATE_TURNS | DT_CROWD_OPTIMIZE_VIS | DT_CROWD_OPTIMIZE_TOPO
                       | DT_CROWD_OBSTACLE_AVOIDANCE | DT_CROWD_SEPARATION;
        ap.obstacleAvoidanceType = 3; ap.separationWeight = 2.f;
        return crowd->addAgent(pos, &ap);
    }
    bool SetTarget(int idx, const float* target, dtNavMeshQuery* q) {
        const dtQueryFilter* filter = crowd->getFilter(0);
        const float ext[3] = { 500.f, 500.f, 500.f };
        dtPolyRef ref = 0; float nearest[3];
        q->findNearestPoly(target, ext, filter, &ref, nearest);
        if (!ref) return false;
        return crowd->requestMoveTarget(idx, ref, nearest);
    }
    void Update(float dt) { crowd->update(dt, nullptr); }
    const dtCrowdAgent* GetAgent(int idx) const { return crowd->getAgent(idx); }
    int AgentCount() const { return crowd->getAgentCount(); }
};

} // namespace wairld::nav
