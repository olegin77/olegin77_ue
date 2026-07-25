// Nav.h — server-side navigation for WairldServer, built on the ADOPTED Recast/Detour library (not hand-rolled).
// github.com/recastnavigation/recastnavigation (ZLib). Server-driven NPCs/crowd navigate authoritatively — the real
// industry-standard navmesh+pathfinding, replacing the UE WorldSpawner nav that crashed under WP streaming.
#pragma once
#include <cstdio>
#include <cstring>
#include <cmath>
#include <vector>
#include "Recast.h"
#include "DetourNavMesh.h"
#include "DetourNavMeshBuilder.h"
#include "DetourNavMeshQuery.h"

namespace wairld::nav {

// Confirms the Recast/Detour library links + its allocators work.
inline bool DetourLinkSmoke() {
    dtNavMesh* m = dtAllocNavMesh(); const bool a = (m != nullptr); dtFreeNavMesh(m);
    dtNavMeshQuery* q = dtAllocNavMeshQuery(); const bool b = (q != nullptr); dtFreeNavMeshQuery(q);
    return a && b;
}

// A ready-to-query navmesh + its query object. Owns the Detour objects.
struct NavWorld {
    dtNavMesh*      mesh  = nullptr;
    dtNavMeshQuery* query = nullptr;
    ~NavWorld() { if (query) dtFreeNavMeshQuery(query); if (mesh) dtFreeNavMesh(mesh); }
};

// Build a navmesh from a triangle soup (verts = xyz*nverts, Recast Y-up; tris = indices*3*ntris) using the standard
// Recast solo-mesh pipeline, then init a Detour navmesh + query. Returns false on any stage failure.
inline bool BuildNavMesh(NavWorld& out, const float* verts, int nverts, const int* tris, int ntris,
                         float cellSize = 30.f, float agentRadius = 40.f, float agentHeight = 200.f) {
    float bmin[3], bmax[3];
    rcCalcBounds(verts, nverts, bmin, bmax);
    // Flat ground has bmin.y==bmax.y -> zero headroom -> the low-height filter would drop every span. Give the
    // heightfield vertical room above the ground so the ground stays walkable.
    bmin[1] -= 10.f; bmax[1] += agentHeight + 100.f;

    rcConfig cfg; std::memset(&cfg, 0, sizeof(cfg));
    cfg.cs = cellSize; cfg.ch = cellSize * 0.5f;
    cfg.walkableSlopeAngle = 45.f;
    cfg.walkableHeight = (int)std::ceil(agentHeight / cfg.ch);
    cfg.walkableClimb  = (int)std::floor(40.f / cfg.ch);
    cfg.walkableRadius = (int)std::ceil(agentRadius / cfg.cs);
    cfg.maxEdgeLen     = (int)(12.f / cfg.cs);
    cfg.maxSimplificationError = 1.3f;
    cfg.minRegionArea    = 8 * 8;
    cfg.mergeRegionArea  = 20 * 20;
    cfg.maxVertsPerPoly  = 6;
    cfg.detailSampleDist = cfg.cs * 6.f;
    cfg.detailSampleMaxError = cfg.ch * 1.f;
    rcVcopy(cfg.bmin, bmin); rcVcopy(cfg.bmax, bmax);
    rcCalcGridSize(cfg.bmin, cfg.bmax, cfg.cs, &cfg.width, &cfg.height);

    rcContext ctx(false);
    #define NAVREQ(cond, name) do { if (!(cond)) { std::printf("[nav]   stage FAIL: %s\n", name); return false; } } while(0)
    rcHeightfield* hf = rcAllocHeightfield();
    NAVREQ(hf && rcCreateHeightfield(&ctx, *hf, cfg.width, cfg.height, cfg.bmin, cfg.bmax, cfg.cs, cfg.ch), "createHeightfield");

    std::vector<unsigned char> areas((size_t)ntris, 0);
    rcMarkWalkableTriangles(&ctx, cfg.walkableSlopeAngle, verts, nverts, tris, ntris, areas.data());
    NAVREQ(rcRasterizeTriangles(&ctx, verts, nverts, tris, areas.data(), ntris, *hf, cfg.walkableClimb), "rasterize");

    rcFilterLowHangingWalkableObstacles(&ctx, cfg.walkableClimb, *hf);
    rcFilterLedgeSpans(&ctx, cfg.walkableHeight, cfg.walkableClimb, *hf);
    rcFilterWalkableLowHeightSpans(&ctx, cfg.walkableHeight, *hf);

    rcCompactHeightfield* chf = rcAllocCompactHeightfield();
    NAVREQ(chf && rcBuildCompactHeightfield(&ctx, cfg.walkableHeight, cfg.walkableClimb, *hf, *chf), "compactHF");
    rcFreeHeightField(hf);
    NAVREQ(rcErodeWalkableArea(&ctx, cfg.walkableRadius, *chf), "erode");
    NAVREQ(rcBuildDistanceField(&ctx, *chf), "distanceField");
    NAVREQ(rcBuildRegions(&ctx, *chf, 0, cfg.minRegionArea, cfg.mergeRegionArea), "regions");

    rcContourSet* cset = rcAllocContourSet();
    NAVREQ(cset && rcBuildContours(&ctx, *chf, cfg.maxSimplificationError, cfg.maxEdgeLen, *cset), "contours");
    std::printf("[nav]   contours nconts=%d\n", cset->nconts);
    rcPolyMesh* pmesh = rcAllocPolyMesh();
    NAVREQ(pmesh && rcBuildPolyMesh(&ctx, *cset, cfg.maxVertsPerPoly, *pmesh), "polyMesh");
    std::printf("[nav]   polymesh npolys=%d nverts=%d\n", pmesh->npolys, pmesh->nverts);
    rcPolyMeshDetail* dmesh = rcAllocPolyMeshDetail();
    NAVREQ(dmesh && rcBuildPolyMeshDetail(&ctx, *pmesh, *chf, cfg.detailSampleDist, cfg.detailSampleMaxError, *dmesh), "polyMeshDetail");
    rcFreeCompactHeightfield(chf); rcFreeContourSet(cset);
    NAVREQ(pmesh->npolys > 0, "polymesh has 0 polys");

    for (int i = 0; i < pmesh->npolys; ++i) if (pmesh->areas[i] == RC_WALKABLE_AREA) { pmesh->areas[i] = 1; pmesh->flags[i] = 1; }

    dtNavMeshCreateParams p; std::memset(&p, 0, sizeof(p));
    p.verts = pmesh->verts; p.vertCount = pmesh->nverts;
    p.polys = pmesh->polys; p.polyAreas = pmesh->areas; p.polyFlags = pmesh->flags; p.polyCount = pmesh->npolys; p.nvp = pmesh->nvp;
    p.detailMeshes = dmesh->meshes; p.detailVerts = dmesh->verts; p.detailVertsCount = dmesh->nverts;
    p.detailTris = dmesh->tris; p.detailTriCount = dmesh->ntris;
    p.walkableHeight = agentHeight; p.walkableRadius = agentRadius; p.walkableClimb = 40.f;
    rcVcopy(p.bmin, pmesh->bmin); rcVcopy(p.bmax, pmesh->bmax);
    p.cs = cfg.cs; p.ch = cfg.ch; p.buildBvTree = true;

    unsigned char* navData = nullptr; int navDataSize = 0;
    NAVREQ(dtCreateNavMeshData(&p, &navData, &navDataSize), "dtCreateNavMeshData");

    out.mesh = dtAllocNavMesh();
    if (!out.mesh || dtStatusFailed(out.mesh->init(navData, navDataSize, DT_TILE_FREE_DATA))) return false;
    out.query = dtAllocNavMeshQuery();
    if (!out.query || dtStatusFailed(out.query->init(out.mesh, 2048))) return false;
    return true;
}

// Find a path start->end. Returns the number of polygons in the path (0 = no path). Fills outPathLen polys.
inline int FindPath(NavWorld& nw, const float* start, const float* end, int& outPolyCount) {
    outPolyCount = 0;
    if (!nw.query) return 0;
    dtQueryFilter filter; filter.setIncludeFlags(0xffff); filter.setExcludeFlags(0);
    const float ext[3] = { 500.f, 500.f, 500.f };
    dtPolyRef startRef = 0, endRef = 0; float sNear[3], eNear[3];
    nw.query->findNearestPoly(start, ext, &filter, &startRef, sNear);
    nw.query->findNearestPoly(end,   ext, &filter, &endRef,   eNear);
    if (!startRef || !endRef) return 0;
    dtPolyRef path[256]; int n = 0;
    nw.query->findPath(startRef, endRef, sNear, eNear, &filter, path, &n, 256);
    outPolyCount = n;
    return n;
}

} // namespace wairld::nav
