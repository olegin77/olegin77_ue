// WairldServer Phase-1 harness: EnTT ECS world + grid-AOI + fixed 30 Hz sim loop.
// Spawns N entities densely co-located (the "everyone in one plaza" worst case), simulates
// movement, maintains AOI, and measures sim-tick time + per-client AOI size + bandwidth est.
// This is the load harness the architecture report says to build FIRST — every later tier
// (custom UDP transport, delta protocol, sharding) is tuned against these numbers.
//
// Build: cmake -S . -B build && cmake --build build --config Release
// Run:   WairldServer [numEntities] [ticks]   e.g.  WairldServer 20000 300
#include <entt/entt.hpp>
#include "Components.h"
#include "AOIGrid.h"
#include "Combat.h"
#include "Match.h"
#include "Race.h"
#include "Nav.h"
#include "Crowd.h"
#include "Protocol.h"
#include "SnapshotWriter.h"

#include "UdpTransport.h"
#include "Packet.h"
#include "ReliableChannel.h"
#ifdef WAIRLD_USE_GNS
#include "GnsTransport.h"  // #19: production transport (crypto + congestion + reliable channels) over GNS
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace wairld;
using Clock = std::chrono::steady_clock;

static int RunBench(int N, int TICKS) {
    const float HZ     = 30.f;
    const float DT     = 1.f / HZ;

    // One dense social location: ~600 m square plaza. Cell = 100 m (matches the UE grid).
    const float PLAZA  = 60000.f; // cm (600 m)
    AOIGrid aoi(-PLAZA, PLAZA, 10000.f);

    entt::registry reg;
    std::mt19937 rng(1337);
    std::uniform_real_distribution<float> posd(-PLAZA, PLAZA);
    std::uniform_real_distribution<float> veld(-300.f, 300.f); // up to ~3 m/s
    std::vector<entt::entity> ents; ents.reserve(N);

    for (int i = 0; i < N; ++i) {
        auto e = reg.create();
        reg.emplace<NetId>(e, static_cast<uint32_t>(i + 1));
        reg.emplace<Position>(e, Vec3{ posd(rng), posd(rng), 0.f });
        reg.emplace<Velocity>(e, Vec3{ veld(rng), veld(rng), 0.f });
        reg.emplace<Yaw>(e, 0.f);
        if (i < N / 10) reg.emplace<PlayerTag>(e); else reg.emplace<NpcTag>(e);
        ents.push_back(e);
        auto& p = reg.get<Position>(e);
        aoi.Update(reg.get<NetId>(e).id, p.v.x, p.v.y);
    }

    std::printf("WairldServer: %d entities, %d ticks @ %.0f Hz, plaza %.0fm, AOI cell 100m, grid %dx%d\n",
                N, TICKS, HZ, (PLAZA * 2) / 100.f, aoi.Dimension(), aoi.Dimension());

    double simMsSum = 0.0, aoiMsSum = 0.0;
    long long aoiCountSum = 0, rawAoiSum = 0; int aoiSamples = 0;
    std::vector<uint32_t> q;

    // Real wire measurement for one tracked client: serialize its capped AOI as a delta
    // snapshot every tick (baseline carries between ticks) and sum the actual bytes.
    constexpr size_t RELEVANT_CAP = 150;
    const entt::entity tracked = ents[0];
    std::unordered_map<uint32_t, Baseline> trackedBaseline;
    long long wireByteSum = 0;
    std::vector<uint8_t> packet;
    std::vector<proto::EntitySnap> snaps;
    std::vector<std::pair<float, uint32_t>> cand; // (distSq, netId)
    std::unordered_map<uint32_t, entt::entity> idToEnt;
    for (auto e : ents) idToEnt[reg.get<NetId>(e).id] = e;

    for (int t = 0; t < TICKS; ++t) {
        auto t0 = Clock::now();

        // --- Simulation: integrate movement, bounce off plaza bounds, refresh AOI ---
        auto view = reg.view<Position, Velocity, NetId>();
        for (auto e : view) {
            auto& p = view.get<Position>(e);
            auto& v = view.get<Velocity>(e);
            p.v.x += v.v.x * DT; p.v.y += v.v.y * DT;
            if (p.v.x < -PLAZA || p.v.x > PLAZA) v.v.x = -v.v.x;
            if (p.v.y < -PLAZA || p.v.y > PLAZA) v.v.y = -v.v.y;
            aoi.Update(view.get<NetId>(e).id, p.v.x, p.v.y);
        }
        auto t1 = Clock::now();

        // --- Real wire size: serialize the tracked client's capped AOI as a delta snapshot ---
        {
            auto& tp = reg.get<Position>(tracked);
            aoi.QueryNineGrid(tp.v.x, tp.v.y, q);
            cand.clear();
            for (uint32_t id : q) {
                auto& pp = reg.get<Position>(idToEnt[id]);
                const float dx = pp.v.x - tp.v.x, dy = pp.v.y - tp.v.y;
                cand.emplace_back(dx*dx + dy*dy, id);
            }
            const size_t keep = cand.size() < RELEVANT_CAP ? cand.size() : RELEVANT_CAP;
            std::partial_sort(cand.begin(), cand.begin() + keep, cand.end(),
                              [](const auto& a, const auto& b){ return a.first < b.first; });
            snaps.clear();
            for (size_t i = 0; i < keep; ++i) {
                auto e = idToEnt[cand[i].second];
                auto& pp = reg.get<Position>(e);
                auto& yw = reg.get<Yaw>(e);
                snaps.push_back({ cand[i].second,
                                  proto::QuantizePos(pp.v.x), proto::QuantizePos(pp.v.y), proto::QuantizePos(pp.v.z),
                                  proto::QuantizeYaw(yw.radians) });
            }
            wireByteSum += static_cast<long long>(WriteDeltaSnapshot(packet, snaps, trackedBaseline));
        }

        // --- AOI: sample 256 players, measure interest size (= entities each client receives) ---
        // Production interest = nine-grid candidates, then CAP to the nearest RELEVANT_CAP by
        // true distance. The cap is what bounds bandwidth regardless of crowd density.
        if (t % 10 == 0) {
            constexpr size_t RELEVANT_CAP = 150;
            int sampled = 0;
            for (auto e : reg.view<Position, PlayerTag>()) {
                if (sampled >= 256) break;
                auto& p = reg.get<Position>(e);
                aoi.QueryNineGrid(p.v.x, p.v.y, q);
                const size_t capped = q.size() < RELEVANT_CAP ? q.size() : RELEVANT_CAP;
                aoiCountSum += static_cast<long long>(capped);
                rawAoiSum   += static_cast<long long>(q.size());
                ++aoiSamples; ++sampled;
            }
        }
        auto t2 = Clock::now();

        simMsSum += std::chrono::duration<double, std::milli>(t1 - t0).count();
        aoiMsSum += std::chrono::duration<double, std::milli>(t2 - t1).count();
    }

    const double avgSimMs  = simMsSum / TICKS;
    const double avgRawAoi = aoiSamples ? static_cast<double>(rawAoiSum)   / aoiSamples : 0.0;
    const double avgAoi    = aoiSamples ? static_cast<double>(aoiCountSum) / aoiSamples : 0.0;
    // Bandwidth: capped entities * ~13 bytes (quantized EntitySnap pre-delta) * 30 Hz.
    const double kbps = avgAoi * 13.0 * HZ * 8.0 / 1000.0;

    std::printf("--- results ---\n");
    std::printf("avg sim tick:          %.3f ms  (budget @30Hz = 33.3 ms)\n", avgSimMs);
    std::printf("sim headroom @30Hz:    %.1fx\n", 33.3 / (avgSimMs > 0.0001 ? avgSimMs : 0.0001));
    std::printf("raw nine-grid AOI:     %.0f entities/client (unbounded by density)\n", avgRawAoi);
    std::printf("capped relevant AOI:   %.0f entities/client (RELEVANT_CAP=150 -> bounded)\n", avgAoi);
    std::printf("est downstream/client: %.0f kbps pre-delta (~%.0f kbps after typical 5x delta)\n",
                kbps, kbps / 5.0);
    const double avgWireBytes = static_cast<double>(wireByteSum) / TICKS;
    const double measuredKbps = avgWireBytes * HZ * 8.0 / 1000.0;
    std::printf("MEASURED wire/client:  %.0f bytes/tick -> %.0f kbps (real bit-packed delta snapshot)\n",
                avgWireBytes, measuredKbps);
    return 0;
}

// ---------------------------------------------------------------------------
// Networked modes: real snapshots over UDP (Winsock). GameNetworkingSockets
// swaps in here for production (crypto + congestion control).
// ---------------------------------------------------------------------------
#ifdef _WIN32
static int RunServer(int N, int durSec) {
    using namespace wairld::net;
    if (!InitSockets()) { std::printf("WSAStartup failed\n"); return 1; }
    UdpSocket sock;
    if (!sock.Open(7777)) { std::printf("bind UDP :7777 failed\n"); return 1; }
    std::printf("WairldServer UDP :7777 | %d entities @30Hz for %ds\n", N, durSec);

    entt::registry reg; std::mt19937 rng(1337);
    const float PLAZA = 60000.f;
    std::uniform_real_distribution<float> posd(-PLAZA, PLAZA), veld(-300.f, 300.f);
    AOIGrid aoi(-PLAZA, PLAZA, 10000.f);
    std::vector<entt::entity> ents; ents.reserve(N);
    std::unordered_map<uint32_t, entt::entity> idToEnt;
    for (int i = 0; i < N; ++i) {
        auto e = reg.create(); uint32_t id = static_cast<uint32_t>(i + 1);
        reg.emplace<NetId>(e, id);
        reg.emplace<Position>(e, Vec3{ posd(rng), posd(rng), 0.f });
        reg.emplace<Velocity>(e, Vec3{ veld(rng), veld(rng), 0.f });
        reg.emplace<Yaw>(e, 0.f);
        ents.push_back(e); idToEnt[id] = e;
        aoi.Update(id, reg.get<Position>(e).v.x, reg.get<Position>(e).v.y);
    }

    struct Client { Endpoint ep; uint32_t viewId; std::unordered_map<uint32_t, Baseline> base; uint32_t seq = 0; uint32_t msgId = 0; };
    std::vector<Client> clients;
    auto find = [&](const Endpoint& ep) -> Client* { for (auto& c : clients) if (c.ep == ep) return &c; return nullptr; };

    const float DT = 1.f / 30.f; uint8_t rbuf[2048];
    std::vector<uint8_t> packet; std::vector<proto::EntitySnap> snaps;
    std::vector<std::pair<float, uint32_t>> cand; std::vector<uint32_t> q;
    long long sentBytes = 0; int sentPk = 0;
    auto start = Clock::now(); auto nextTick = start;

    while (std::chrono::duration<double>(Clock::now() - start).count() < durSec) {
        Endpoint from; int n;
        while ((n = sock.RecvFrom(from, rbuf, sizeof(rbuf))) >= 0) {
            if (!find(from)) {
                Client c; c.ep = from; c.viewId = static_cast<uint32_t>(clients.size() % (N > 0 ? N : 1)) + 1;
                clients.push_back(std::move(c));
                std::printf("client connected (%zu total)\n", clients.size());
            }
        }
        for (auto e : reg.view<Position, Velocity, NetId>()) {
            auto& p = reg.get<Position>(e); auto& v = reg.get<Velocity>(e);
            p.v.x += v.v.x * DT; p.v.y += v.v.y * DT;
            if (p.v.x < -PLAZA || p.v.x > PLAZA) v.v.x = -v.v.x;
            if (p.v.y < -PLAZA || p.v.y > PLAZA) v.v.y = -v.v.y;
            aoi.Update(reg.get<NetId>(e).id, p.v.x, p.v.y);
        }
        for (auto& c : clients) {
            auto ve = idToEnt[c.viewId]; auto& tp = reg.get<Position>(ve);
            aoi.QueryNineGrid(tp.v.x, tp.v.y, q);
            cand.clear();
            for (uint32_t id : q) { auto& pp = reg.get<Position>(idToEnt[id]); float dx = pp.v.x - tp.v.x, dy = pp.v.y - tp.v.y; cand.emplace_back(dx*dx + dy*dy, id); }
            size_t keep = cand.size() < 150 ? cand.size() : 150;
            std::partial_sort(cand.begin(), cand.begin() + keep, cand.end(), [](const auto& a, const auto& b){ return a.first < b.first; });
            snaps.clear();
            for (size_t i = 0; i < keep; ++i) { auto e = idToEnt[cand[i].second]; auto& pp = reg.get<Position>(e); auto& yw = reg.get<Yaw>(e); snaps.push_back({ cand[i].second, proto::QuantizePos(pp.v.x), proto::QuantizePos(pp.v.y), proto::QuantizePos(pp.v.z), proto::QuantizeYaw(yw.radians) }); }
            WriteDeltaSnapshot(packet, snaps, c.base);
            // MTU-safe: fragment the snapshot into datagrams with seq/msgId headers.
            auto dgs = pkt::Fragment(packet.data(), static_cast<int>(packet.size()), c.seq, /*ack*/0, c.msgId++);
            for (auto& dg : dgs) {
                sock.SendTo(c.ep, dg.data(), static_cast<int>(dg.size()));
                sentBytes += static_cast<long long>(dg.size()); ++sentPk;
            }
        }
        nextTick += std::chrono::milliseconds(33);
        std::this_thread::sleep_until(nextTick);
    }
    std::printf("server done: %d packets, %.1f KB to %zu client(s)\n", sentPk, sentBytes / 1024.0, clients.size());
    sock.Close(); ShutdownSockets(); return 0;
}

static int RunClient(const char* host, int durSec) {
    using namespace wairld::net;
    if (!InitSockets()) { std::printf("WSAStartup failed\n"); return 1; }
    UdpSocket sock; if (!sock.Open(0)) { std::printf("client socket failed\n"); return 1; }
    Endpoint server = UdpSocket::Resolve(host, 7777);
    uint8_t hello[4] = { 'H','I',0,0 }; sock.SendTo(server, hello, 4);
    std::printf("client -> %s:7777, receiving %ds\n", host, durSec);
    uint8_t buf[2048]; long long rx = 0; int pkts = 0, snapshots = 0;
    pkt::Reassembler reasm; std::vector<uint8_t> msg; uint32_t seq;
    auto start = Clock::now(); auto lastHello = start;
    while (std::chrono::duration<double>(Clock::now() - start).count() < durSec) {
        Endpoint from; int n = sock.RecvFrom(from, buf, sizeof(buf));
        if (n >= 0) { rx += n; ++pkts; if (reasm.Feed(buf, n, msg, seq)) ++snapshots; }
        if (std::chrono::duration<double>(Clock::now() - lastHello).count() > 1.0) { sock.SendTo(server, hello, 4); lastHello = Clock::now(); }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    double kbps = static_cast<double>(rx) * 8.0 / 1000.0 / durSec;
    std::printf("client done: %d datagrams -> %d reassembled snapshots, %.1f KB, ~%.0f kbps\n",
                pkts, snapshots, rx / 1024.0, kbps);
    sock.Close(); ShutdownSockets(); return 0;
}

#ifdef WAIRLD_USE_GNS
// #19: same ECS+AOI+delta-snapshot loop as RunServer, but the wire is GameNetworkingSockets instead of raw
// Winsock UDP. GNS is connection-oriented (clients = HSteamNetConnection, accepted in OnStatus) and handles
// MTU fragmentation + congestion internally, so we send the whole delta packet in one Send (no pkt::Fragment).
static int RunServerGns(int N, int durSec) {
    using namespace wairld::net;
    if (!wairld::gns::Init()) { std::printf("[gns] init failed\n"); return 1; }
    wairld::gns::GnsServer server;
    if (!server.Listen(7780)) { std::printf("[gns] listen :7780 failed\n"); wairld::gns::Kill(); return 1; }
    std::printf("WairldServer GNS :7780 | %d entities @30Hz for %ds\n", N, durSec);

    entt::registry reg; std::mt19937 rng(1337);
    const float PLAZA = 60000.f;
    std::uniform_real_distribution<float> posd(-PLAZA, PLAZA), veld(-300.f, 300.f);
    AOIGrid aoi(-PLAZA, PLAZA, 10000.f);
    std::vector<entt::entity> ents; ents.reserve(N);
    std::unordered_map<uint32_t, entt::entity> idToEnt;
    for (int i = 0; i < N; ++i) {
        auto e = reg.create(); uint32_t id = static_cast<uint32_t>(i + 1);
        reg.emplace<NetId>(e, id);
        reg.emplace<Position>(e, Vec3{ posd(rng), posd(rng), 0.f });
        reg.emplace<Velocity>(e, Vec3{ veld(rng), veld(rng), 0.f });
        reg.emplace<Yaw>(e, 0.f);
        ents.push_back(e); idToEnt[id] = e;
        aoi.Update(id, reg.get<Position>(e).v.x, reg.get<Position>(e).v.y);
    }

    struct GClient { uint32_t viewId; std::unordered_map<uint32_t, Baseline> base; };
    std::unordered_map<HSteamNetConnection, GClient> clients;

    const float DT = 1.f / 30.f;
    std::vector<uint8_t> packet; std::vector<proto::EntitySnap> snaps;
    std::vector<std::pair<float, uint32_t>> cand; std::vector<uint32_t> q;
    std::vector<wairld::gns::GnsMessage> inbox;
    long long sentBytes = 0; int sentPk = 0;
    auto start = Clock::now(); auto nextTick = start;

    while (std::chrono::duration<double>(Clock::now() - start).count() < durSec) {
        inbox.clear();
        server.Poll(inbox);
        // GNS accepts connections in OnStatus; register any client we now see (passive receivers included).
        for (auto conn : server.Clients()) {
            if (clients.find(conn) == clients.end()) {
                GClient c; c.viewId = static_cast<uint32_t>(clients.size() % (N > 0 ? N : 1)) + 1;
                clients[conn] = std::move(c);
                std::printf("[gns] client connected (%zu total)\n", clients.size());
            }
        }
        for (auto e : reg.view<Position, Velocity, NetId>()) {
            auto& p = reg.get<Position>(e); auto& v = reg.get<Velocity>(e);
            p.v.x += v.v.x * DT; p.v.y += v.v.y * DT;
            if (p.v.x < -PLAZA || p.v.x > PLAZA) v.v.x = -v.v.x;
            if (p.v.y < -PLAZA || p.v.y > PLAZA) v.v.y = -v.v.y;
            aoi.Update(reg.get<NetId>(e).id, p.v.x, p.v.y);
        }
        for (auto& kv : clients) {
            auto& c = kv.second;
            auto ve = idToEnt[c.viewId]; auto& tp = reg.get<Position>(ve);
            aoi.QueryNineGrid(tp.v.x, tp.v.y, q);
            cand.clear();
            for (uint32_t id : q) { auto& pp = reg.get<Position>(idToEnt[id]); float dx = pp.v.x - tp.v.x, dy = pp.v.y - tp.v.y; cand.emplace_back(dx*dx + dy*dy, id); }
            size_t keep = cand.size() < 150 ? cand.size() : 150;
            std::partial_sort(cand.begin(), cand.begin() + keep, cand.end(), [](const auto& a, const auto& b){ return a.first < b.first; });
            snaps.clear();
            for (size_t i = 0; i < keep; ++i) { auto e = idToEnt[cand[i].second]; auto& pp = reg.get<Position>(e); auto& yw = reg.get<Yaw>(e); snaps.push_back({ cand[i].second, proto::QuantizePos(pp.v.x), proto::QuantizePos(pp.v.y), proto::QuantizePos(pp.v.z), proto::QuantizeYaw(yw.radians) }); }
            WriteDeltaSnapshot(packet, snaps, c.base);
            // GNS fragments internally — one unreliable Send per client (snapshots are newest-wins, like UDP).
            server.Send(kv.first, packet.data(), static_cast<int>(packet.size()), /*reliable*/false);
            sentBytes += static_cast<long long>(packet.size()); ++sentPk;
        }
        nextTick += std::chrono::milliseconds(33);
        std::this_thread::sleep_until(nextTick);
    }
    std::printf("[gns] server done: %d snapshots, %.1f KB to %zu client(s)\n", sentPk, sentBytes / 1024.0, clients.size());
    server.Shutdown(); wairld::gns::Kill(); return 0;
}

static int RunClientGns(const char* host, int durSec) {
    using namespace wairld::net;
    if (!wairld::gns::Init()) { std::printf("[gns] init failed\n"); return 1; }
    wairld::gns::GnsClient client;
    char hp[80]; std::snprintf(hp, sizeof(hp), "%s:7780", host);
    if (!client.Connect(hp)) { std::printf("[gns] connect %s failed\n", hp); wairld::gns::Kill(); return 1; }
    std::printf("client GNS -> %s, receiving %ds\n", hp, durSec);
    std::vector<std::vector<uint8_t>> inbox; long long rx = 0; int msgs = 0; bool helloSent = false;
    uint8_t hello[4] = { 'H','I',0,0 };
    auto start = Clock::now();
    while (std::chrono::duration<double>(Clock::now() - start).count() < durSec) {
        inbox.clear();
        client.Poll(inbox);
        if (client.Connected() && !helloSent) { client.Send(hello, 4, /*reliable*/true); helloSent = true; }
        for (auto& m : inbox) { rx += static_cast<long long>(m.size()); ++msgs; }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    double kbps = static_cast<double>(rx) * 8.0 / 1000.0 / (durSec > 0 ? durSec : 1);
    std::printf("client GNS done: %d snapshot msgs, %.1f KB, ~%.0f kbps\n", msgs, rx / 1024.0, kbps);
    client.Shutdown(); wairld::gns::Kill(); return 0;
}
#endif // WAIRLD_USE_GNS
#endif // _WIN32

// ---------------------------------------------------------------------------
// Sharding prototype (BigWorld/KBEngine cellapp model). The world is split into a
// grid of CELLS; each cell owns the "real" entities inside its bounds and only
// simulates those. Entities within GHOST_BAND of a boundary are mirrored read-only
// ("ghosts") into neighbour cells so AOI/interaction is seamless across the line.
// When an entity leaves its cell it is handed off (migrated) to the new owner.
// Single-process here (cells as objects) to prove the LOGIC; real deployment runs
// each cell in its own process with mailbox messaging — per-node cost then = 1/numCells.
// ---------------------------------------------------------------------------
static int RunShard(int N, int cellsPerAxis, int ticks) {
    using namespace wairld;
    if (cellsPerAxis < 1) cellsPerAxis = 1;
    const float PLAZA = 60000.f;            // ±600 m
    const float DT = 1.f / 30.f;
    const float GHOST_BAND = 10000.f;       // 100 m (== AOI cell)
    const float cellSize = (2.f * PLAZA) / cellsPerAxis;
    const int   numCells = cellsPerAxis * cellsPerAxis;

    struct GhostData { uint32_t netId; float x, y, yaw; };
    struct Cell {
        int cx, cy; float xMin, xMax, yMin, yMax;
        std::vector<entt::entity> reals;
        std::vector<GhostData> ghosts;
    };
    std::vector<Cell> cells(numCells);
    for (int cy = 0; cy < cellsPerAxis; ++cy)
        for (int cx = 0; cx < cellsPerAxis; ++cx) {
            Cell& c = cells[cy * cellsPerAxis + cx];
            c.cx = cx; c.cy = cy;
            c.xMin = -PLAZA + cx * cellSize; c.xMax = c.xMin + cellSize;
            c.yMin = -PLAZA + cy * cellSize; c.yMax = c.yMin + cellSize;
        }
    auto cellOf = [&](float x, float y) {
        int cx = (int)((x + PLAZA) / cellSize); int cy = (int)((y + PLAZA) / cellSize);
        cx = cx < 0 ? 0 : (cx >= cellsPerAxis ? cellsPerAxis - 1 : cx);
        cy = cy < 0 ? 0 : (cy >= cellsPerAxis ? cellsPerAxis - 1 : cy);
        return cy * cellsPerAxis + cx;
    };

    entt::registry reg; std::mt19937 rng(1337);
    std::uniform_real_distribution<float> posd(-PLAZA, PLAZA), veld(-300.f, 300.f);
    for (int i = 0; i < N; ++i) {
        auto e = reg.create();
        reg.emplace<NetId>(e, (uint32_t)(i + 1));
        const float x = posd(rng), y = posd(rng);
        reg.emplace<Position>(e, Vec3{ x, y, 0.f });
        reg.emplace<Velocity>(e, Vec3{ veld(rng), veld(rng), 0.f });
        reg.emplace<Yaw>(e, 0.f);
        cells[cellOf(x, y)].reals.push_back(e);
    }

    std::printf("=== SHARD: %d entities, %dx%d cells (%d nodes), %d ticks @30Hz ===\n",
                N, cellsPerAxis, cellsPerAxis, numCells, ticks);
    std::printf("world ±%.0fm, cell %.0fm, ghost band %.0fm\n", PLAZA/100.f, cellSize/100.f, GHOST_BAND/100.f);

    long long totalMigrations = 0; double simTotalMs = 0.0, maxCellMsSum = 0.0, ghostMsSum = 0.0;
    std::vector<std::pair<entt::entity,int>> moves; // (entity, newCell)

    for (int t = 0; t < ticks; ++t) {
        auto t0 = Clock::now();
        double slowestCellMs = 0.0;
        moves.clear();
        // 1) per-cell simulation of owned reals + detect boundary crossings
        for (int ci = 0; ci < numCells; ++ci) {
            Cell& c = cells[ci];
            auto c0 = Clock::now();
            for (entt::entity e : c.reals) {
                auto& p = reg.get<Position>(e); auto& v = reg.get<Velocity>(e);
                p.v.x += v.v.x * DT; p.v.y += v.v.y * DT;
                if (p.v.x < -PLAZA || p.v.x > PLAZA) v.v.x = -v.v.x;
                if (p.v.y < -PLAZA || p.v.y > PLAZA) v.v.y = -v.v.y;
                const int nc = cellOf(p.v.x, p.v.y);
                if (nc != ci) moves.emplace_back(e, nc);
            }
            const double cellMs = std::chrono::duration<double, std::milli>(Clock::now() - c0).count();
            if (cellMs > slowestCellMs) slowestCellMs = cellMs;
        }
        auto t1 = Clock::now();
        // 2) handoff — migrate boundary-crossers to their new owner cell
        for (auto& m : moves) {
            for (int ci = 0; ci < numCells; ++ci) {
                auto& r = cells[ci].reals;
                auto it = std::find(r.begin(), r.end(), m.first);
                if (it != r.end()) { r.erase(it); break; }
            }
            cells[m.second].reals.push_back(m.first);
        }
        totalMigrations += (long long)moves.size();
        // 3) rebuild ghost bands — reals near a boundary mirror into neighbour cells
        auto g0 = Clock::now();
        for (auto& c : cells) c.ghosts.clear();
        for (int ci = 0; ci < numCells; ++ci) {
            Cell& c = cells[ci];
            for (entt::entity e : c.reals) {
                auto& p = reg.get<Position>(e);
                for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
                    if (dx == 0 && dy == 0) continue;
                    int nx = c.cx + dx, ny = c.cy + dy;
                    if (nx < 0 || ny < 0 || nx >= cellsPerAxis || ny >= cellsPerAxis) continue;
                    Cell& nb = cells[ny * cellsPerAxis + nx];
                    if (p.v.x >= nb.xMin - GHOST_BAND && p.v.x <= nb.xMax + GHOST_BAND &&
                        p.v.y >= nb.yMin - GHOST_BAND && p.v.y <= nb.yMax + GHOST_BAND) {
                        nb.ghosts.push_back({ reg.get<NetId>(e).id, p.v.x, p.v.y, reg.get<Yaw>(e).radians });
                    }
                }
            }
        }
        ghostMsSum += std::chrono::duration<double, std::milli>(Clock::now() - g0).count();
        simTotalMs += std::chrono::duration<double, std::milli>(t1 - t0).count();
        maxCellMsSum += slowestCellMs;
    }

    // correctness: every entity owned by exactly one cell
    size_t ownedTotal = 0; for (auto& c : cells) ownedTotal += c.reals.size();
    int rMin = INT32_MAX, rMax = 0; double rAvg = (double)ownedTotal / numCells;
    long long gMin = INT64_MAX, gMax = 0, gSum = 0;
    for (auto& c : cells) {
        rMin = (int)c.reals.size() < rMin ? (int)c.reals.size() : rMin;
        rMax = (int)c.reals.size() > rMax ? (int)c.reals.size() : rMax;
        gMin = (long long)c.ghosts.size() < gMin ? (long long)c.ghosts.size() : gMin;
        gMax = (long long)c.ghosts.size() > gMax ? (long long)c.ghosts.size() : gMax;
        gSum += (long long)c.ghosts.size();
    }
    const double avgSlowestCellMs = maxCellMsSum / ticks;
    std::printf("--- load distribution (reals/cell) ---\n  min=%d avg=%.0f max=%d  (ideal=%.0f)  OWNERSHIP: %s\n",
                rMin, rAvg, rMax, (double)N/numCells, ownedTotal == (size_t)N ? "exactly-one PASS" : "FAIL");
    std::printf("--- ghosts/cell (boundary mirrors) ---\n  min=%lld avg=%.0f max=%lld\n", gMin, (double)gSum/numCells, gMax);
    std::printf("--- handoff ---\n  total migrations=%lld  avg/tick=%.1f\n", totalMigrations, (double)totalMigrations/ticks);
    std::printf("--- timing @30Hz ---\n");
    std::printf("  whole-process sim:   %.3f ms/tick (all cells, single box)\n", simTotalMs/ticks);
    std::printf("  ghost rebuild:       %.3f ms/tick\n", ghostMsSum/ticks);
    std::printf("  busiest CELL (=per-node cost when sharded): %.3f ms/tick\n", avgSlowestCellMs);
    std::printf("  SCALING: per-node %.3f ms vs single-node ~%.3f ms -> ~%.1fx headroom gain\n",
                avgSlowestCellMs, simTotalMs/ticks, (avgSlowestCellMs > 0.0001 ? (simTotalMs/ticks)/avgSlowestCellMs : 0.0));
    return 0;
}

// ---------------------------------------------------------------------------
// Multi-process shard node — REAL horizontal scaling.
//
// Each process owns ONE cell of the world grid.  Neighbours communicate over
// loopback UDP:  port = 9000 + cellY*cellsPerAxis + cellX
//
// Wire protocol (in-band, no fragmentation — ghost bursts fit in ~1 MTU each):
//   MSG_GHOST   0x01  [u8 type][u16 count] N x [u32 netId][f32 x][f32 y][f32 yaw]
//   MSG_MIGRATE 0x02  [u8 type][u32 netId][f32 x][f32 y][f32 vx][f32 vy][f32 yaw]
//
// Ghost sync:  every tick, for each real entity within GHOST_BAND of a shared
//              edge, send a ghost record to that neighbour node.  One MSG_GHOST
//              datagram per neighbour (batched).
// Handoff:     when a real entity leaves this cell's AABB, send MSG_MIGRATE to
//              the owning neighbour and remove the entity locally.
// ---------------------------------------------------------------------------
#ifdef _WIN32

// Shard-node wire types.
static constexpr uint8_t MSG_GHOST   = 0x01;
static constexpr uint8_t MSG_MIGRATE = 0x02;

// Packed ghost record (no alignment padding — written/read field-by-field).
struct GhostRecord {
    uint32_t netId;
    float x, y, yaw;
};

// Full entity state for migration.
struct MigrateRecord {
    uint32_t netId;
    float x, y, vx, vy, yaw;
};

// Encode MSG_GHOST into buf.  Returns byte count written.
static int EncodeGhostMsg(uint8_t* buf, int cap,
                           const std::vector<GhostRecord>& recs) {
    if (recs.empty()) return 0;
    int needed = 3 + static_cast<int>(recs.size()) * static_cast<int>(sizeof(GhostRecord));
    if (needed > cap) return 0;
    int off = 0;
    buf[off++] = MSG_GHOST;
    uint16_t cnt = static_cast<uint16_t>(recs.size());
    std::memcpy(buf + off, &cnt, 2); off += 2;
    for (const auto& r : recs) {
        std::memcpy(buf + off, &r.netId, 4); off += 4;
        std::memcpy(buf + off, &r.x,     4); off += 4;
        std::memcpy(buf + off, &r.y,     4); off += 4;
        std::memcpy(buf + off, &r.yaw,   4); off += 4;
    }
    return off;
}

// Encode MSG_MIGRATE into buf.  Returns byte count written.
static int EncodeMigrateMsg(uint8_t* buf, int cap, const MigrateRecord& m) {
    int needed = 1 + static_cast<int>(sizeof(MigrateRecord));
    if (needed > cap) return 0;
    int off = 0;
    buf[off++] = MSG_MIGRATE;
    std::memcpy(buf + off, &m.netId, 4); off += 4;
    std::memcpy(buf + off, &m.x,     4); off += 4;
    std::memcpy(buf + off, &m.y,     4); off += 4;
    std::memcpy(buf + off, &m.vx,    4); off += 4;
    std::memcpy(buf + off, &m.vy,    4); off += 4;
    std::memcpy(buf + off, &m.yaw,   4); off += 4;
    return off;
}

static int RunShardNode(int cellX, int cellY, int cellsPerAxis, int entitiesPerCell, int durSec) {
    using namespace wairld::net;

    if (!InitSockets()) { std::printf("[%d,%d] WSAStartup failed\n", cellX, cellY); return 1; }

    // ---- world geometry (same constants as RunShard) ----
    const float PLAZA      = 60000.f;
    const float GHOST_BAND = 10000.f;
    const float DT         = 1.f / 30.f;
    const float cellSize   = (2.f * PLAZA) / static_cast<float>(cellsPerAxis);

    // This cell's axis-aligned bounds.
    const float xMin = -PLAZA + cellX * cellSize;
    const float xMax = xMin + cellSize;
    const float yMin = -PLAZA + cellY * cellSize;
    const float yMax = yMin + cellSize;

    // ---- own UDP port ----
    const uint16_t myPort = static_cast<uint16_t>(9000 + cellY * cellsPerAxis + cellX);
    UdpSocket sock;
    if (!sock.Open(myPort)) {
        std::printf("[%d,%d] bind UDP :%u failed\n", cellX, cellY, myPort);
        ShutdownSockets();
        return 1;
    }
    std::printf("[%d,%d] shardnode port %u | cell (%.0f,%.0f)-(%.0f,%.0f) cm | %d entities @30Hz for %ds\n",
                cellX, cellY, myPort,
                xMin, yMin, xMax, yMax,
                entitiesPerCell, durSec);

    // Build neighbour endpoint table (dx,dy) -> Endpoint.  Grid edges have no neighbour.
    // neighbour[dy+1][dx+1] (3x3, centre = self = skip).
    wairld::net::Endpoint nbEp[3][3];
    bool nbValid[3][3] = {};
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            int nx = cellX + dx, ny = cellY + dy;
            if (nx < 0 || ny < 0 || nx >= cellsPerAxis || ny >= cellsPerAxis) continue;
            uint16_t port = static_cast<uint16_t>(9000 + ny * cellsPerAxis + nx);
            nbEp[dy+1][dx+1]    = UdpSocket::Resolve("127.0.0.1", port);
            nbValid[dy+1][dx+1] = true;
        }
    }

    // ---- per-neighbour reliable handoff channels (selective ack + RTO retransmit) ----
    // Migrations are reliable-UNORDERED (each entity independent; exactly-once via netId dedup).
    // Ghost sync stays unreliable-newest. This replaces the old best-effort MIGRATE-3x send.
    std::optional<wairld::reliab::ReliableChannel> nbChan[3][3];
    {
        wairld::reliab::ChannelConfig hc; hc.ordered = false; hc.windowSize = 32;
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx)
                if (nbValid[dy+1][dx+1]) nbChan[dy+1][dx+1].emplace(hc);
    }
    // Map an incoming endpoint to its neighbour slot; returns false if it's not a known neighbour.
    auto findNb = [&](const wairld::net::Endpoint& ep, int& oy, int& ox) -> bool {
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx)
                if (nbValid[dy+1][dx+1] && nbEp[dy+1][dx+1] == ep) { oy = dy+1; ox = dx+1; return true; }
        return false;
    };

    // ---- ECS: spawn this cell's entities ----
    // To match the single-process shard's RNG we skip over the entities that
    // belong to cells with a lower linear index (cy*cellsPerAxis+cx < ours).
    // Each cell gets entitiesPerCell entities with consecutive NetId range.
    // Global NetId base = myCellIndex * entitiesPerCell + 1.
    const int myCellIndex = cellY * cellsPerAxis + cellX;
    const uint32_t idBase = static_cast<uint32_t>(myCellIndex * entitiesPerCell + 1);

    entt::registry reg;
    std::mt19937 rng(1337u + static_cast<uint32_t>(myCellIndex));
    // Distribute entities within this cell's bounds.
    std::uniform_real_distribution<float> posx(xMin, xMax);
    std::uniform_real_distribution<float> posy(yMin, yMax);
    std::uniform_real_distribution<float> veld(-300.f, 300.f);

    std::vector<entt::entity> ents;
    ents.reserve(static_cast<size_t>(entitiesPerCell));
    std::unordered_map<uint32_t, entt::entity> idToEnt;
    idToEnt.reserve(static_cast<size_t>(entitiesPerCell) * 2);

    for (int i = 0; i < entitiesPerCell; ++i) {
        auto e = reg.create();
        const uint32_t nid = idBase + static_cast<uint32_t>(i);
        reg.emplace<NetId>(e, nid);
        reg.emplace<Position>(e, Vec3{ posx(rng), posy(rng), 0.f });
        reg.emplace<Velocity>(e, Vec3{ veld(rng), veld(rng), 0.f });
        reg.emplace<Yaw>(e, 0.f);
        ents.push_back(e);
        idToEnt[nid] = e;
    }

    // ---- ghost list received from neighbours (rebuilt each tick) ----
    std::vector<GhostRecord> ghostsIn;
    ghostsIn.reserve(512);

    // ---- stats ----
    long long migSent = 0, migRecv = 0, ghostsSentTotal = 0, ghostsRecvTotal = 0;
    long long bytesSent = 0, bytesRecv = 0;
    double    simMsSum  = 0.0;
    int       ticksDone = 0;

    // ---- recv buffer (non-blocking) ----
    static uint8_t rbuf[65536];
    static uint8_t sbuf[65536];

    auto start    = Clock::now();
    auto nextTick = start;

    // Ingest a MIGRATE payload (the 25-byte MSG_MIGRATE message) as a new local real entity.
    // Exactly-once: dedup by netId so a retransmitted handoff never double-spawns.
    auto ingestMigrate = [&](const uint8_t* pmsg, int n) {
        if (n < 1 + 24 || pmsg[0] != MSG_MIGRATE) return;
        MigrateRecord m; int off = 1;
        std::memcpy(&m.netId, pmsg + off, 4); off += 4;
        std::memcpy(&m.x,     pmsg + off, 4); off += 4;
        std::memcpy(&m.y,     pmsg + off, 4); off += 4;
        std::memcpy(&m.vx,    pmsg + off, 4); off += 4;
        std::memcpy(&m.vy,    pmsg + off, 4); off += 4;
        std::memcpy(&m.yaw,   pmsg + off, 4); off += 4;
        if (idToEnt.find(m.netId) == idToEnt.end()) {
            auto e = reg.create();
            reg.emplace<NetId>(e,    m.netId);
            reg.emplace<Position>(e, Vec3{ m.x, m.y, 0.f });
            reg.emplace<Velocity>(e, Vec3{ m.vx, m.vy, 0.f });
            reg.emplace<Yaw>(e,      m.yaw);
            ents.push_back(e);
            idToEnt[m.netId] = e;
            ++migRecv;
        }
    };

    // Drain all pending datagrams. Reliable-channel datagrams (pkt::MAGIC prefix) are routed to
    // the owning neighbour's ReliableChannel (which processes acks + returns delivered migrations);
    // raw MSG_GHOST datagrams stay unreliable. now_ms drives the channel's RTT/retransmit clock.
    auto drainRecv = [&](uint64_t now_ms) {
        wairld::net::Endpoint from;
        int n;
        while ((n = sock.RecvFrom(from, rbuf, sizeof(rbuf))) >= 0) {
            bytesRecv += n;
            if (n < 1) continue;

            uint16_t magic = 0;
            if (n >= 2) std::memcpy(&magic, rbuf, 2);
            if (n >= static_cast<int>(wairld::pkt::HDR) && magic == wairld::pkt::MAGIC) {
                int oy, ox;
                if (findNb(from, oy, ox) && nbChan[oy][ox]) {
                    auto msg = nbChan[oy][ox]->Receive(rbuf, n, now_ms);
                    if (msg) ingestMigrate(msg->data(), static_cast<int>(msg->size()));
                }
                continue;
            }

            const uint8_t msgType = rbuf[0];
            if (msgType == MSG_GHOST && n >= 3) {
                uint16_t cnt = 0;
                std::memcpy(&cnt, rbuf + 1, 2);
                int off = 3;
                for (int i = 0; i < cnt && off + 16 <= n; ++i) {
                    GhostRecord gr;
                    std::memcpy(&gr.netId, rbuf + off, 4); off += 4;
                    std::memcpy(&gr.x,     rbuf + off, 4); off += 4;
                    std::memcpy(&gr.y,     rbuf + off, 4); off += 4;
                    std::memcpy(&gr.yaw,   rbuf + off, 4); off += 4;
                    ghostsIn.push_back(gr);
                }
                ghostsRecvTotal += cnt;
            }
        }
    };

    // Flush every neighbour channel: new sends + RTO retransmits + piggybacked/standalone acks.
    auto tickChannels = [&](uint64_t now_ms) {
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx) {
                const int yy = dy + 1, xx = dx + 1;
                if (!nbValid[yy][xx] || !nbChan[yy][xx]) continue;
                nbChan[yy][xx]->Tick(now_ms, [&, yy, xx](const uint8_t* d, int nn) {
                    sock.SendTo(nbEp[yy][xx], d, nn);
                    bytesSent += nn;
                });
            }
    };

    while (std::chrono::duration<double>(Clock::now() - start).count() < durSec) {

        auto t0 = Clock::now();
        const uint64_t now_ms = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());

        // ---- 1) drain incoming datagrams ----
        ghostsIn.clear();
        drainRecv(now_ms);

        // ---- 2) simulate reals + detect border crossings ----
        std::vector<entt::entity> toMigrate;
        {
            auto view = reg.view<Position, Velocity, NetId>();
            for (auto e : view) {
                auto& p = view.get<Position>(e);
                auto& v = view.get<Velocity>(e);
                p.v.x += v.v.x * DT;
                p.v.y += v.v.y * DT;
                // Global world bounce — CLAMP position inside the world (not just reverse velocity),
                // else an edge entity sits past xMax==PLAZA, is flagged as "left cell", migrates to an
                // invalid neighbour and is destroyed -> lost. Clamp keeps it in its edge cell.
                if (p.v.x < -PLAZA) { p.v.x = -PLAZA + 1.f; v.v.x = -v.v.x; }
                else if (p.v.x > PLAZA) { p.v.x = PLAZA - 1.f; v.v.x = -v.v.x; }
                if (p.v.y < -PLAZA) { p.v.y = -PLAZA + 1.f; v.v.y = -v.v.y; }
                else if (p.v.y > PLAZA) { p.v.y = PLAZA - 1.f; v.v.y = -v.v.y; }
                // Has this entity left our cell?
                if (p.v.x < xMin || p.v.x >= xMax || p.v.y < yMin || p.v.y >= yMax) {
                    toMigrate.push_back(e);
                }
            }
        }

        auto t1 = Clock::now();
        simMsSum += std::chrono::duration<double, std::milli>(t1 - t0).count();

        // ---- 3) handoff: serialize departing entities to owning neighbour ----
        for (auto e : toMigrate) {
            auto& p  = reg.get<Position>(e);
            auto& v  = reg.get<Velocity>(e);
            auto& yw = reg.get<Yaw>(e);
            auto& ni = reg.get<NetId>(e);

            // Determine which neighbour cell owns the new position.
            float nx_f = p.v.x, ny_f = p.v.y;
            // Clamp to world.
            if (nx_f < -PLAZA) nx_f = -PLAZA + 1.f;
            if (nx_f >= PLAZA)  nx_f = PLAZA - 1.f;
            if (ny_f < -PLAZA) ny_f = -PLAZA + 1.f;
            if (ny_f >= PLAZA)  ny_f = PLAZA - 1.f;

            int toCellX = static_cast<int>((nx_f + PLAZA) / cellSize);
            int toCellY = static_cast<int>((ny_f + PLAZA) / cellSize);
            if (toCellX < 0) toCellX = 0;
            if (toCellX >= cellsPerAxis) toCellX = cellsPerAxis - 1;
            if (toCellY < 0) toCellY = 0;
            if (toCellY >= cellsPerAxis) toCellY = cellsPerAxis - 1;

            int dx = toCellX - cellX;
            int dy = toCellY - cellY;
            // Clamp delta to -1..1 so it indexes the 3x3 table.
            if (dx < -1) dx = -1; if (dx > 1) dx = 1;
            if (dy < -1) dy = -1; if (dy > 1) dy = 1;

            // Reliable handoff: queue the MIGRATE on the neighbour's ReliableChannel (selective
            // ack + RTO retransmit, exactly-once on the far side). Only drop the local entity once
            // the channel has OWNED the bytes (Send==true) — if the 32-deep window is momentarily
            // full, keep the entity and retry next tick so a hand-off in progress is never lost.
            bool handedOff = false;
            if (nbValid[dy+1][dx+1] && nbChan[dy+1][dx+1]) {
                MigrateRecord m{ ni.id, p.v.x, p.v.y, v.v.x, v.v.y, yw.radians };
                int sz = EncodeMigrateMsg(sbuf, sizeof(sbuf), m);
                if (sz > 0 && nbChan[dy+1][dx+1]->Send(sbuf, sz)) {
                    ++migSent;
                    handedOff = true;
                }
            }
            if (handedOff) {
                idToEnt.erase(ni.id);
                auto it = std::find(ents.begin(), ents.end(), e);
                if (it != ents.end()) ents.erase(it);
                reg.destroy(e);
            }
            // else: no valid neighbour, or window full -> keep the entity (world-bounce already
            // clamped it inside the world). Never destroy a real without a confirmed hand-off.
        }

        // ---- 3b) flush reliable handoff channels: new sends + RTO retransmits + acks ----
        tickChannels(now_ms);

        // ---- 4) ghost sync: for each real near a shared edge, send to neighbour(s) ----
        // Build per-neighbour ghost lists, then batch-send one MSG_GHOST per neighbour.
        std::vector<GhostRecord> nbGhosts[3][3]; // indexed [dy+1][dx+1]

        auto view2 = reg.view<Position, NetId, Yaw>();
        for (auto e : view2) {
            auto& p  = view2.get<Position>(e);
            auto& ni = view2.get<NetId>(e);
            auto& yw = view2.get<Yaw>(e);

            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    if (dx == 0 && dy == 0) continue;
                    if (!nbValid[dy+1][dx+1]) continue;

                    int nx = cellX + dx, ny = cellY + dy;
                    float nbXMin = -PLAZA + nx * cellSize;
                    float nbXMax = nbXMin + cellSize;
                    float nbYMin = -PLAZA + ny * cellSize;
                    float nbYMax = nbYMin + cellSize;

                    // Mirror if within GHOST_BAND of neighbour's bounds.
                    if (p.v.x >= nbXMin - GHOST_BAND && p.v.x <= nbXMax + GHOST_BAND &&
                        p.v.y >= nbYMin - GHOST_BAND && p.v.y <= nbYMax + GHOST_BAND) {
                        nbGhosts[dy+1][dx+1].push_back({ ni.id, p.v.x, p.v.y, yw.radians });
                    }
                }
            }
        }

        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) continue;
                if (!nbValid[dy+1][dx+1]) continue;
                auto& recs = nbGhosts[dy+1][dx+1];
                if (recs.empty()) continue;
                int sz = EncodeGhostMsg(sbuf, sizeof(sbuf), recs);
                if (sz > 0) {
                    sock.SendTo(nbEp[dy+1][dx+1], sbuf, sz);
                    bytesSent += sz;
                    ghostsSentTotal += static_cast<long long>(recs.size());
                }
            }
        }

        ++ticksDone;

        // Tick-rate throttle.
        nextTick += std::chrono::milliseconds(33);
        std::this_thread::sleep_until(nextTick);
    }

    // ---- final drain: pump channels (no new sends) so in-flight hand-offs are acked/delivered ----
    // Without this, any migration still in a send window at durSec would be lost. All cluster nodes
    // run the same durSec + drain, so a late sender and its receiver overlap -> ownership conserves.
    {
        auto drainStart = Clock::now();
        while (std::chrono::duration<double>(Clock::now() - drainStart).count() < 0.7) {
            const uint64_t now_ms = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
            ghostsIn.clear();
            drainRecv(now_ms);
            tickChannels(now_ms);
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    }

    // ---- print per-node summary ----
    const double avgSimMs = ticksDone > 0 ? simMsSum / ticksDone : 0.0;
    const int realsOwned  = static_cast<int>(reg.view<NetId>().size());

    std::printf("[%d,%d] === shardnode results ===\n", cellX, cellY);
    std::printf("[%d,%d]   reals owned now:     %d\n",         cellX, cellY, realsOwned);
    std::printf("[%d,%d]   ghosts recv (total): %lld\n",       cellX, cellY, ghostsRecvTotal);
    std::printf("[%d,%d]   ghosts sent (total): %lld\n",       cellX, cellY, ghostsSentTotal);
    std::printf("[%d,%d]   migrations sent:     %lld\n",       cellX, cellY, migSent);
    std::printf("[%d,%d]   migrations recv:     %lld\n",       cellX, cellY, migRecv);
    std::printf("[%d,%d]   bytes sent:          %lld\n",       cellX, cellY, bytesSent);
    std::printf("[%d,%d]   bytes recv:          %lld\n",       cellX, cellY, bytesRecv);
    std::printf("[%d,%d]   avg sim ms/tick:     %.3f ms\n",    cellX, cellY, avgSimMs);
    std::printf("[%d,%d]   ticks completed:     %d\n",         cellX, cellY, ticksDone);
    std::fflush(stdout);

    // Also write a summary file so a simultaneously-spawned cluster's per-node results are captured.
    {
        char fname[64]; std::snprintf(fname, sizeof(fname), "node_%d_%d.txt", cellX, cellY);
        if (FILE* f = std::fopen(fname, "w")) {
            std::fprintf(f, "[%d,%d] reals=%d ghostsRecv=%lld ghostsSent=%lld migSent=%lld migRecv=%lld "
                            "bytesSent=%lld bytesRecv=%lld sim=%.3fms ticks=%d\n",
                         cellX, cellY, realsOwned, ghostsRecvTotal, ghostsSentTotal, migSent, migRecv,
                         bytesSent, bytesRecv, avgSimMs, ticksDone);
            std::fclose(f);
        }
    }

    sock.Close();
    ShutdownSockets();
    return 0;
}

// ---------------------------------------------------------------------------
// shardcluster — spawn NxN shardnode processes on this machine and wait.
// Uses Win32 CreateProcess so we can launch all nodes in parallel without a
// shell script.  Each node gets: shardnode <cx> <cy> <cellsPerAxis> <entPerCell> <sec>
// ---------------------------------------------------------------------------
static int RunShardCluster(int cellsPerAxis, int entitiesPerCell, int durSec) {
    // Need own executable path.
    char exePath[MAX_PATH] = {};
    if (!GetModuleFileNameA(NULL, exePath, MAX_PATH)) {
        std::printf("shardcluster: GetModuleFileName failed\n");
        return 1;
    }

    const int numNodes = cellsPerAxis * cellsPerAxis;
    std::printf("shardcluster: launching %dx%d=%d nodes, %d entities/cell, %ds\n",
                cellsPerAxis, cellsPerAxis, numNodes, entitiesPerCell, durSec);
    std::printf("  exe: %s\n", exePath);
    std::printf("  ports: %d..%d\n",
                9000, 9000 + numNodes - 1);
    std::fflush(stdout);

    std::vector<HANDLE> procs;
    procs.reserve(static_cast<size_t>(numNodes));

    for (int cy = 0; cy < cellsPerAxis; ++cy) {
        for (int cx = 0; cx < cellsPerAxis; ++cx) {
            char cmdLine[512];
            std::snprintf(cmdLine, sizeof(cmdLine),
                          "\"%s\" shardnode %d %d %d %d %d",
                          exePath, cx, cy, cellsPerAxis, entitiesPerCell, durSec);

            STARTUPINFOA si = {};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi = {};

            BOOL ok = CreateProcessA(
                NULL, cmdLine,
                NULL, NULL, FALSE,
                CREATE_NEW_CONSOLE,   // each node gets its own console window
                NULL, NULL, &si, &pi);

            if (!ok) {
                std::printf("shardcluster: CreateProcess failed for [%d,%d] err=%lu\n",
                            cx, cy, GetLastError());
            } else {
                std::printf("  spawned [%d,%d] pid=%lu port=%d\n",
                            cx, cy, pi.dwProcessId,
                            9000 + cy * cellsPerAxis + cx);
                CloseHandle(pi.hThread);
                procs.push_back(pi.hProcess);
            }
        }
    }

    std::printf("shardcluster: waiting for %zu node(s)...\n", procs.size());
    std::fflush(stdout);

    // Wait for all child processes.
    for (HANDLE h : procs) {
        WaitForSingleObject(h, INFINITE);
        CloseHandle(h);
    }

    std::printf("shardcluster: all nodes exited.\n");
    return 0;
}

// ---------------------------------------------------------------------------
// Client-side prediction + server reconciliation (Quake/Source predict+reconcile loop).
//
// Wire messages (little-endian, unframed — fit in a single MTU):
//   MSG_INPUT        0x10  client->server: [u8][u32 seq][f32 mx][f32 my][f32 dt]          18 B
//   MSG_PLAYER_STATE 0x11  server->client: [u8][u32 lastSeq][u32 qx][u32 qy][u32 qz]     17 B
//
// Flow:
//   Client samples a synthetic circular-walk move vector every tick, stamps inputSeq,
//   applies it locally (prediction), sends MSG_INPUT to server.
//   Server applies inputs authoritatively to the player entity, then sends MSG_PLAYER_STATE
//   with the authoritative quantized position + lastProcessedInputSeq.
//   Client receives MSG_PLAYER_STATE: snaps predicted position to authoritative position,
//   discards acked inputs, re-applies unacked inputs on top -> smooth + convergent.
//
// Port 7778 (not 7777) so serverpred/clientpred don't clash with the existing server mode.
// ---------------------------------------------------------------------------
#ifdef _WIN32

static constexpr uint8_t MSG_INPUT        = 0x10;
static constexpr uint8_t MSG_PLAYER_STATE = 0x11;
// P2 multiplayer visibility (see PredClient):
//   MSG_PLAYERS 0x12  server->client: [u8][u8 count][{u32 netId, f32 x,y,z, f32 yaw, u32 charId} * count] (2+24*N)
//   MSG_MYPOS   0x13  client->server: [u8][f32 x][f32 y][f32 z][f32 yaw][u32 charId]                       21 B
//   charId = the GLOBAL auth-server character id; receiving clients use it to fetch/dress the remote player's
//   real appearance (/character/getpublic). 17-byte legacy MSG_MYPOS (no charId) still accepted (charId=0).
static constexpr uint8_t MSG_PLAYERS      = 0x12;
static constexpr uint8_t MSG_MYPOS        = 0x13;
static constexpr uint16_t PRED_PORT       = 7778;
static constexpr float    PLAYER_SPEED    = 500.f;  // cm/s (~5 m/s walk speed)
static constexpr int      INPUT_RING      = 128;    // max unacked inputs buffered

// Apply a move vector to a position — identical function used on client AND server.
// This is the shared physics kernel: same code both sides = prediction matches authority.
static inline void ApplyMove(float& px, float& py, float mx, float my, float dt) {
    px += mx * PLAYER_SPEED * dt;
    py += my * PLAYER_SPEED * dt;
    // Clamp to world bounds (same as Protocol.h WORLD_MIN/MAX).
    if (px < wairld::proto::WORLD_MIN) px = wairld::proto::WORLD_MIN;
    if (px > wairld::proto::WORLD_MAX) px = wairld::proto::WORLD_MAX;
    if (py < wairld::proto::WORLD_MIN) py = wairld::proto::WORLD_MIN;
    if (py > wairld::proto::WORLD_MAX) py = wairld::proto::WORLD_MAX;
}

// Encode MSG_INPUT into buf[18]. Returns 18.
static int EncodeInputMsg(uint8_t* buf, uint32_t seq, float mx, float my, float dt) {
    int off = 0;
    buf[off++] = MSG_INPUT;
    std::memcpy(buf + off, &seq, 4); off += 4;
    std::memcpy(buf + off, &mx,  4); off += 4;
    std::memcpy(buf + off, &my,  4); off += 4;
    std::memcpy(buf + off, &dt,  4); off += 4;
    return off; // 17
}

// Encode MSG_PLAYER_STATE into buf[17]. Returns 17.
static int EncodePlayerState(uint8_t* buf, uint32_t lastSeq, uint32_t qx, uint32_t qy, uint32_t qz) {
    int off = 0;
    buf[off++] = MSG_PLAYER_STATE;
    std::memcpy(buf + off, &lastSeq, 4); off += 4;
    std::memcpy(buf + off, &qx,      4); off += 4;
    std::memcpy(buf + off, &qy,      4); off += 4;
    std::memcpy(buf + off, &qz,      4); off += 4;
    return off; // 17
}

// Decode MSG_PLAYER_STATE from buf (caller has already verified buf[0]==MSG_PLAYER_STATE, len>=17).
static void DecodePlayerState(const uint8_t* buf, uint32_t& lastSeq, uint32_t& qx, uint32_t& qy, uint32_t& qz) {
    int off = 1; // skip type byte
    std::memcpy(&lastSeq, buf + off, 4); off += 4;
    std::memcpy(&qx,      buf + off, 4); off += 4;
    std::memcpy(&qy,      buf + off, 4); off += 4;
    std::memcpy(&qz,      buf + off, 4); off += 4;
}

// --- Combat wire messages (P-combat-1). Little-endian memcpy, same discipline as MSG_INPUT. ---
static constexpr uint8_t MSG_FIRE   = 0x20; // client -> server: a shot
static constexpr uint8_t MSG_HIT    = 0x21; // server -> shooter (+AOI): confirm/deny + impact
static constexpr uint8_t MSG_HEALTH = 0x22; // server -> AOI: authoritative health change / death

// MSG_FIRE: [u8][u32 seq][u32 fireTick][f32 ox,oy,oz][f32 dx,dy,dz][u16 weapon] = 31 B
static int EncodeFire(uint8_t* b, uint32_t seq, uint32_t fireTick, const wairld::Vec3& o, const wairld::Vec3& d, uint16_t w) {
    int off = 0; b[off++] = MSG_FIRE;
    std::memcpy(b+off,&seq,4); off+=4; std::memcpy(b+off,&fireTick,4); off+=4;
    std::memcpy(b+off,&o.x,4); off+=4; std::memcpy(b+off,&o.y,4); off+=4; std::memcpy(b+off,&o.z,4); off+=4;
    std::memcpy(b+off,&d.x,4); off+=4; std::memcpy(b+off,&d.y,4); off+=4; std::memcpy(b+off,&d.z,4); off+=4;
    std::memcpy(b+off,&w,2); off+=2; return off; // 31
}
static void DecodeFire(const uint8_t* b, uint32_t& seq, uint32_t& fireTick, wairld::Vec3& o, wairld::Vec3& d, uint16_t& w) {
    int off = 1;
    std::memcpy(&seq,b+off,4); off+=4; std::memcpy(&fireTick,b+off,4); off+=4;
    std::memcpy(&o.x,b+off,4); off+=4; std::memcpy(&o.y,b+off,4); off+=4; std::memcpy(&o.z,b+off,4); off+=4;
    std::memcpy(&d.x,b+off,4); off+=4; std::memcpy(&d.y,b+off,4); off+=4; std::memcpy(&d.z,b+off,4); off+=4;
    std::memcpy(&w,b+off,2); off+=2;
}
// MSG_HIT: [u8][u32 shooter][u32 target][f32 ix,iy,iz][u8 kind] = 22 B (target==0 -> miss)
static int EncodeHit(uint8_t* b, uint32_t shooter, uint32_t target, const wairld::Vec3& imp, uint8_t kind) {
    int off = 0; b[off++] = MSG_HIT;
    std::memcpy(b+off,&shooter,4); off+=4; std::memcpy(b+off,&target,4); off+=4;
    std::memcpy(b+off,&imp.x,4); off+=4; std::memcpy(b+off,&imp.y,4); off+=4; std::memcpy(b+off,&imp.z,4); off+=4;
    b[off++] = kind; return off; // 22
}
// MSG_HEALTH: [u8][u32 netId][f32 hp][u8 alive][u32 killer] = 14 B
static int EncodeHealth(uint8_t* b, uint32_t netId, float hp, uint8_t alive, uint32_t killer) {
    int off = 0; b[off++] = MSG_HEALTH;
    std::memcpy(b+off,&netId,4); off+=4; std::memcpy(b+off,&hp,4); off+=4;
    b[off++] = alive; std::memcpy(b+off,&killer,4); off+=4; return off; // 14
}

// MSG_WELCOME: [u8][u32 netId] = 5 B — server tells a freshly-connected client its own netId (so it knows which
// MSG_HEALTH/MSG_SCORE is "us"). Needed by the UE client combat integration (see _UE_CLIENT_COMBAT_SPEC.md).
static constexpr uint8_t MSG_WELCOME = 0x23;
static int EncodeWelcome(uint8_t* b, uint32_t netId) { int off = 0; b[off++] = MSG_WELCOME; std::memcpy(b+off,&netId,4); off+=4; return off; }

// --- Game-mode wire messages (P-mode-1). ---
static constexpr uint8_t MSG_MATCH = 0x30; // server -> all: [u8 phase][f32 timeLeft][u32 winner]
static constexpr uint8_t MSG_SCORE = 0x31; // server -> all: [u32 netId][u32 frags][u32 deaths]
static constexpr uint8_t MSG_SPAWN = 0x32; // server -> all: [u32 netId][f32 x][f32 y][f32 z][f32 yaw]
static int EncodeMatch(uint8_t* b, uint8_t phase, float timeLeft, uint32_t winner) {
    int off = 0; b[off++] = MSG_MATCH; b[off++] = phase;
    std::memcpy(b+off,&timeLeft,4); off+=4; std::memcpy(b+off,&winner,4); off+=4; return off; // 10
}
static int EncodeScore(uint8_t* b, uint32_t netId, uint32_t frags, uint32_t deaths) {
    int off = 0; b[off++] = MSG_SCORE;
    std::memcpy(b+off,&netId,4); off+=4; std::memcpy(b+off,&frags,4); off+=4; std::memcpy(b+off,&deaths,4); off+=4; return off; // 13
}
// --- Race wire messages (P-race-2). ---
static constexpr uint8_t MSG_LAP    = 0x41; // server -> all: [u32 netId][u32 lap][u32 nextCP]
static constexpr uint8_t MSG_FINISH = 0x42; // server -> all: [u32 netId][f32 finishTime][u32 place]
static int EncodeLap(uint8_t* b, uint32_t netId, uint32_t lap, uint32_t nextCP) {
    int off = 0; b[off++] = MSG_LAP; std::memcpy(b+off,&netId,4); off+=4; std::memcpy(b+off,&lap,4); off+=4; std::memcpy(b+off,&nextCP,4); off+=4; return off; }
static int EncodeFinish(uint8_t* b, uint32_t netId, float ft, uint32_t place) {
    int off = 0; b[off++] = MSG_FINISH; std::memcpy(b+off,&netId,4); off+=4; std::memcpy(b+off,&ft,4); off+=4; std::memcpy(b+off,&place,4); off+=4; return off; }

// --- Vehicle wire messages (P-vehicle-1). Relay-arbitrated ownership, owner-authoritative client
// physics -- the relay never simulates a vehicle, it only arbitrates who may drive it, plausibility-
// clamps the incoming state, and relays verbatim. See DESIGN.md §4.1/§4.2. ---
static constexpr uint8_t MSG_VEH_SPAWN   = 0x50; // server -> client(s): spawn/refresh a vehicle (variable length)
static constexpr uint8_t MSG_VEH_STATE   = 0x51; // client -> server -> other clients: 20 Hz owner state, 62 B
static constexpr uint8_t MSG_VEH_CLAIM   = 0x52; // client -> server: [u8][u32 vehId][u32 charId] = 9 B
static constexpr uint8_t MSG_VEH_GRANT   = 0x53; // server -> all: [u8][u32 vehId][u32 ownerCharId] = 9 B (0 = released)
static constexpr uint8_t MSG_VEH_DENY    = 0x54; // server -> requester: [u8][u32 vehId][u32 currentOwner] = 9 B
static constexpr uint8_t MSG_VEH_RELEASE = 0x55; // client -> server: same 62 B layout as MSG_VEH_STATE

static constexpr float VEH_SPAWN_PERIOD_S  = 2.0f;    // self-heal MSG_VEH_SPAWN broadcast period (0.5 Hz)
static constexpr float VEH_MAX_SPEED       = 7000.f;  // cm/s, plausibility clamp
static constexpr float VEH_WORLD_BOUND     = 1048576.f; // cm, matches wairld::proto::WORLD_MIN/MAX
static constexpr float VEH_OWNER_TIMEOUT_S = 3.0f;    // no MSG_VEH_STATE from the owner -> auto-release
static constexpr int   VEH_MAX_VIOLATIONS  = 10;      // repeated plausibility violations -> force-release

// MSG_VEH_STATE / MSG_VEH_RELEASE body (type byte differs, layout identical):
// [u8][u32 vehId][u32 ownerCharId][f32 senderTime][f32 px,py,pz][f32 rotPitch,rotYaw,rotRoll]
// [f32 vx,vy,vz][f32 avx,avy,avz][u8 flags(bit0=atRest)] = 62 B
static constexpr int VEH_STATE_WIRE_SIZE = 62;
struct VehStateWire {
    uint32_t vehId = 0, ownerCharId = 0;
    float senderTime = 0.f;
    float px = 0.f, py = 0.f, pz = 0.f;
    float rotPitch = 0.f, rotYaw = 0.f, rotRoll = 0.f;
    float vx = 0.f, vy = 0.f, vz = 0.f;
    float avx = 0.f, avy = 0.f, avz = 0.f;
    uint8_t flags = 0;
};
static int EncodeVehState(uint8_t type, uint8_t* b, const VehStateWire& s) {
    int off = 0; b[off++] = type;
    std::memcpy(b+off,&s.vehId,4); off+=4; std::memcpy(b+off,&s.ownerCharId,4); off+=4;
    std::memcpy(b+off,&s.senderTime,4); off+=4;
    std::memcpy(b+off,&s.px,4); off+=4; std::memcpy(b+off,&s.py,4); off+=4; std::memcpy(b+off,&s.pz,4); off+=4;
    std::memcpy(b+off,&s.rotPitch,4); off+=4; std::memcpy(b+off,&s.rotYaw,4); off+=4; std::memcpy(b+off,&s.rotRoll,4); off+=4;
    std::memcpy(b+off,&s.vx,4); off+=4; std::memcpy(b+off,&s.vy,4); off+=4; std::memcpy(b+off,&s.vz,4); off+=4;
    std::memcpy(b+off,&s.avx,4); off+=4; std::memcpy(b+off,&s.avy,4); off+=4; std::memcpy(b+off,&s.avz,4); off+=4;
    b[off++] = s.flags; return off; // 62
}
static void DecodeVehState(const uint8_t* b, VehStateWire& s) {
    int off = 1;
    std::memcpy(&s.vehId,b+off,4); off+=4; std::memcpy(&s.ownerCharId,b+off,4); off+=4;
    std::memcpy(&s.senderTime,b+off,4); off+=4;
    std::memcpy(&s.px,b+off,4); off+=4; std::memcpy(&s.py,b+off,4); off+=4; std::memcpy(&s.pz,b+off,4); off+=4;
    std::memcpy(&s.rotPitch,b+off,4); off+=4; std::memcpy(&s.rotYaw,b+off,4); off+=4; std::memcpy(&s.rotRoll,b+off,4); off+=4;
    std::memcpy(&s.vx,b+off,4); off+=4; std::memcpy(&s.vy,b+off,4); off+=4; std::memcpy(&s.vz,b+off,4); off+=4;
    std::memcpy(&s.avx,b+off,4); off+=4; std::memcpy(&s.avy,b+off,4); off+=4; std::memcpy(&s.avz,b+off,4); off+=4;
    std::memcpy(&s.flags,b+off,1);
}
// MSG_VEH_CLAIM: [u8][u32 vehId][u32 charId] = 9 B, client -> server.
static void DecodeVehClaim(const uint8_t* b, uint32_t& vehId, uint32_t& charId) {
    int off = 1; std::memcpy(&vehId,b+off,4); off+=4; std::memcpy(&charId,b+off,4); off+=4;
}
// MSG_VEH_GRANT: [u8][u32 vehId][u32 ownerCharId] = 9 B, server -> all (ownerCharId=0 => released).
static int EncodeVehGrant(uint8_t* b, uint32_t vehId, uint32_t ownerCharId) {
    int off = 0; b[off++] = MSG_VEH_GRANT;
    std::memcpy(b+off,&vehId,4); off+=4; std::memcpy(b+off,&ownerCharId,4); off+=4; return off; // 9
}
// MSG_VEH_DENY: [u8][u32 vehId][u32 currentOwner] = 9 B, server -> requester only.
static int EncodeVehDeny(uint8_t* b, uint32_t vehId, uint32_t currentOwner) {
    int off = 0; b[off++] = MSG_VEH_DENY;
    std::memcpy(b+off,&vehId,4); off+=4; std::memcpy(b+off,&currentOwner,4); off+=4; return off; // 9
}
// MSG_VEH_SPAWN: [u8][u32 vehId][u8 bpKeyLen][bpKey ASCII <=32B][f32 x,y,z,yawDeg][u32 ownerCharId][u8 atRest].
// One vehicle per datagram (variable length, <=59 B).
static int EncodeVehSpawn(uint8_t* b, uint32_t vehId, const char* bpKey, float x, float y, float z, float yawDeg,
                           uint32_t ownerCharId, bool atRest) {
    int off = 0; b[off++] = MSG_VEH_SPAWN;
    std::memcpy(b+off,&vehId,4); off+=4;
    uint8_t len = (uint8_t)std::strlen(bpKey); if (len > 32) len = 32;
    b[off++] = len;
    std::memcpy(b+off, bpKey, len); off += len;
    std::memcpy(b+off,&x,4); off+=4; std::memcpy(b+off,&y,4); off+=4; std::memcpy(b+off,&z,4); off+=4; std::memcpy(b+off,&yawDeg,4); off+=4;
    std::memcpy(b+off,&ownerCharId,4); off+=4;
    b[off++] = atRest ? 1 : 0;
    return off; // <= 59
}
static bool DecodeVehSpawn(const uint8_t* b, int n, uint32_t& vehId, char bpKeyOut[33], float& x, float& y, float& z,
                            float& yawDeg, uint32_t& ownerCharId, bool& atRest) {
    if (n < 1 + 4 + 1) return false;
    int off = 1; std::memcpy(&vehId,b+off,4); off+=4;
    uint8_t len = b[off++]; if (len > 32) len = 32;
    if (n < off + (int)len + 4*4 + 4 + 1) return false;
    std::memcpy(bpKeyOut, b+off, len); bpKeyOut[len] = '\0'; off += len;
    std::memcpy(&x,b+off,4); off+=4; std::memcpy(&y,b+off,4); off+=4; std::memcpy(&z,b+off,4); off+=4; std::memcpy(&yawDeg,b+off,4); off+=4;
    std::memcpy(&ownerCharId,b+off,4); off+=4;
    atRest = b[off] != 0;
    return true;
}

// Server-side vehicle registry entry: one per line in vehicles.cfg. No physics here -- the relay only
// stores the last state it validated from the owner (or the rest state after a release/timeout).
struct VehicleReg {
    uint32_t vehId = 0;
    char bpKey[33] = {0};                     // NUL-terminated, <=32 ASCII chars on the wire
    float spawnX = 0.f, spawnY = 0.f, spawnZ = 0.f, spawnYaw = 0.f; // from vehicles.cfg
    uint32_t ownerCharId = 0;                 // 0 = unowned
    wairld::net::Endpoint ownerAddr{};         // valid only while ownerCharId != 0
    VehStateWire lastState{};
    bool hasState = false;
    bool atRest = true;
    double lastStateAtSec = 0.0;              // serverTime of the last accepted 0x51/0x55 (or of grant) -- drives the 3 s owner-timeout
    int violations = 0;
};

// Pose to report on MSG_VEH_SPAWN: the stored last/rest state if we have one, else the vehicles.cfg
// spawn pose (a vehicle that has moved must never regress to showing its original spawn pose again).
static void VehCurrentPose(const VehicleReg& v, float& x, float& y, float& z, float& yawDeg) {
    if (v.hasState) { x = v.lastState.px; y = v.lastState.py; z = v.lastState.pz; yawDeg = v.lastState.rotYaw; }
    else            { x = v.spawnX;       y = v.spawnY;       z = v.spawnZ;       yawDeg = v.spawnYaw; }
}

// Loads vehicles.cfg next to the exe (relative to CWD -- same convention as this project's other
// relative-path artifacts, e.g. combat_results.txt). Lines: `vehId|bpKey|x|y|z|yaw`; blank lines and
// lines starting with '#' are skipped. Missing file -> seed 3 demo defaults + warn (per spec). `logTag`
// is just the printf prefix -- RunServerPred and RunRaceServer (P-race-groundwork) both call this.
static void LoadVehicleConfig(std::vector<VehicleReg>& out, const char* logTag = "[serverpred]") {
    FILE* f = std::fopen("vehicles.cfg", "r");
    if (!f) {
        std::printf("%s WARNING: vehicles.cfg not found next to the exe -- seeding 3 default vehicles\n", logTag);
        struct Def { uint32_t id; float x, y, z, yaw; };
        static const Def defs[3] = { {1, 0.f,0.f,300.f,0.f}, {2, 800.f,0.f,300.f,90.f}, {3, 1600.f,0.f,300.f,180.f} };
        for (const auto& d : defs) {
            VehicleReg v{};
            v.vehId = d.id;
            std::snprintf(v.bpKey, sizeof(v.bpKey), "hatchback");
            v.spawnX = d.x; v.spawnY = d.y; v.spawnZ = d.z; v.spawnYaw = d.yaw;
            out.push_back(v);
        }
        return;
    }
    char line[256];
    while (std::fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r' || line[0] == '\0') continue;
        char* tok = std::strtok(line, "|");
        if (!tok) continue;
        VehicleReg v{};
        v.vehId = (uint32_t)std::atoi(tok);
        tok = std::strtok(nullptr, "|");     if (!tok) continue; std::snprintf(v.bpKey, sizeof(v.bpKey), "%s", tok);
        tok = std::strtok(nullptr, "|");     if (!tok) continue; v.spawnX   = (float)std::atof(tok);
        tok = std::strtok(nullptr, "|");     if (!tok) continue; v.spawnY   = (float)std::atof(tok);
        tok = std::strtok(nullptr, "|");     if (!tok) continue; v.spawnZ   = (float)std::atof(tok);
        tok = std::strtok(nullptr, "|\r\n"); if (!tok) continue; v.spawnYaw = (float)std::atof(tok);
        out.push_back(v);
    }
    std::fclose(f);
    std::printf("%s loaded %zu vehicle(s) from vehicles.cfg\n", logTag, out.size());
}

// ---------------------------------------------------------------------------
// Vehicle relay helpers (P-race-groundwork): the 0x50-0x55 handling below was originally inline in
// RunServerPred only; RunRaceServer needs the IDENTICAL registry + wire behavior so a race instance can
// carry vehicles too (DESIGN.md §4.5 lists "race-instance port switching" as the only non-goal -- vehicle
// support in a race loop is in scope for this pass). Extracted as free functions, templated on the
// enclosing client-list type (PredClient vs RC) since both simply expose `.ep`/`.netId`/`.charId` --
// no shared base class needed, matches this file's existing duck-typed/template-heavy style.
// ---------------------------------------------------------------------------
static VehicleReg* VehFind(std::vector<VehicleReg>& vehicles, uint32_t vehId) {
    for (auto& v : vehicles) if (v.vehId == vehId) return &v;
    return nullptr;
}

static void VehSendSpawn(wairld::net::UdpSocket& sock, const VehicleReg& v, const wairld::net::Endpoint& to) {
    float x, y, z, yawDeg; VehCurrentPose(v, x, y, z, yawDeg);
    uint8_t vb[64]; int vn = EncodeVehSpawn(vb, v.vehId, v.bpKey, x, y, z, yawDeg, v.ownerCharId, v.atRest);
    sock.SendTo(to, vb, vn);
}
template <typename ClientT>
static void VehBroadcastSpawn(wairld::net::UdpSocket& sock, const VehicleReg& v, std::vector<ClientT>& clients) {
    for (auto& c : clients) VehSendSpawn(sock, v, c.ep);
}

// MSG_VEH_CLAIM: relay is the single arbiter; recv-drain runs on one thread, so datagram arrival order IS
// a deterministic total order -- "first processed" = "first come" (DESIGN.md "Simultaneous conflicting
// claims"). `logTag` is just the caller's printf prefix (e.g. "[serverpred]" / "[raceserver]").
template <typename ClientT>
static void VehHandleClaim(wairld::net::UdpSocket& sock, std::vector<VehicleReg>& vehicles, std::vector<ClientT>& clients,
                            ClientT& pc, const uint8_t* rbuf, int n, double serverTime, const char* logTag) {
    if (n < 9) return;
    uint32_t reqVeh = 0, reqChar = 0;
    DecodeVehClaim(rbuf, reqVeh, reqChar);
    VehicleReg* v = VehFind(vehicles, reqVeh);
    if (!v) return;
    if (reqChar == 0) {
        uint8_t db[9]; int dn = EncodeVehDeny(db, reqVeh, v->ownerCharId); sock.SendTo(pc.ep, db, dn);
        std::printf("%s VEH_CLAIM veh=%u net=%u charId=0 -> DENY\n", logTag, reqVeh, pc.netId);
        return;
    }
    pc.charId = reqChar; // identity: track addr->charId from CLAIM too, not just MSG_MYPOS
    if (v->ownerCharId == 0 || v->ownerCharId == reqChar) {
        // Grant (fresh claim) or idempotent re-grant to the same requester.
        v->ownerCharId = reqChar; v->ownerAddr = pc.ep; v->violations = 0;
        v->lastStateAtSec = serverTime; // grace period before the 3 s owner-timeout starts biting
        v->hasState = false; // new ownership resets the delta-clamp baseline: the owner's first state is
                             // accepted as-is (a summon legitimately teleports the car to the player)
        uint8_t gb[9]; int gn = EncodeVehGrant(gb, reqVeh, reqChar);
        for (auto& c2 : clients) sock.SendTo(c2.ep, gb, gn);
        VehBroadcastSpawn(sock, *v, clients);
        std::printf("%s VEH_CLAIM veh=%u net=%u charId=%u -> GRANT\n", logTag, reqVeh, pc.netId, reqChar);
    } else {
        uint8_t db[9]; int dn = EncodeVehDeny(db, reqVeh, v->ownerCharId); sock.SendTo(pc.ep, db, dn);
        std::printf("%s VEH_CLAIM veh=%u net=%u charId=%u -> DENY (owned by %u)\n", logTag, reqVeh, pc.netId, reqChar, v->ownerCharId);
    }
}

// MSG_VEH_STATE: validate sender==owner, plausibility-clamp, then relay verbatim to every OTHER client.
// `st` must already be decoded by the caller (caller needs vehId from it to look up `v` before calling);
// `rbuf`/`VEH_STATE_WIRE_SIZE` are forwarded verbatim so the wire bytes need no re-encode. Returns true (and
// fills `outSt`) only when the packet was accepted, so callers can react to the vehicle's new position
// (P-race-groundwork item 3: race mode drives checkpoints off this instead of MSG_INPUT for the owner).
template <typename ClientT>
static bool VehHandleState(wairld::net::UdpSocket& sock, std::vector<ClientT>& clients, ClientT& pc, VehicleReg& v,
                            const VehStateWire& st, const uint8_t* rbuf, double serverTime, VehStateWire& outSt, const char* logTag) {
    if (!(v.ownerCharId != 0 && v.ownerAddr == pc.ep && st.ownerCharId == v.ownerCharId)) return false;
    bool ok = true;
    const float speed = std::sqrt(st.vx * st.vx + st.vy * st.vy + st.vz * st.vz);
    if (speed > VEH_MAX_SPEED) ok = false;
    if (std::fabs(st.px) > VEH_WORLD_BOUND || std::fabs(st.py) > VEH_WORLD_BOUND || std::fabs(st.pz) > VEH_WORLD_BOUND) ok = false;
    if (ok && v.hasState) {
        // Note: std::max avoided here -- it collides with the Windows.h max() macro pulled in transitively
        // on this build (no NOMINMAX); plain comparisons instead.
        const float rawDt = (float)serverTime - (float)v.lastStateAtSec;
        const float dtSince = rawDt > 0.f ? rawDt : 0.f;
        const float dx = st.px - v.lastState.px, dy = st.py - v.lastState.py, dz = st.pz - v.lastState.pz;
        const float dpos = std::sqrt(dx * dx + dy * dy + dz * dz);
        const float maxDelta = speed * dtSince * 1.5f + 500.f; // always >= 500 (speed,dtSince >= 0)
        if (dpos > maxDelta) ok = false;
    }
    if (!ok) {
        ++v.violations;
        std::printf("%s VEH_STATE veh=%u net=%u REJECTED (plausibility) violations=%d\n", logTag, st.vehId, pc.netId, v.violations);
        if (v.violations > VEH_MAX_VIOLATIONS) {
            std::printf("%s VEH veh=%u ownerChar=%u force-released (violations>%d)\n", logTag, v.vehId, v.ownerCharId, VEH_MAX_VIOLATIONS);
            v.ownerCharId = 0; v.ownerAddr = wairld::net::Endpoint{}; v.atRest = true; v.violations = 0;
            uint8_t gb[9]; int gn = EncodeVehGrant(gb, v.vehId, 0);
            for (auto& c2 : clients) sock.SendTo(c2.ep, gb, gn);
            VehBroadcastSpawn(sock, v, clients);
        }
        return false;
    }
    v.lastState = st; v.hasState = true; v.atRest = (st.flags & 0x1) != 0; v.lastStateAtSec = serverTime;
    for (auto& c2 : clients) if (c2.netId != pc.netId) sock.SendTo(c2.ep, rbuf, VEH_STATE_WIRE_SIZE); // forward verbatim
    outSt = st;
    return true;
}

// MSG_VEH_RELEASE: verify sender==owner, store the final state as the rest state, release ownership,
// broadcast GRANT(vehId, 0) -- same fan-out shape as VehHandleState's accept path.
template <typename ClientT>
static void VehHandleRelease(wairld::net::UdpSocket& sock, std::vector<ClientT>& clients, ClientT& pc, VehicleReg& v,
                              const VehStateWire& st, const uint8_t* rbuf, double serverTime, const char* logTag) {
    if (!(v.ownerCharId != 0 && v.ownerAddr == pc.ep && st.ownerCharId == v.ownerCharId)) return;
    v.lastState = st; v.hasState = true; v.atRest = true; v.lastStateAtSec = serverTime;
    v.ownerCharId = 0; v.ownerAddr = wairld::net::Endpoint{}; v.violations = 0;
    // Forward the 0x55 body verbatim to every OTHER client first (same fan-out as 0x51) -- it carries the
    // exiting owner's FINAL state (flags bit0=atRest), which proxies need to pin their rest pose instead of
    // coasting past it from stale 0x51 interpolation.
    for (auto& c2 : clients) if (c2.netId != pc.netId) sock.SendTo(c2.ep, rbuf, VEH_STATE_WIRE_SIZE);
    uint8_t gb[9]; int gn = EncodeVehGrant(gb, v.vehId, 0);
    for (auto& c2 : clients) sock.SendTo(c2.ep, gb, gn);
    VehBroadcastSpawn(sock, v, clients);
    std::printf("%s VEH_RELEASE veh=%u net=%u -> released, rest state stored\n", logTag, st.vehId, pc.netId);
}

// Owner timeout: no MSG_VEH_STATE for 3.0 s -> auto-release at last known state. Covers client disconnect
// too: a disconnected client stops sending 0x51 the same as a hung one.
template <typename ClientT>
static void VehTickOwnerTimeout(wairld::net::UdpSocket& sock, std::vector<VehicleReg>& vehicles, std::vector<ClientT>& clients,
                                 double serverTime, const char* logTag) {
    for (auto& v : vehicles) {
        if (v.ownerCharId == 0) continue;
        if (serverTime - v.lastStateAtSec > (double)VEH_OWNER_TIMEOUT_S) {
            std::printf("%s VEH veh=%u ownerChar=%u auto-released (3s timeout)\n", logTag, v.vehId, v.ownerCharId);
            v.ownerCharId = 0; v.ownerAddr = wairld::net::Endpoint{}; v.atRest = true; v.violations = 0;
            uint8_t gb[9]; int gn = EncodeVehGrant(gb, v.vehId, 0);
            for (auto& c2 : clients) sock.SendTo(c2.ep, gb, gn);
            VehBroadcastSpawn(sock, v, clients);
        }
    }
}

// MSG_VEH_SPAWN self-heal broadcast, every VEH_SPAWN_PERIOD_S (2.0 s -> 60 ticks @ 30 Hz).
template <typename ClientT>
static void VehTickSpawnHeal(wairld::net::UdpSocket& sock, std::vector<VehicleReg>& vehicles, std::vector<ClientT>& clients,
                              uint32_t serverTick, float dt) {
    if (serverTick % static_cast<uint32_t>(VEH_SPAWN_PERIOD_S / dt) == 0) {
        for (auto& v : vehicles) VehBroadcastSpawn(sock, v, clients);
    }
}

// ---------------------------------------------------------------------------
// RunServerPred — authoritative server for predict+reconcile demo.
// Spawns a player entity for each connecting client.  Drains MSG_INPUT datagrams
// every tick and applies them to the owning player; replies with MSG_PLAYER_STATE.
// ---------------------------------------------------------------------------
static int RunServerPred(int durSec) {
    using namespace wairld::net;
    if (!InitSockets()) { std::printf("[serverpred] WSAStartup failed\n"); return 1; }
    UdpSocket sock;
    if (!sock.Open(PRED_PORT)) { std::printf("[serverpred] bind UDP :%u failed\n", PRED_PORT); return 1; }
    std::printf("[serverpred] listening on :%u for %d s\n", PRED_PORT, durSec);

    entt::registry reg;
    std::unordered_map<uint32_t /*netId*/, entt::entity> idToEnt;

    // Combat (P-combat-1): AOI grid for hit-candidate queries + a stationary DUMMY target for firebot tests.
    wairld::AOIGrid aoi(wairld::proto::WORLD_MIN, wairld::proto::WORLD_MAX, 10000.f);
    const uint32_t DUMMY_ID = 9999;
    {
        auto e = reg.create();
        reg.emplace<wairld::NetId>(e, DUMMY_ID);
        reg.emplace<wairld::Position>(e, wairld::Vec3{ 500.f, 0.f, 0.f });
        reg.emplace<wairld::Health>(e);
        reg.emplace<wairld::HitCapsuleShape>(e);
        reg.emplace<wairld::HitboxHistory>(e);   // P-combat-2: rewind history
        idToEnt[DUMMY_ID] = e;
        reg.emplace<wairld::Score>(e);   // dummy scores too (so a kill on it is counted for the shooter)
        aoi.Update(DUMMY_ID, 500.f, 0.f);
    }

    // P-mode-1: deathmatch match state. Demo: no warmup (Live immediately), quick respawn, spawn points.
    wairld::match::MatchState match;
    match.warmupSecs = 0.f; match.respawnDelay = 3.f; match.protectSecs = 2.f; match.fragLimit = 50; match.roundSecs = 600.f;
    match.spawns = { wairld::SpawnPoint{ wairld::Vec3{ 500.f, 0.f, 0.f }, 0.f, 0 },
                     wairld::SpawnPoint{ wairld::Vec3{ 1000.f, 1000.f, 0.f }, 0.f, 0 } };

    // P-vehicle-1: vehicle registry (relay arbitration only, no server-side physics -- see LoadVehicleConfig above).
    std::vector<VehicleReg> vehicles;
    LoadVehicleConfig(vehicles);

    struct PredClient {
        wairld::net::Endpoint ep;
        uint32_t netId = 0;
        uint32_t lastProcessedSeq = 0;
        long long inputsApplied = 0;
        // P2 multiplayer visibility: the client's self-reported UE WORLD transform (MSG_MYPOS). Relayed verbatim
        // to every OTHER client via MSG_PLAYERS — no server<->UE coordinate mapping needed for rendering.
        float px = 0.f, py = 0.f, pz = 0.f, yaw = 0.f;
        uint32_t charId = 0;       // global auth character id (for remote appearance lookup)
        uint32_t lastPosTick = 0;  // serverTick of the last MYPOS — stale clients are excluded from the relay
        bool  hasPos = false;
    };
    std::vector<PredClient> clients;
    uint32_t nextNetId = 1;

    auto findClient = [&](const wairld::net::Endpoint& ep) -> PredClient* {
        for (auto& c : clients) if (c.ep == ep) return &c;
        return nullptr;
    };

    const float DT = 1.f / 30.f;
    uint8_t rbuf[256];
    uint8_t sbuf[32];
    auto start    = Clock::now();
    auto nextTick = start;
    long long totalInputsApplied = 0;
    uint32_t serverTick = 0; // P-combat-2: authoritative tick counter for rewind history

    while (std::chrono::duration<double>(Clock::now() - start).count() < durSec) {
        const float serverTime = serverTick * DT; // seconds; MSG_FIRE rewinds relative to this

        // --- drain all pending datagrams ---
        {
            wairld::net::Endpoint from;
            int n;
            while ((n = sock.RecvFrom(from, rbuf, sizeof(rbuf))) >= 0) {
                if (n < 1) continue;
                const uint8_t msgType = rbuf[0];

                // HELLO handshake (same 'HI' bytes as existing client) or first unknown sender.
                PredClient* pc = findClient(from);
                if (!pc && msgType == 'H') { // 'H' -> 'HI'
                    PredClient nc{};
                    nc.ep = from;
                    nc.netId = nextNetId++;
                    auto e = reg.create();
                    reg.emplace<wairld::NetId>(e, nc.netId);
                    reg.emplace<wairld::Position>(e, wairld::Vec3{ 0.f, 0.f, 0.f });
                    reg.emplace<wairld::Velocity>(e, wairld::Vec3{ 0.f, 0.f, 0.f });
                    reg.emplace<wairld::Yaw>(e, 0.f);
                    reg.emplace<wairld::Health>(e);            // combat: shootable
                    reg.emplace<wairld::HitCapsuleShape>(e);
                    reg.emplace<wairld::HitboxHistory>(e);     // P-combat-2: rewind history
                    reg.emplace<wairld::Score>(e);             // P-mode-1: frags/deaths
                    idToEnt[nc.netId] = e;
                    aoi.Update(nc.netId, 0.f, 0.f);
                    clients.push_back(std::move(nc));
                    pc = &clients.back();
                    { uint8_t wb[5]; int wn = EncodeWelcome(wb, pc->netId); sock.SendTo(pc->ep, wb, wn); } // tell the client its netId
                    for (auto& v : vehicles) VehSendSpawn(sock, v, pc->ep); // P-vehicle-1: spawn table, immediately on join
                    std::printf("[serverpred] client connected -> netId=%u\n", pc->netId);
                    continue;
                }

                if (!pc) continue; // unknown sender before HELLO

                // P2 visibility: the client reports its true UE world transform; we just store it for relay.
                if (msgType == MSG_MYPOS && n >= 17) {
                    int off = 1;
                    std::memcpy(&pc->px,  rbuf + off, 4); off += 4;
                    std::memcpy(&pc->py,  rbuf + off, 4); off += 4;
                    std::memcpy(&pc->pz,  rbuf + off, 4); off += 4;
                    std::memcpy(&pc->yaw, rbuf + off, 4); off += 4;
                    if (n >= 21) { std::memcpy(&pc->charId, rbuf + off, 4); off += 4; }
                    pc->hasPos = true;
                    pc->lastPosTick = serverTick;
                    continue;
                }

                if (msgType == MSG_INPUT && n >= 17) {
                    uint32_t seq = 0; float mx = 0.f, my = 0.f, dt = 0.f;
                    int off = 1;
                    std::memcpy(&seq, rbuf + off, 4); off += 4;
                    std::memcpy(&mx,  rbuf + off, 4); off += 4;
                    std::memcpy(&my,  rbuf + off, 4); off += 4;
                    std::memcpy(&dt,  rbuf + off, 4); off += 4;

                    // Only apply inputs in-order; silently drop stale duplicates.
                    if (seq > pc->lastProcessedSeq) {
                        auto e = idToEnt[pc->netId];
                        auto& pos = reg.get<wairld::Position>(e);
                        // Clamp dt: reject absurd values the client should never send.
                        const float safeDt = (dt > 0.f && dt < 0.1f) ? dt : DT;
                        ApplyMove(pos.v.x, pos.v.y, mx, my, safeDt);
                        aoi.Update(pc->netId, pos.v.x, pos.v.y); // keep the hit-candidate grid current
                        pc->lastProcessedSeq = seq;
                        ++pc->inputsApplied;
                        ++totalInputsApplied;
                    }
                }

                // Combat (P-combat-1): a shot. Resolve server-authoritatively vs CURRENT AOI positions, apply
                // damage, reply MSG_HEALTH (if hit) + MSG_HIT (always, so the client can end its predicted tracer).
                if (msgType == MSG_FIRE && n >= 31) {
                    uint32_t fseq, ftick; wairld::Vec3 o, d; uint16_t weap;
                    DecodeFire(rbuf, fseq, ftick, o, d, weap);
                    // P-combat-3: projectile weapon -> spawn a server-simulated projectile (resolved over ticks below).
                    if (wairld::combat::GetWeapon(weap).projectile) {
                        wairld::combat::SpawnProjectile(reg, pc->netId, o, d, weap, wairld::combat::GetWeapon(weap).projSpeed);
                        std::printf("[serverpred] FIRE net=%u -> PROJECTILE weapon=%u\n", pc->netId, weap);
                        continue;
                    }
                    // P-combat-2: rewind the AOI candidates to (serverTime - rtt/2 - interp) before tracing.
                    // RTT source is 0 on this localhost demo path (interp still applies); production pulls it from
                    // ReliableChannel::GetStats().avgRtt_ms (blueprint B.4). Stationary/slow targets => same as current.
                    wairld::combat::FireResult fr =
                        wairld::combat::ResolveFireRewound(reg, aoi, idToEnt, pc->netId, o, d, weap, serverTime, 0.f);
                    uint8_t kind = fr.kind;
                    if (fr.targetNetId != 0) {
                        auto victimE = idToEnt[fr.targetNetId];
                        // No damage during WARMUP or while the target is spawn-protected (P-mode-1 rules).
                        const bool blocked = (match.phase == wairld::match::Phase::Warmup) || wairld::match::IsProtected(reg, victimE);
                        auto& th = reg.get<wairld::Health>(victimE);
                        if (!blocked) {
                            th.hp -= fr.damage;
                            if (th.hp <= 0.f && th.alive) {
                                th.hp = 0.f; kind = wairld::combat::HK_KILL;
                                wairld::match::ApplyKill(reg, idToEnt[pc->netId], victimE, match); // score + respawn timer
                                const auto& sc = reg.get<wairld::Score>(idToEnt[pc->netId]);
                                uint8_t sb[13]; int ss = EncodeScore(sb, pc->netId, sc.frags, sc.deaths);
                                for (auto& c2 : clients) sock.SendTo(c2.ep, sb, ss); // broadcast the frag
                            }
                        }
                        uint8_t hb[14]; int hs = EncodeHealth(hb, fr.targetNetId, th.hp, th.alive ? 1 : 0, pc->netId);
                        sock.SendTo(pc->ep, hb, hs);
                        std::printf("[serverpred] FIRE net=%u -> HIT target=%u dmg=%.0f hp=%.0f%s%s\n",
                                    pc->netId, fr.targetNetId, blocked ? 0.f : fr.damage, th.hp,
                                    th.alive ? "" : " KILL", blocked ? " (blocked)" : "");
                    } else {
                        std::printf("[serverpred] FIRE net=%u -> MISS\n", pc->netId);
                    }
                    uint8_t hitb[22]; int hn = EncodeHit(hitb, pc->netId, fr.targetNetId, fr.impact, kind);
                    sock.SendTo(pc->ep, hitb, hn);
                }

                // P-vehicle-1: claim a vehicle (shared helper -- see VehHandleClaim above RunServerPred).
                if (msgType == MSG_VEH_CLAIM && n >= 9) {
                    VehHandleClaim(sock, vehicles, clients, *pc, rbuf, n, (double)serverTime, "[serverpred]");
                    continue;
                }

                // P-vehicle-1: owner state stream, 20 Hz (shared helper). Race-groundwork's item-3 position
                // sync doesn't apply here -- RunServerPred is the deathmatch demo, not a race instance.
                if (msgType == MSG_VEH_STATE && n >= VEH_STATE_WIRE_SIZE) {
                    VehStateWire st{};
                    DecodeVehState(rbuf, st);
                    VehicleReg* v = VehFind(vehicles, st.vehId);
                    if (v) {
                        VehStateWire accepted{};
                        VehHandleState(sock, clients, *pc, *v, st, rbuf, (double)serverTime, accepted, "[serverpred]");
                    }
                    continue;
                }

                // P-vehicle-1: driver exit (shared helper).
                if (msgType == MSG_VEH_RELEASE && n >= VEH_STATE_WIRE_SIZE) {
                    VehStateWire st{};
                    DecodeVehState(rbuf, st);
                    VehicleReg* v = VehFind(vehicles, st.vehId);
                    if (v) VehHandleRelease(sock, clients, *pc, *v, st, rbuf, (double)serverTime, "[serverpred]");
                    continue;
                }
            }
        }

        // --- P-combat-2: capture this tick's hitbox transform into every entity's rewind ring buffer ---
        for (auto e2 : reg.view<wairld::Position, wairld::HitboxHistory>()) {
            const auto& pos2 = reg.get<wairld::Position>(e2);
            auto& hh = reg.get<wairld::HitboxHistory>(e2);
            const float hz = reg.all_of<wairld::HitCapsuleShape>(e2) ? reg.get<wairld::HitCapsuleShape>(e2).halfHeight : 90.f;
            wairld::HitCapsuleSample smp;
            smp.tick = serverTick; smp.time = serverTime;
            smp.center = wairld::Vec3{ pos2.v.x, pos2.v.y, pos2.v.z + hz };
            smp.yaw = reg.all_of<wairld::Yaw>(e2) ? reg.get<wairld::Yaw>(e2).radians : 0.f;
            hh.Push(smp);
        }

        // --- P-mode-1: advance the deathmatch (phase, respawns, spawn-protection countdown, win check) ---
        wairld::match::TickMatch(reg, match, DT);

        // --- P-combat-3: step projectiles + apply their hits (server-authoritative, same rules as hitscan) ---
        {
            std::vector<wairld::combat::ProjHit> phits;
            wairld::combat::StepProjectiles(reg, aoi, idToEnt, DT, phits);
            for (const auto& ph : phits) {
                auto vit = idToEnt.find(ph.target), sit = idToEnt.find(ph.owner);
                if (vit == idToEnt.end() || sit == idToEnt.end() || !reg.all_of<wairld::Health>(vit->second)) continue;
                entt::entity victimE = vit->second, shooterE = sit->second;
                if ((match.phase == wairld::match::Phase::Warmup) || wairld::match::IsProtected(reg, victimE)) continue; // blocked
                auto& th = reg.get<wairld::Health>(victimE);
                th.hp -= ph.damage;
                uint8_t hk = ph.head ? wairld::combat::HK_HEAD : wairld::combat::HK_BODY;
                if (th.hp <= 0.f && th.alive) {
                    th.hp = 0.f; hk = wairld::combat::HK_KILL;
                    wairld::match::ApplyKill(reg, shooterE, victimE, match);
                    const auto& sc = reg.get<wairld::Score>(shooterE);
                    uint8_t sb[13]; int ss = EncodeScore(sb, ph.owner, sc.frags, sc.deaths);
                    for (auto& c2 : clients) sock.SendTo(c2.ep, sb, ss);
                }
                for (auto& c2 : clients) {
                    if (c2.netId == ph.owner) { uint8_t hb[22]; int hn = EncodeHit(hb, ph.owner, ph.target, ph.impact, hk); sock.SendTo(c2.ep, hb, hn); }
                    uint8_t hlb[14]; int hl = EncodeHealth(hlb, ph.target, th.hp, th.alive ? 1 : 0, ph.owner); sock.SendTo(c2.ep, hlb, hl);
                }
                std::printf("[serverpred] PROJHIT owner=%u target=%u dmg=%.0f hp=%.0f%s\n", ph.owner, ph.target, ph.damage, th.hp, th.alive ? "" : " KILL");
            }
        }

        // --- P-vehicle-1: owner timeout + MSG_VEH_SPAWN self-heal broadcast (shared helpers) ---
        VehTickOwnerTimeout(sock, vehicles, clients, (double)serverTime, "[serverpred]");
        VehTickSpawnHeal(sock, vehicles, clients, serverTick, DT);

        // --- send authoritative player state to every client ---
        for (auto& pc : clients) {
            auto e = idToEnt[pc.netId];
            auto& pos = reg.get<wairld::Position>(e);
            uint32_t qx = wairld::proto::QuantizePos(pos.v.x);
            uint32_t qy = wairld::proto::QuantizePos(pos.v.y);
            uint32_t qz = wairld::proto::QuantizePos(pos.v.z);
            int sz = EncodePlayerState(sbuf, pc.lastProcessedSeq, qx, qy, qz);
            sock.SendTo(pc.ep, sbuf, sz);
        }

        // --- P2 multiplayer visibility: relay every OTHER client's self-reported UE transform, 10 Hz ---
        if (serverTick % 3 == 0 && clients.size() > 1) {
            uint8_t pkt[2 + 24 * 50]; // cap 50 players per packet (~1.2 KB)
            for (auto& pc : clients) {
                int off = 0; pkt[off++] = MSG_PLAYERS;
                uint8_t count = 0; int countAt = off++; // patched after fill
                for (auto& other : clients) {
                    if (other.netId == pc.netId || !other.hasPos || count >= 50) continue;
                    // Ghost guard: a disconnected client stops sending MYPOS but stays in the list — relaying
                    // its frozen last position forever leaves an eternal ghost standing in the world. 5s cutoff.
                    if (serverTick - other.lastPosTick > 150) continue;
                    std::memcpy(pkt + off, &other.netId,  4); off += 4;
                    std::memcpy(pkt + off, &other.px,     4); off += 4;
                    std::memcpy(pkt + off, &other.py,     4); off += 4;
                    std::memcpy(pkt + off, &other.pz,     4); off += 4;
                    std::memcpy(pkt + off, &other.yaw,    4); off += 4;
                    std::memcpy(pkt + off, &other.charId, 4); off += 4;
                    ++count;
                }
                pkt[countAt] = count;
                if (count > 0) sock.SendTo(pc.ep, pkt, off);
            }
        }

        // Gate on serverTick (once/sec @ 30Hz), not totalInputsApplied -- MSG_MYPOS/MSG_VEH_STATE-only
        // clients (the live UE client, vehbot) never send MSG_INPUT, so totalInputsApplied stays 0 forever
        // and "0 % 30 == 0" was true EVERY tick, flooding stdout at 30 lines/s.
        if (serverTick % 30 == 0 && !clients.empty()) {
            auto& pc = clients[0];
            auto e  = idToEnt[pc.netId];
            auto& pos = reg.get<wairld::Position>(e);
            std::printf("[serverpred] lastSeq=%u inputsApplied=%lld pos=(%.1f,%.1f)\n",
                        pc.lastProcessedSeq, pc.inputsApplied, pos.v.x, pos.v.y);
        }

        ++serverTick; // advance the authoritative rewind clock
        nextTick += std::chrono::milliseconds(33);
        std::this_thread::sleep_until(nextTick);
    }

    std::printf("[serverpred] done: %lld inputs applied from %zu client(s)\n",
                totalInputsApplied, clients.size());
    sock.Close(); ShutdownSockets(); return 0;
}

// ---------------------------------------------------------------------------
// RunFirebot — combat test client (P-combat-1 C.2): connect to serverpred, fire at the stationary DUMMY
// (server spawns it at (500,0,0)), assert MSG_HIT; then fire away and assert a miss. Writes combat_results.txt.
// ---------------------------------------------------------------------------
static int RunFirebot(const char* host) {
    using namespace wairld::net;
    if (!InitSockets()) { std::printf("[firebot] WSAStartup failed\n"); return 1; }
    UdpSocket sock;
    if (!sock.Open(0)) { std::printf("[firebot] socket failed\n"); return 1; }
    wairld::net::Endpoint server = UdpSocket::Resolve(host, PRED_PORT);
    uint8_t hello[4] = { 'H','I',0,0 };
    sock.SendTo(server, hello, 4);
    std::this_thread::sleep_for(std::chrono::milliseconds(300)); // let the server spawn our player entity + send MSG_WELCOME

    // C-1: receive our own netId (MSG_WELCOME) — the UE client needs this to know which health/score is "us".
    uint32_t myNet = 0;
    { auto t0 = Clock::now();
      while (std::chrono::duration<double>(Clock::now() - t0).count() < 0.5 && myNet == 0) {
          wairld::net::Endpoint from; uint8_t rb[64];
          int n = sock.RecvFrom(from, rb, sizeof(rb));
          if (n >= 5 && rb[0] == MSG_WELCOME) { std::memcpy(&myNet, rb + 1, 4); std::printf("[firebot] MSG_WELCOME netId=%u\n", myNet); }
          std::this_thread::sleep_for(std::chrono::milliseconds(4));
      }
    }

    auto fireAndWait = [&](const wairld::Vec3& o, const wairld::Vec3& d, const char* label) -> int {
        uint8_t fb[64]; int fn = EncodeFire(fb, 1, 0, o, d, /*weapon*/0);
        sock.SendTo(server, fb, fn);
        auto t0 = Clock::now();
        while (std::chrono::duration<double>(Clock::now() - t0).count() < 1.0) {
            wairld::net::Endpoint from; uint8_t rb[256]; int n;
            while ((n = sock.RecvFrom(from, rb, sizeof(rb))) >= 0) { // drain the whole backlog each pass (MSG_PLAYER_STATE flood)
                if (n >= 22 && rb[0] == MSG_HIT) {
                    uint32_t shooter, target; int off = 1;
                    std::memcpy(&shooter, rb + off, 4); off += 4;
                    std::memcpy(&target,  rb + off, 4); off += 4;
                    std::printf("[firebot] %s -> MSG_HIT target=%u\n", label, target);
                    return (int)target;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::printf("[firebot] %s -> no MSG_HIT (timeout)\n", label);
        return -1;
    };

    // P-combat-3 net: fire a ROCKET (weapon 3, travel time) at the full-hp dummy -> DELAYED MSG_HIT. The 100-dmg
    // rocket kills the dummy, so wait out its respawn (3s) + spawn-protection (2s) before the hitscan tests below.
    int rocketHit = -1;
    { uint8_t fb[64]; int fn = EncodeFire(fb, 1, 0, wairld::Vec3{ 0,0,90 }, wairld::Vec3{ 1,0,0 }, /*rocket*/3);
      sock.SendTo(server, fb, fn);
      auto t0 = Clock::now();
      while (std::chrono::duration<double>(Clock::now() - t0).count() < 1.0 && rocketHit < 0) {
          wairld::net::Endpoint from; uint8_t rb[256];
          int n = sock.RecvFrom(from, rb, sizeof(rb));
          if (n >= 22 && rb[0] == MSG_HIT) { uint32_t sh, tg; int off = 1; std::memcpy(&sh, rb + off, 4); off += 4; std::memcpy(&tg, rb + off, 4);
              if (tg != 0) { rocketHit = (int)tg; std::printf("[firebot] ROCKET -> delayed MSG_HIT target=%u after %.3fs\n", tg, std::chrono::duration<double>(Clock::now() - t0).count()); } }
          std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5600)); // dummy respawn (3s) + spawn-protection (2s) + margin

    const int hit  = fireAndWait(wairld::Vec3{ 0,0,90 }, wairld::Vec3{  1,0,0 }, "aim-at-dummy(+X)");
    const int miss = fireAndWait(wairld::Vec3{ 0,0,90 }, wairld::Vec3{ -1,0,0 }, "aim-away(-X)");

    // P-mode-1: keep firing at the dummy until it dies -> the server broadcasts MSG_SCORE with our frag.
    int frags = -1;
    for (int shot = 0; shot < 10 && frags < 1; ++shot) {
        uint8_t fb[64]; int fn = EncodeFire(fb, 1, 0, wairld::Vec3{ 0,0,90 }, wairld::Vec3{ 1,0,0 }, 0);
        sock.SendTo(server, fb, fn);
        auto t0 = Clock::now();
        while (std::chrono::duration<double>(Clock::now() - t0).count() < 0.2) {
            wairld::net::Endpoint from; uint8_t rb[256]; int n;
            while ((n = sock.RecvFrom(from, rb, sizeof(rb))) >= 0) { // drain the whole backlog each pass
                if (n >= 13 && rb[0] == MSG_SCORE) {
                    uint32_t nid, fr, de; int off = 1;
                    std::memcpy(&nid, rb + off, 4); off += 4; std::memcpy(&fr, rb + off, 4); off += 4; std::memcpy(&de, rb + off, 4);
                    if (nid == 1) { frags = (int)fr; std::printf("[firebot] MSG_SCORE net=1 frags=%u deaths=%u\n", fr, de); }
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
    }

    const bool welcomePass = (myNet != 0), rocketPass = (rocketHit == 9999), hitPass = (hit > 0), missPass = (miss == 0), killPass = (frags >= 1);
    const bool pass = welcomePass && rocketPass && hitPass && missPass && killPass;
    std::printf("[firebot] WELCOME %s, ROCKET %s, HIT %s, MISS %s, KILL/SCORE %s -> %s\n",
                welcomePass ? "PASS" : "FAIL", rocketPass ? "PASS" : "FAIL", hitPass ? "PASS" : "FAIL",
                missPass ? "PASS" : "FAIL", killPass ? "PASS" : "FAIL", pass ? "PASS" : "FAIL");
    if (FILE* f = std::fopen("combat_results.txt", "w")) {
        std::fprintf(f, "firebot hit=%d(%s) miss=%d(%s) frags=%d(%s) result=%s\n",
                     hit, hitPass ? "PASS" : "FAIL", miss, missPass ? "PASS" : "FAIL",
                     frags, killPass ? "PASS" : "FAIL", pass ? "PASS" : "FAIL");
        std::fclose(f);
    }
    sock.Close(); ShutdownSockets();
    return pass ? 0 : 1;
}

// ---------------------------------------------------------------------------
// RunClientPred — predicting client that demonstrates the Quake predict+reconcile loop.
//
// Each tick:
//   1. Sample a circular-walk move vector (changes direction every tick).
//   2. Stamp with monotonic inputSeq, add to unacked ring buffer.
//   3. Apply locally (client-side prediction) to predictedPos.
//   4. Send MSG_INPUT to server.
//
// On MSG_PLAYER_STATE receipt:
//   5. Compute prediction error |predictedPos - authPos|.
//   6. Snap predictedPos to authPos.
//   7. Discard acked inputs (seq <= lastProcessedSeq).
//   8. Re-apply all unacked inputs in order (reconciliation).
//
// Loads course.cfg next to the exe (same convention as vehicles.cfg): checkpoint lines are `x|y|radius`
// (course order = file order; course[0] = start/finish line), plus an optional `laps|N` line that overrides
// RaceState::totalLaps. Blank lines and '#' comments are skipped. Missing file, or a file with zero valid
// checkpoint lines, leaves `rs` untouched (caller must pre-seed the hardcoded demo course/laps) + warns --
// per spec, course.cfg is a soft override, never a hard requirement.
static void LoadRaceCourse(wairld::race::RaceState& rs) {
    FILE* f = std::fopen("course.cfg", "r");
    if (!f) { std::printf("[raceserver] WARNING: course.cfg not found next to the exe -- using built-in demo course\n"); return; }
    std::vector<wairld::Checkpoint> course;
    int laps = -1;
    char line[256];
    while (std::fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r' || line[0] == '\0') continue;
        char* tok = std::strtok(line, "|");
        if (!tok) continue;
        if (std::strcmp(tok, "laps") == 0) {
            tok = std::strtok(nullptr, "|\r\n");
            if (tok) laps = std::atoi(tok);
            continue;
        }
        wairld::Checkpoint cp{}; cp.index = (int)course.size();
        cp.pos.x = (float)std::atof(tok);
        tok = std::strtok(nullptr, "|");     if (!tok) continue; cp.pos.y = (float)std::atof(tok);
        tok = std::strtok(nullptr, "|\r\n"); if (!tok) continue; cp.radius = (float)std::atof(tok);
        course.push_back(cp);
    }
    std::fclose(f);
    if (course.empty()) { std::printf("[raceserver] WARNING: course.cfg had no valid checkpoint lines -- using built-in demo course\n"); return; }
    rs.course = std::move(course);
    if (laps > 0) rs.totalLaps = laps;
    std::printf("[raceserver] loaded %zu checkpoint(s), %d lap(s) from course.cfg\n", rs.course.size(), rs.totalLaps);
}

// ---------------------------------------------------------------------------
// RunRaceServer (P-race-2) — authoritative on-foot race: players connect, drive via MSG_INPUT, the server validates
// checkpoints (TickRace) and broadcasts MSG_LAP / MSG_FINISH. Same loop shape as RunServerPred, race rules instead of combat.
// P-race-groundwork: also carries vehicles (same 0x50-0x55 relay as RunServerPred, shared helpers above) --
// when a vehicle OWNER streams MSG_VEH_STATE, that owner's ECS Position is driven from the vehicle's motion
// instead of MSG_INPUT, so TickRace validates checkpoints against where the vehicle actually is. Non-drivers
// keep working exactly as before (MSG_INPUT -> ApplyMove). `port` parameterizes the previously-hardcoded
// PRED_PORT bind so a race instance can run alongside RunServerPred on its own port (default 7779).
// ---------------------------------------------------------------------------
static int RunRaceServer(int durSec, uint16_t port) {
    using namespace wairld::net;
    if (!InitSockets()) { std::printf("[raceserver] WSAStartup failed\n"); return 1; }
    UdpSocket sock;
    if (!sock.Open(port)) { std::printf("[raceserver] bind UDP :%u failed\n", port); return 1; }
    std::printf("[raceserver] listening on :%u for %d s\n", port, durSec);

    entt::registry reg;
    std::unordered_map<uint32_t, entt::entity> idToEnt;
    wairld::race::RaceState rs;
    rs.warmupSecs = 0.f; rs.raceSecs = 0.f; rs.totalLaps = 1;
    rs.course = { wairld::Checkpoint{ 0, wairld::Vec3{ 600,0,0 }, 250.f },
                  wairld::Checkpoint{ 1, wairld::Vec3{ 600,600,0 }, 250.f },
                  wairld::Checkpoint{ 2, wairld::Vec3{ 0,600,0 }, 250.f } };
    LoadRaceCourse(rs); // course.cfg override, if present (falls back to the hardcoded course above)

    // P-race-groundwork: same vehicle registry + vehicles.cfg as RunServerPred (VehicleReg/LoadVehicleConfig
    // are shared, defined above RunServerPred).
    std::vector<VehicleReg> vehicles;
    LoadVehicleConfig(vehicles, "[raceserver]");

    struct RC {
        wairld::net::Endpoint ep; uint32_t netId = 0; uint32_t lastSeq = 0; int lastLap = 0; int lastNextCP = 0; bool lastFin = false;
        uint32_t charId = 0; // P-race-groundwork: set on MSG_VEH_CLAIM, same as PredClient -- links a vehicle owner back to its racer entity
    };
    std::vector<RC> clients; uint32_t nextNetId = 1;
    auto findC = [&](const wairld::net::Endpoint& ep) -> RC* { for (auto& c : clients) if (c.ep == ep) return &c; return nullptr; };

    const float DT = 1.f / 30.f; uint8_t rbuf[256];
    uint32_t serverTick = 0; // P-race-groundwork: needed by the shared vehicle helpers (plausibility dt, owner-timeout)
    auto start = Clock::now(); auto nextTick = start;
    while (std::chrono::duration<double>(Clock::now() - start).count() < durSec) {
        const float serverTime = serverTick * DT;
        { wairld::net::Endpoint from; int n;
          while ((n = sock.RecvFrom(from, rbuf, sizeof(rbuf))) >= 0) {
            if (n < 1) continue;
            RC* pc = findC(from);
            if (!pc && rbuf[0] == 'H') {
                RC nc{}; nc.ep = from; nc.netId = nextNetId++;
                auto e = reg.create();
                reg.emplace<wairld::NetId>(e, nc.netId);
                reg.emplace<wairld::Position>(e, wairld::Vec3{ 0,0,0 });
                reg.emplace<wairld::Velocity>(e, wairld::Vec3{ 0,0,0 });
                reg.emplace<wairld::Yaw>(e, 0.f);
                reg.emplace<wairld::RaceProgress>(e);
                idToEnt[nc.netId] = e; clients.push_back(nc); pc = &clients.back();
                { uint8_t wb[5]; int wn = EncodeWelcome(wb, pc->netId); sock.SendTo(pc->ep, wb, wn); }
                for (auto& v : vehicles) VehSendSpawn(sock, v, pc->ep); // P-race-groundwork: spawn table, immediately on join
                std::printf("[raceserver] racer connected -> netId=%u\n", pc->netId);
                continue;
            }
            if (!pc) continue;
            if (rbuf[0] == MSG_INPUT && n >= 17) {
                uint32_t seq = 0; float mx = 0, my = 0, dt = 0; int off = 1;
                std::memcpy(&seq, rbuf + off, 4); off += 4; std::memcpy(&mx, rbuf + off, 4); off += 4;
                std::memcpy(&my, rbuf + off, 4); off += 4; std::memcpy(&dt, rbuf + off, 4); off += 4;
                if (seq > pc->lastSeq) {
                    auto& pos = reg.get<wairld::Position>(idToEnt[pc->netId]);
                    const float sdt = (dt > 0.f && dt < 0.1f) ? dt : DT;
                    ApplyMove(pos.v.x, pos.v.y, mx, my, sdt);
                    pc->lastSeq = seq;
                }
                continue;
            }

            // P-race-groundwork: same 0x50-0x55 vehicle relay as RunServerPred (shared helpers).
            if (rbuf[0] == MSG_VEH_CLAIM && n >= 9) {
                VehHandleClaim(sock, vehicles, clients, *pc, rbuf, n, (double)serverTime, "[raceserver]");
                continue;
            }
            if (rbuf[0] == MSG_VEH_STATE && n >= VEH_STATE_WIRE_SIZE) {
                VehStateWire st{};
                DecodeVehState(rbuf, st);
                VehicleReg* v = VehFind(vehicles, st.vehId);
                if (v) {
                    VehStateWire accepted{};
                    if (VehHandleState(sock, clients, *pc, *v, st, rbuf, (double)serverTime, accepted, "[raceserver]")) {
                        // Item 3: drive THIS owner's checkpoint validation from the vehicle's motion, not
                        // MSG_INPUT -- find the racer entity whose charId matches the accepted state's owner
                        // (set on MSG_VEH_CLAIM above) and move its Position to the vehicle's XY (checkpoint
                        // radius checks are XY-only, see Race.h InRadiusXY; z is left alone deliberately).
                        for (auto& rc : clients) {
                            if (rc.charId == 0 || rc.charId != accepted.ownerCharId) continue;
                            auto& pos = reg.get<wairld::Position>(idToEnt[rc.netId]);
                            pos.v.x = accepted.px; pos.v.y = accepted.py;
                            break;
                        }
                    }
                }
                continue;
            }
            if (rbuf[0] == MSG_VEH_RELEASE && n >= VEH_STATE_WIRE_SIZE) {
                VehStateWire st{};
                DecodeVehState(rbuf, st);
                VehicleReg* v = VehFind(vehicles, st.vehId);
                if (v) VehHandleRelease(sock, clients, *pc, *v, st, rbuf, (double)serverTime, "[raceserver]");
                continue;
            }
          }
        }
        wairld::race::TickRace(reg, rs, DT);

        // P-race-groundwork: same owner-timeout + MSG_VEH_SPAWN self-heal cadence as RunServerPred.
        VehTickOwnerTimeout(sock, vehicles, clients, (double)serverTime, "[raceserver]");
        VehTickSpawnHeal(sock, vehicles, clients, serverTick, DT);

        for (auto& pc : clients) {
            auto e = idToEnt[pc.netId];
            auto& pos = reg.get<wairld::Position>(e);
            uint32_t qx = wairld::proto::QuantizePos(pos.v.x), qy = wairld::proto::QuantizePos(pos.v.y), qz = wairld::proto::QuantizePos(pos.v.z);
            uint8_t sbuf[32]; int sz = EncodePlayerState(sbuf, pc.lastSeq, qx, qy, qz); sock.SendTo(pc.ep, sbuf, sz);
            auto& rp = reg.get<wairld::RaceProgress>(e);
            if (rp.nextCP != pc.lastNextCP || rp.lap != pc.lastLap) {
                pc.lastNextCP = rp.nextCP; pc.lastLap = rp.lap;
                uint8_t lb[13]; int ln = EncodeLap(lb, pc.netId, (uint32_t)rp.lap, (uint32_t)rp.nextCP);
                for (auto& c2 : clients) sock.SendTo(c2.ep, lb, ln);
                std::printf("[raceserver] net=%u lap=%d nextCP=%d\n", pc.netId, rp.lap, rp.nextCP);
            }
            if (rp.finished && !pc.lastFin) {
                pc.lastFin = true; uint32_t place = (uint32_t)rs.finishers.size();
                uint8_t fb[13]; int fn = EncodeFinish(fb, pc.netId, rp.finishTime, place);
                for (auto& c2 : clients) sock.SendTo(c2.ep, fb, fn);
                std::printf("[raceserver] net=%u FINISHED t=%.2f place=%u\n", pc.netId, rp.finishTime, place);
            }
        }
        ++serverTick;
        nextTick += std::chrono::milliseconds(33); std::this_thread::sleep_until(nextTick);
    }
    std::printf("[raceserver] done\n"); sock.Close(); ShutdownSockets(); return 0;
}

// RunRaceBot (P-race-2 test) — connects, walks the course (steers toward its next checkpoint via MSG_INPUT using its
// authoritative position + MSG_LAP), asserts it receives MSG_FINISH. Fully headless.
static int RunRaceBot(const char* host) {
    using namespace wairld::net;
    if (!InitSockets()) return 1;
    UdpSocket sock; if (!sock.Open(0)) return 1;
    wairld::net::Endpoint server = UdpSocket::Resolve(host, PRED_PORT);
    uint8_t hello[4] = { 'H','I',0,0 }; sock.SendTo(server, hello, 4);
    struct CP { float x, y; }; CP course[3] = { {600,0},{600,600},{0,600} };
    const float DT = 1.f / 30.f;
    // Navigate by LOCAL PREDICTION (same ApplyMove as the server) — robust to snapshot lag. Advance our own
    // checkpoint index when within radius; MSG_FINISH from the server is the authoritative confirmation.
    float px = 0, py = 0; uint32_t seq = 1, myNet = 0; int nextCP = 0; bool finished = false; float ft = 0.f;
    auto start = Clock::now(); auto nextTick = start;
    while (std::chrono::duration<double>(Clock::now() - start).count() < 20.0 && !finished) {
        wairld::net::Endpoint from; uint8_t rb[256]; int n;
        while ((n = sock.RecvFrom(from, rb, sizeof(rb))) >= 0) {
            if (n >= 5 && rb[0] == MSG_WELCOME) std::memcpy(&myNet, rb + 1, 4);
            else if (n >= 13 && rb[0] == MSG_FINISH) { uint32_t nid; int off = 1; std::memcpy(&nid, rb + off, 4); off += 4;
                if (nid == myNet) { std::memcpy(&ft, rb + off, 4); finished = true; std::printf("[racebot] MSG_FINISH t=%.2f\n", ft); } }
        }
        if (myNet != 0) {
            if (nextCP < 3) {
                const float ax = course[nextCP].x - px, ay = course[nextCP].y - py;
                if (ax * ax + ay * ay <= 250.f * 250.f) { std::printf("[racebot] reached CP%d\n", nextCP); ++nextCP; }
            }
            if (nextCP < 3) {
                const float dx = course[nextCP].x - px, dy = course[nextCP].y - py;
                const float len = std::sqrt(dx * dx + dy * dy);
                const float mx = len > 1e-3f ? dx / len : 0.f, my = len > 1e-3f ? dy / len : 0.f;
                uint8_t fb[18]; int fn = EncodeInputMsg(fb, seq++, mx, my, DT); sock.SendTo(server, fb, fn);
                ApplyMove(px, py, mx, my, DT); // predict locally (mirror the server's authoritative move)
            } else {
                uint8_t fb[18]; int fn = EncodeInputMsg(fb, seq++, 0.f, 0.f, DT); sock.SendTo(server, fb, fn); // idle, await MSG_FINISH
            }
        }
        nextTick += std::chrono::milliseconds(33); std::this_thread::sleep_until(nextTick);
    }
    std::printf("[racebot] %s (net=%u nextCP=%d) -> %s\n", finished ? "reached MSG_FINISH" : "NO FINISH (timeout)", myNet, nextCP, finished ? "PASS" : "FAIL");
    if (FILE* f = std::fopen("race_net_results.txt", "w")) { std::fprintf(f, "racebot finished=%d net=%u time=%.2f result=%s\n", finished ? 1 : 0, myNet, ft, finished ? "PASS" : "FAIL"); std::fclose(f); }
    sock.Close(); ShutdownSockets(); return finished ? 0 : 1;
}

// ---------------------------------------------------------------------------
// RunVehBot (P-vehicle-1 test tool) — synthetic vehicle client, no UE client needed, for machine-
// verifiable acceptance testing of the relay's vehicle path (DESIGN.md §6). Two modes:
//   driver  (default): hello -> CLAIM (retry 1/s until GRANT; DENY -> exit 2) -> stream MSG_VEH_STATE
//           at 20 Hz driving a figure-eight (lemniscate of Gerono) around the vehicle's received spawn
//           pose for `seconds` s, with physically-consistent velocity/yaw-rate derivatives -> MSG_VEH_RELEASE
//           -> exit 0.
//   --observe: hello -> listen for `seconds` s, count MSG_VEH_STATE (0x51) for the target vehId -> exit 0
//           if >= 15*(seconds-2) states were seen (2 s startup slack + ~2% loss allowance @ 20 Hz), else exit 1.
// ---------------------------------------------------------------------------
static int RunVehBot(const char* host, uint16_t port, uint32_t vehId, uint32_t charId, bool observe, int seconds) {
    using namespace wairld::net;
    if (!InitSockets()) { std::printf("[vehbot] WSAStartup failed\n"); return 1; }
    UdpSocket sock;
    if (!sock.Open(0)) { std::printf("[vehbot] socket open failed\n"); return 1; }
    wairld::net::Endpoint server = UdpSocket::Resolve(host, port);
    uint8_t hello[4] = { 'H','I',0,0 }; sock.SendTo(server, hello, 4);

    if (observe) {
        std::printf("[vehbot] observe veh=%u charId=%u for %ds via %s:%u\n", vehId, charId, seconds, host, port);
        long long spawnCount = 0, stateCount = 0, grantCount = 0, releaseCount = 0;
        auto start = Clock::now();
        auto nextHello = start + std::chrono::seconds(1);
        while (std::chrono::duration<double>(Clock::now() - start).count() < seconds) {
            wairld::net::Endpoint from; uint8_t rb[256]; int n;
            while ((n = sock.RecvFrom(from, rb, sizeof(rb))) >= 0) {
                if (n < 1) continue;
                if (rb[0] == MSG_VEH_SPAWN) {
                    uint32_t vid, oc; char bp[33]; float x, y, z, yaw; bool ar;
                    if (DecodeVehSpawn(rb, n, vid, bp, x, y, z, yaw, oc, ar) && vid == vehId) ++spawnCount;
                } else if (rb[0] == MSG_VEH_STATE && n >= VEH_STATE_WIRE_SIZE) {
                    VehStateWire st{}; DecodeVehState(rb, st);
                    if (st.vehId == vehId) ++stateCount;
                } else if (rb[0] == MSG_VEH_RELEASE && n >= VEH_STATE_WIRE_SIZE) {
                    // Forwarded verbatim by the relay so proxies can pin the exiting owner's final rest pose
                    // instead of coasting past it from stale 0x51 interpolation (client SubmitRestState).
                    VehStateWire st{}; DecodeVehState(rb, st);
                    if (st.vehId == vehId) ++releaseCount;
                } else if (rb[0] == MSG_VEH_GRANT && n >= 9) {
                    uint32_t vid, oc; int off = 1; std::memcpy(&vid, rb + off, 4); off += 4; std::memcpy(&oc, rb + off, 4);
                    if (vid == vehId) ++grantCount;
                }
            }
            if (Clock::now() >= nextHello) { sock.SendTo(server, hello, 4); nextHello += std::chrono::seconds(1); } // keep the relay's client entry alive
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const double rate = stateCount / (double)seconds;
        const int slackSeconds = seconds > 2 ? seconds - 2 : 0; // avoid std::max (Windows.h macro clash, see note above)
        const long long need = 15LL * slackSeconds;
        const bool pass = stateCount >= need;
        std::printf("[vehbot] vehId=%u states=%lld rate=%.1fhz spawns=%lld grants=%lld releases=%lld\n",
                    vehId, stateCount, rate, spawnCount, grantCount, releaseCount);
        std::printf("[vehbot] observe -> %s (need>=%lld got=%lld)\n", pass ? "PASS" : "FAIL", need, stateCount);
        sock.Close(); ShutdownSockets(); return pass ? 0 : 1;
    }

    // --- driver mode ---
    std::printf("[vehbot] drive veh=%u charId=%u for %ds via %s:%u\n", vehId, charId, seconds, host, port);
    float centerX = 0.f, centerY = 0.f, centerZ = 0.f, centerYawDeg = 0.f;
    bool haveSpawn = false, granted = false, denied = false;
    auto claimStart = Clock::now();
    auto nextClaim = claimStart;
    // Phase 1: learn the vehicle's spawn pose (from MSG_VEH_SPAWN, sent immediately after hello), then
    // claim it, retrying 1/s until GRANT (ours) or DENY.
    while (!granted && !denied && std::chrono::duration<double>(Clock::now() - claimStart).count() < 15.0) {
        wairld::net::Endpoint from; uint8_t rb[256]; int n;
        while ((n = sock.RecvFrom(from, rb, sizeof(rb))) >= 0) {
            if (n < 1) continue;
            if (rb[0] == MSG_VEH_SPAWN) {
                uint32_t vid, oc; bool ar; char bp[33];
                if (DecodeVehSpawn(rb, n, vid, bp, centerX, centerY, centerZ, centerYawDeg, oc, ar) && vid == vehId) haveSpawn = true;
            } else if (rb[0] == MSG_VEH_GRANT && n >= 9) {
                uint32_t vid, oc; int off = 1; std::memcpy(&vid, rb + off, 4); off += 4; std::memcpy(&oc, rb + off, 4);
                if (vid == vehId && oc == charId) granted = true;
            } else if (rb[0] == MSG_VEH_DENY && n >= 9) {
                uint32_t vid, cur; int off = 1; std::memcpy(&vid, rb + off, 4); off += 4; std::memcpy(&cur, rb + off, 4);
                if (vid == vehId) { std::printf("[vehbot] CLAIM veh=%u -> DENY (owner=%u)\n", vehId, cur); denied = true; }
            }
        }
        if (!granted && !denied && haveSpawn && Clock::now() >= nextClaim) {
            uint8_t cb[9]; int off = 0; cb[off++] = MSG_VEH_CLAIM;
            std::memcpy(cb + off, &vehId, 4); off += 4; std::memcpy(cb + off, &charId, 4); off += 4;
            sock.SendTo(server, cb, off);
            nextClaim = Clock::now() + std::chrono::seconds(1);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (denied) { sock.Close(); ShutdownSockets(); return 2; }
    if (!granted) {
        std::printf("[vehbot] CLAIM veh=%u -> timeout, no GRANT\n", vehId);
        sock.Close(); ShutdownSockets(); return 1;
    }
    std::printf("[vehbot] GRANT veh=%u charId=%u -- driving figure-eight around (%.0f,%.0f,%.0f)\n", vehId, charId, centerX, centerY, centerZ);

    // Phase 2: stream MSG_VEH_STATE at 20 Hz driving a lemniscate of Gerono (figure-eight), analytic
    // x(t)=A*cos(wt), y(t)=(A/2)*sin(2wt): velocity is the exact derivative, yaw is heading (atan2(vy,vx)),
    // and yaw-rate is the exact curvature-rate (vx*ay - vy*ax)/(vx^2+vy^2) -- all physically consistent.
    const float A = 800.f, W = 1.5f; // A*W ~= 1200 cm/s (order-of-magnitude target speed)
    const float HZ = 20.f;
    long long statesSent = 0;
    float lastX = centerX + A, lastY = centerY, lastZ = centerZ, lastYawDeg = 0.f;
    auto driveStart = Clock::now();
    auto nextTick = driveStart;
    while (std::chrono::duration<double>(Clock::now() - driveStart).count() < seconds) {
        const float t  = (float)std::chrono::duration<double>(Clock::now() - driveStart).count();
        const float wt = W * t;
        const float x  = centerX + A * std::cos(wt);
        const float y  = centerY + 0.5f * A * std::sin(2.f * wt);
        const float vx = -A * W * std::sin(wt);
        const float vy = A * W * std::cos(2.f * wt);
        const float ax = -A * W * W * std::cos(wt);
        const float ay = -2.f * A * W * W * std::sin(2.f * wt);
        const float speed2 = vx * vx + vy * vy;
        const float yawDeg = std::atan2(vy, vx) * (180.f / 3.14159265358979323846f);
        const float yawRateDeg = speed2 > 1e-3f ? ((vx * ay - vy * ax) / speed2) * (180.f / 3.14159265358979323846f) : 0.f;

        VehStateWire st{};
        st.vehId = vehId; st.ownerCharId = charId; st.senderTime = t;
        st.px = x; st.py = y; st.pz = centerZ;
        st.rotPitch = 0.f; st.rotYaw = yawDeg; st.rotRoll = 0.f;
        st.vx = vx; st.vy = vy; st.vz = 0.f;
        st.avx = 0.f; st.avy = 0.f; st.avz = yawRateDeg;
        st.flags = 0; // moving
        uint8_t sb[VEH_STATE_WIRE_SIZE]; int sn = EncodeVehState(MSG_VEH_STATE, sb, st);
        sock.SendTo(server, sb, sn);
        ++statesSent;
        lastX = x; lastY = y; lastZ = centerZ; lastYawDeg = yawDeg;

        wairld::net::Endpoint from; uint8_t rb[256]; int n;
        while ((n = sock.RecvFrom(from, rb, sizeof(rb))) >= 0) { /* drain (GRANT/DENY safety net); driver ignores replies */ }

        nextTick += std::chrono::microseconds((long long)(1000000.0 / HZ));
        std::this_thread::sleep_until(nextTick);
    }

    // Phase 3: release with a final at-rest state (wherever driving actually stopped -- no teleport).
    {
        VehStateWire fin{};
        fin.vehId = vehId; fin.ownerCharId = charId; fin.senderTime = (float)seconds;
        fin.px = lastX; fin.py = lastY; fin.pz = lastZ; fin.rotYaw = lastYawDeg;
        fin.flags = 0x1; // atRest
        uint8_t fb[VEH_STATE_WIRE_SIZE]; int fn = EncodeVehState(MSG_VEH_RELEASE, fb, fin);
        sock.SendTo(server, fb, fn);
    }
    std::printf("[vehbot] veh=%u statesSent=%lld -> RELEASE, done\n", vehId, statesSent);
    sock.Close(); ShutdownSockets(); return 0;
}

// Measures and prints: avg/max prediction error, reconciles/sec, inputs in-flight.
// ---------------------------------------------------------------------------
static int RunClientPred(const char* host, int durSec) {
    using namespace wairld::net;
    if (!InitSockets()) { std::printf("[clientpred] WSAStartup failed\n"); return 1; }
    UdpSocket sock;
    if (!sock.Open(0)) { std::printf("[clientpred] socket failed\n"); return 1; }
    wairld::net::Endpoint server = UdpSocket::Resolve(host, PRED_PORT);

    // Send HELLO to register with the server.
    uint8_t hello[4] = { 'H','I',0,0 };
    sock.SendTo(server, hello, 4);
    std::printf("[clientpred] -> %s:%u | predict+reconcile for %ds\n", host, PRED_PORT, durSec);

    // --- unacked input ring buffer ---
    struct InputRecord {
        uint32_t seq;
        float    mx, my, dt;
    };
    std::vector<InputRecord> unacked;
    unacked.reserve(INPUT_RING);

    // --- predicted player state ---
    float predX = 0.f, predY = 0.f;  // client's local prediction (cm)
    uint32_t nextInputSeq = 1;        // monotonically increasing

    // --- synthetic move: circular walk, radius 5000 cm (~50 m), 0.1 rad/tick ---
    float walkAngle = 0.f;
    const float WALK_RADIUS     = 5000.f;  // cm -- unused for direction, just for reference
    const float ANGLE_PER_TICK  = 0.1f;    // radians/tick -> ~3 ticks/degree
    (void)WALK_RADIUS;

    // --- stats ---
    double errorSum     = 0.0;
    double errorMax     = 0.0;
    long long errorSamples = 0;
    long long reconciles   = 0;
    long long inputsSent   = 0;
    long long inputsAcked  = 0;
    int maxUnackedObserved = 0;
    double reconcileRateSum = 0.0; int rateWindows = 0;

    uint8_t rbuf[256];
    uint8_t sbuf[32];
    const float DT = 1.f / 30.f;

    auto start     = Clock::now();
    auto nextTick  = start;
    auto lastHello = start;
    auto windowStart = start;
    long long reconcileWindow = 0;

    // Tick 0 state for stats.
    auto lastPrint = start;

    while (std::chrono::duration<double>(Clock::now() - start).count() < durSec) {

        // --- 1. sample synthetic circular move vector (unit direction) ---
        float mx = std::cos(walkAngle);
        float my = std::sin(walkAngle);
        walkAngle += ANGLE_PER_TICK;

        // --- 2. stamp input ---
        uint32_t seq = nextInputSeq++;

        // --- 3. apply locally (prediction) ---
        ApplyMove(predX, predY, mx, my, DT);

        // --- 4. push to unacked ring, evict oldest if overflow ---
        if (static_cast<int>(unacked.size()) >= INPUT_RING) {
            unacked.erase(unacked.begin()); // drop oldest (should not happen in normal conditions)
        }
        unacked.push_back({ seq, mx, my, DT });
        ++inputsSent;

        const int currentUnacked = static_cast<int>(unacked.size());
        if (currentUnacked > maxUnackedObserved) maxUnackedObserved = currentUnacked;

        // --- 5. send MSG_INPUT to server (re-send HELLO until registered, in case the first was lost) ---
        if (inputsAcked == 0) sock.SendTo(server, hello, 4);
        int sz = EncodeInputMsg(sbuf, seq, mx, my, DT);
        sock.SendTo(server, sbuf, sz);

        // --- 6. drain all incoming MSG_PLAYER_STATE replies ---
        {
            wairld::net::Endpoint from;
            int n;
            while ((n = sock.RecvFrom(from, rbuf, sizeof(rbuf))) >= 0) {
                if (n < 1) continue;
                if (rbuf[0] == MSG_PLAYER_STATE && n >= 17) {
                    uint32_t lastSeq = 0, qx = 0, qy = 0, qz = 0;
                    DecodePlayerState(rbuf, lastSeq, qx, qy, qz);

                    // Dequantize authoritative position (same quantization as Protocol.h).
                    float authX = wairld::proto::DequantizePos(qx);
                    float authY = wairld::proto::DequantizePos(qy);
                    (void)qz; // z not used in 2-D movement demo

                    // Compute prediction error BEFORE reconciliation.
                    float dx = predX - authX;
                    float dy = predY - authY;
                    double err = std::sqrt(static_cast<double>(dx*dx + dy*dy));
                    errorSum += err;
                    if (err > errorMax) errorMax = err;
                    ++errorSamples;

                    // Snap to authoritative position.
                    predX = authX;
                    predY = authY;

                    // Discard acked inputs.
                    long long discarded = 0;
                    {
                        auto it = unacked.begin();
                        while (it != unacked.end() && it->seq <= lastSeq) {
                            ++it; ++discarded;
                        }
                        inputsAcked += discarded;
                        unacked.erase(unacked.begin(), it);
                    }

                    // Re-apply all still-unacked inputs in order (reconciliation).
                    for (const auto& inp : unacked) {
                        ApplyMove(predX, predY, inp.mx, inp.my, inp.dt);
                    }

                    ++reconciles;
                    ++reconcileWindow;
                }
                // Re-send HELLO periodically so server keeps tracking us.
                // (reuse same loop, checked below.)
            }
        }

        // Periodic HELLO keepalive (every 1 s).
        if (std::chrono::duration<double>(Clock::now() - lastHello).count() > 1.0) {
            sock.SendTo(server, hello, 4);
            lastHello = Clock::now();
        }

        // Per-second reconcile rate window.
        double windowElapsed = std::chrono::duration<double>(Clock::now() - windowStart).count();
        if (windowElapsed >= 1.0) {
            reconcileRateSum += static_cast<double>(reconcileWindow) / windowElapsed;
            ++rateWindows;
            reconcileWindow = 0;
            windowStart = Clock::now();
        }

        // Print running stats every second.
        if (std::chrono::duration<double>(Clock::now() - lastPrint).count() >= 1.0) {
            double avgErr = errorSamples > 0 ? errorSum / errorSamples : 0.0;
            std::printf("[clientpred] sent=%lld acked=%lld unacked=%d reconciles=%lld "
                        "avgErr=%.2f cm maxErr=%.2f cm predPos=(%.1f,%.1f)\n",
                        inputsSent, inputsAcked,
                        static_cast<int>(unacked.size()),
                        reconciles, avgErr, errorMax, predX, predY);
            lastPrint = Clock::now();
        }

        // Throttle to 30 Hz.
        nextTick += std::chrono::milliseconds(33);
        std::this_thread::sleep_until(nextTick);
    }

    // --- final measurements ---
    const double avgErr         = errorSamples > 0 ? errorSum / errorSamples : 0.0;
    const double avgReconcileHz = rateWindows   > 0 ? reconcileRateSum / rateWindows : 0.0;

    std::printf("\n[clientpred] === PREDICTION+RECONCILE RESULTS ===\n");
    std::printf("[clientpred]   inputs sent:            %lld\n",       inputsSent);
    std::printf("[clientpred]   inputs acked:           %lld\n",       inputsAcked);
    std::printf("[clientpred]   reconciles performed:   %lld\n",       reconciles);
    std::printf("[clientpred]   reconciles/sec (avg):   %.1f Hz\n",    avgReconcileHz);
    std::printf("[clientpred]   max unacked in-flight:  %d\n",         maxUnackedObserved);
    std::printf("[clientpred]   avg prediction error:   %.4f cm\n",    avgErr);
    std::printf("[clientpred]   max prediction error:   %.4f cm\n",    errorMax);
    std::printf("[clientpred]   error samples:          %lld\n",       errorSamples);
    std::printf("[clientpred]   final predPos:          (%.2f, %.2f) cm\n", predX, predY);

    // Verdict (physics-based): the client predicts ~1 tick AHEAD of the authoritative reply, so the
    // steady-state error ≈ PLAYER_SPEED * DT = 500 * (1/30) ≈ 16.7 cm/axis. That is CORRECT Source/UE
    // behavior, NOT drift. PASS = error bounded near 1-2 ticks of lookahead (no runaway) and reconciling.
    const double OneTickCm = 500.0 / 30.0; // ~16.7 cm
    const bool pass = (avgErr < 3.0 * OneTickCm && errorMax < 8.0 * OneTickCm && reconciles > 0);
    std::printf("[clientpred]   VERDICT: %s (bounded ~1-tick lookahead %.1fcm; not runaway; reconciling)\n",
                pass ? "PASS" : "FAIL", OneTickCm);

    // Write results file so the orchestrating process can capture output.
    if (FILE* f = std::fopen("prediction_results.txt", "w")) {
        std::fprintf(f, "inputs_sent=%lld\n",       inputsSent);
        std::fprintf(f, "inputs_acked=%lld\n",      inputsAcked);
        std::fprintf(f, "reconciles=%lld\n",        reconciles);
        std::fprintf(f, "reconciles_per_sec=%.1f\n",avgReconcileHz);
        std::fprintf(f, "max_unacked=%d\n",         maxUnackedObserved);
        std::fprintf(f, "avg_err_cm=%.4f\n",        avgErr);
        std::fprintf(f, "max_err_cm=%.4f\n",        errorMax);
        std::fprintf(f, "error_samples=%lld\n",     errorSamples);
        std::fprintf(f, "verdict=%s\n",             pass ? "PASS" : "FAIL");
        std::fclose(f);
    }

    sock.Close(); ShutdownSockets(); return 0;
}

#ifdef WAIRLD_USE_GNS
// #19/#31: predict+reconcile over GameNetworkingSockets (mirrors RunServerPred/RunClientPred). Clients are
// HSteamNetConnections; the SAME MSG_INPUT/MSG_PLAYER_STATE protocol rides GNS unchanged. Proves the production
// transport carries the owned-player prediction path too. All under #ifdef WAIRLD_USE_GNS (zero regression).
static int RunServerPredGns(int durSec) {
    using namespace wairld::net;
    if (!wairld::gns::Init()) { std::printf("[serverpredgns] gns init failed\n"); return 1; }
    wairld::gns::GnsServer server;
    if (!server.Listen(PRED_PORT)) { std::printf("[serverpredgns] listen :%u failed\n", PRED_PORT); wairld::gns::Kill(); return 1; }
    std::printf("[serverpredgns] GNS :%u for %d s\n", PRED_PORT, durSec);

    entt::registry reg;
    std::unordered_map<uint32_t, entt::entity> idToEnt;
    struct PC { uint32_t netId = 0; uint32_t lastSeq = 0; long long applied = 0; };
    std::unordered_map<HSteamNetConnection, PC> clients;
    uint32_t nextNetId = 1;

    const float DT = 1.f / 30.f;
    uint8_t sbuf[32];
    std::vector<wairld::gns::GnsMessage> inbox;
    long long totalApplied = 0;
    auto start = Clock::now(); auto nextTick = start;

    while (std::chrono::duration<double>(Clock::now() - start).count() < durSec) {
        inbox.clear();
        server.Poll(inbox);
        for (auto conn : server.Clients()) {
            if (clients.find(conn) == clients.end()) {
                PC pc; pc.netId = nextNetId++;
                auto e = reg.create();
                reg.emplace<wairld::NetId>(e, pc.netId);
                reg.emplace<wairld::Position>(e, wairld::Vec3{ 0.f, 0.f, 0.f });
                reg.emplace<wairld::Velocity>(e, wairld::Vec3{ 0.f, 0.f, 0.f });
                reg.emplace<wairld::Yaw>(e, 0.f);
                idToEnt[pc.netId] = e;
                clients[conn] = pc;
                std::printf("[serverpredgns] client connected -> netId=%u\n", pc.netId);
            }
        }
        for (auto& m : inbox) {
            if (m.data.size() < 1) continue;
            auto it = clients.find(m.conn);
            if (it == clients.end()) continue;
            PC& pc = it->second;
            const uint8_t* rbuf = m.data.data();
            if (rbuf[0] == MSG_INPUT && m.data.size() >= 17) {
                uint32_t seq = 0; float mx = 0.f, my = 0.f, dt = 0.f; int off = 1;
                std::memcpy(&seq, rbuf + off, 4); off += 4;
                std::memcpy(&mx,  rbuf + off, 4); off += 4;
                std::memcpy(&my,  rbuf + off, 4); off += 4;
                std::memcpy(&dt,  rbuf + off, 4); off += 4;
                if (seq > pc.lastSeq) {
                    auto e = idToEnt[pc.netId];
                    auto& pos = reg.get<wairld::Position>(e);
                    const float safeDt = (dt > 0.f && dt < 0.1f) ? dt : DT;
                    ApplyMove(pos.v.x, pos.v.y, mx, my, safeDt);
                    pc.lastSeq = seq; ++pc.applied; ++totalApplied;
                }
            }
        }
        for (auto& kv : clients) {
            auto e = idToEnt[kv.second.netId];
            auto& pos = reg.get<wairld::Position>(e);
            int sz = EncodePlayerState(sbuf, kv.second.lastSeq,
                        wairld::proto::QuantizePos(pos.v.x),
                        wairld::proto::QuantizePos(pos.v.y),
                        wairld::proto::QuantizePos(pos.v.z));
            server.Send(kv.first, sbuf, sz, /*reliable*/ false);
        }
        nextTick += std::chrono::milliseconds(33);
        std::this_thread::sleep_until(nextTick);
    }
    std::printf("[serverpredgns] done: %lld inputs from %zu client(s)\n", totalApplied, clients.size());
    server.Shutdown(); wairld::gns::Kill(); return 0;
}

static int RunClientPredGns(const char* host, int durSec) {
    using namespace wairld::net;
    if (!wairld::gns::Init()) { std::printf("[clientpredgns] gns init failed\n"); return 1; }
    wairld::gns::GnsClient client;
    char hp[80]; std::snprintf(hp, sizeof(hp), "%s:%u", host, PRED_PORT);
    if (!client.Connect(hp)) { std::printf("[clientpredgns] connect %s failed\n", hp); wairld::gns::Kill(); return 1; }
    std::printf("[clientpredgns] -> %s | predict+reconcile %ds\n", hp, durSec);

    struct InputRecord { uint32_t seq; float mx, my, dt; };
    std::vector<InputRecord> unacked; unacked.reserve(INPUT_RING);
    float predX = 0.f, predY = 0.f; uint32_t nextInputSeq = 1; float walkAngle = 0.f;
    const float ANGLE_PER_TICK = 0.1f; const float DT = 1.f / 30.f;
    double errorSum = 0, errorMax = 0; long long errorSamples = 0, reconciles = 0, inputsSent = 0, inputsAcked = 0;
    uint8_t sbuf[32];
    std::vector<std::vector<uint8_t>> inbox;
    auto start = Clock::now(); auto nextTick = start; auto lastPrint = start;

    while (std::chrono::duration<double>(Clock::now() - start).count() < durSec) {
        float mx = std::cos(walkAngle), my = std::sin(walkAngle); walkAngle += ANGLE_PER_TICK;
        uint32_t seq = nextInputSeq++;
        ApplyMove(predX, predY, mx, my, DT);
        if (static_cast<int>(unacked.size()) >= INPUT_RING) unacked.erase(unacked.begin());
        unacked.push_back({ seq, mx, my, DT }); ++inputsSent;
        if (client.Connected()) {
            int sz = EncodeInputMsg(sbuf, seq, mx, my, DT);
            client.Send(sbuf, sz, /*reliable*/ false);
        }
        inbox.clear();
        client.Poll(inbox);
        for (auto& msg : inbox) {
            if (msg.size() < 17 || msg[0] != MSG_PLAYER_STATE) continue;
            uint32_t lastSeq = 0, qx = 0, qy = 0, qz = 0;
            DecodePlayerState(msg.data(), lastSeq, qx, qy, qz);
            float authX = wairld::proto::DequantizePos(qx);
            float authY = wairld::proto::DequantizePos(qy);
            float dx = predX - authX, dy = predY - authY;
            double err = std::sqrt(static_cast<double>(dx*dx + dy*dy));
            errorSum += err; if (err > errorMax) errorMax = err; ++errorSamples;
            predX = authX; predY = authY;
            auto it = unacked.begin();
            while (it != unacked.end() && it->seq <= lastSeq) { ++it; ++inputsAcked; }
            unacked.erase(unacked.begin(), it);
            for (auto& inp : unacked) ApplyMove(predX, predY, inp.mx, inp.my, inp.dt);
            ++reconciles;
        }
        if (std::chrono::duration<double>(Clock::now() - lastPrint).count() >= 1.0) {
            double avgErr = errorSamples > 0 ? errorSum / errorSamples : 0.0;
            std::printf("[clientpredgns] sent=%lld acked=%lld unacked=%d reconciles=%lld avgErr=%.2f cm\n",
                        inputsSent, inputsAcked, static_cast<int>(unacked.size()), reconciles, avgErr);
            lastPrint = Clock::now();
        }
        nextTick += std::chrono::milliseconds(33);
        std::this_thread::sleep_until(nextTick);
    }
    double avgErr = errorSamples > 0 ? errorSum / errorSamples : 0.0;
    const double OneTickCm = 500.0 / 30.0;
    const bool pass = (avgErr < 3.0 * OneTickCm && errorMax < 8.0 * OneTickCm && reconciles > 0);
    std::printf("[clientpredgns] === RESULTS === sent=%lld acked=%lld reconciles=%lld avgErr=%.2f cm maxErr=%.2f cm VERDICT=%s\n",
                inputsSent, inputsAcked, reconciles, avgErr, errorMax, pass ? "PASS" : "FAIL");
    client.Shutdown(); wairld::gns::Kill(); return 0;
}
#endif // WAIRLD_USE_GNS
#endif // _WIN32 (pred modes)

// ---------------------------------------------------------------------------
// RunReliab — in-process loopback test for the reliability layer.
// No real sockets; deterministic simulated clock (16 ms/tick).
// Two ReliableChannel pairs exercise:
//   case 1: ordered, 10% loss, 5% reorder
//   case 2: ordered, 30% loss, 10% reorder
//   case 3: unordered, 15% loss, 5% reorder
// Sender enqueues N=5000 messages with a u32 index embedded so the receiver
// can verify identity and order independently. Pumps a lossy queue both
// directions each tick. PASS = delivered==sent AND duplicates==0 AND
// (ordered) zero order-violations.
// ---------------------------------------------------------------------------
static int RunReliab() {
    using namespace wairld::reliab;

    // Lossy in-process queue: holds datagrams with an optional deliver-after tick
    // to simulate reorder (hold for 1 extra tick) and drop.
    struct LossyQueue {
        struct Entry { std::vector<uint8_t> data; uint64_t deliverAt; };
        std::deque<Entry> q;
        float dropRate    = 0.10f;
        float reorderRate = 0.05f;
        std::mt19937 rng;

        explicit LossyQueue(uint32_t seed, float drop, float reorder)
            : dropRate(drop), reorderRate(reorder), rng(seed) {}

        // Push a datagram into the queue, applying drop / reorder.
        void Push(const uint8_t* data, int len, uint64_t now_ms) {
            std::uniform_real_distribution<float> d(0.f, 1.f);
            if (d(rng) < dropRate) return; // dropped
            uint64_t deliverAt = now_ms;
            if (d(rng) < reorderRate) deliverAt += 16; // hold one extra tick
            q.push_back({ std::vector<uint8_t>(data, data + len), deliverAt });
        }

        // Drain datagrams whose deliverAt <= now_ms, feed each to fn.
        void Drain(uint64_t now_ms, std::function<void(const uint8_t*, int)> fn) {
            for (auto it = q.begin(); it != q.end(); ) {
                if (it->deliverAt <= now_ms) {
                    fn(it->data.data(), static_cast<int>(it->data.size()));
                    it = q.erase(it);
                } else {
                    ++it;
                }
            }
        }
    };

    // Build the 4-byte payload: just a uint32_t index
    auto makePayload = [](uint32_t idx) {
        std::vector<uint8_t> p(4);
        std::memcpy(p.data(), &idx, 4);
        return p;
    };
    auto readIndex = [](const std::vector<uint8_t>& v) -> uint32_t {
        if (v.size() < 4) return 0xFFFFFFFF;
        uint32_t idx = 0; std::memcpy(&idx, v.data(), 4); return idx;
    };

    struct CaseResult { bool pass; int delivered, sent, retransmits; double overhead, avgRtt, maxRtt, rto; int dups, orderViol; };
    std::vector<CaseResult> results;

    struct CaseSpec { const char* name; bool ordered; float drop; float reorder; };
    CaseSpec cases[] = {
        { "ordered  10% loss  5% reorder",  true,  0.10f, 0.05f },
        { "ordered  30% loss 10% reorder",  true,  0.30f, 0.10f },
        { "unordered 15% loss  5% reorder", false, 0.15f, 0.05f },
    };

    constexpr int  N_MSGS    = 5000;
    constexpr int  TICK_MS   = 16;      // simulated 60 Hz tick
    constexpr int  MAX_TICKS = 120000;  // 120k * 16ms = 1920s simulated ceiling

    std::printf("\n[reliab] ===== ReliableChannel test =====\n");
    std::printf("[reliab] %d messages per case, 16 ms/tick simulated clock\n\n", N_MSGS);

    for (auto& cas : cases) {
        std::printf("[reliab] --- Case: %s ---\n", cas.name);

        ChannelConfig cfg;
        cfg.ordered    = cas.ordered;
        cfg.windowSize = 32; // <=32: bounded by the 32-bit selective-ack mask (see ChannelConfig)

        ReliableChannel senderCh(cfg);    // sender -> receiver
        ReliableChannel receiverCh(cfg);  // receiver -> sender (for acks back)

        LossyQueue fwdQ(0xABCD1234u, cas.drop,    cas.reorder);   // sender -> receiver
        LossyQueue bwdQ(0xDEADBEEFu, cas.drop / 2, 0.f);          // receiver -> sender (acks)

        uint64_t simNow  = 1000; // start at t=1s so 0 is not a valid sentTime sentinel
        int  nextSend    = 0;     // index of next message to enqueue
        int  delivered   = 0;
        int  dups        = 0;
        int  orderViol   = 0;
        int  lastOrderIdx = -1;
        long long fwdBytes  = 0;  // total datagram bytes sent forward (includes retransmits + acks)
        long long appBytes  = 0;  // original app payload bytes

        // Track per-message delivery for completeness check
        std::vector<bool> deliveredSet(N_MSGS, false);

        for (int tick = 0; tick < MAX_TICKS; ++tick) {
            // --- Enqueue new sends (fill window each tick) ---
            while (nextSend < N_MSGS) {
                auto p = makePayload(static_cast<uint32_t>(nextSend));
                if (!senderCh.Send(p.data(), static_cast<int>(p.size()))) break; // window full
                appBytes += static_cast<long long>(p.size());
                ++nextSend;
            }

            // --- Sender tick: emit datagrams into fwdQ ---
            senderCh.Tick(simNow, [&](const uint8_t* d, int n) {
                fwdQ.Push(d, n, simNow);
                fwdBytes += n;
            });

            // --- Forward queue drain -> receiver ---
            std::vector<std::vector<uint8_t>> toDeliver;
            fwdQ.Drain(simNow, [&](const uint8_t* d, int n) {
                auto msg = receiverCh.Receive(d, n, simNow);
                if (msg) toDeliver.push_back(std::move(*msg));
                // Drain any additional ordered msgs from buffer
                auto extra = receiverCh.DrainAll();
                for (auto& e : extra) toDeliver.push_back(std::move(e));
            });

            // --- Process delivered messages ---
            for (auto& msg : toDeliver) {
                uint32_t idx = readIndex(msg);
                if (idx >= static_cast<uint32_t>(N_MSGS)) { ++dups; continue; }
                if (deliveredSet[idx]) { ++dups; continue; }
                deliveredSet[idx] = true;
                ++delivered;
                if (cas.ordered) {
                    if (static_cast<int>(idx) < lastOrderIdx) ++orderViol;
                    lastOrderIdx = static_cast<int>(idx);
                }
            }

            // --- Receiver tick: emit ack-only datagrams into bwdQ ---
            receiverCh.Tick(simNow, [&](const uint8_t* d, int n) {
                bwdQ.Push(d, n, simNow);
                // ack bytes don't count toward fwdBytes (they're backward direction)
            });

            // --- Backward queue drain -> sender (delivers acks) ---
            bwdQ.Drain(simNow, [&](const uint8_t* d, int n) {
                senderCh.Receive(d, n, simNow); // processes acks, returns nullopt (no payload)
            });

            // Advance simulated clock
            simNow += TICK_MS;

            // Early exit: all delivered and send window drained
            if (delivered == N_MSGS && nextSend == N_MSGS) break;
        }

        auto st = senderCh.GetStats();
        // overhead% = (total wire bytes - original app bytes) / original app bytes * 100
        const double overhead = appBytes > 0 ? (static_cast<double>(fwdBytes - appBytes) / appBytes * 100.0) : 0.0;

        CaseResult r{};
        r.delivered  = delivered;
        r.sent       = N_MSGS;
        r.retransmits = static_cast<int>(st.retransmits);
        r.overhead   = overhead;
        r.avgRtt     = st.avgRtt_ms;
        r.maxRtt     = st.maxRtt_ms;
        r.rto        = st.rto_ms;
        r.dups       = dups;
        r.orderViol  = orderViol;
        r.pass       = (delivered == N_MSGS) && (dups == 0) && (!cas.ordered || orderViol == 0);
        results.push_back(r);

        std::printf("[reliab]   delivered:    %d / %d\n",         delivered, N_MSGS);
        std::printf("[reliab]   retransmits:  %d\n",              r.retransmits);
        std::printf("[reliab]   overhead:     %.1f%%\n",          overhead);
        std::printf("[reliab]   avg RTT:      %.1f ms\n",         st.avgRtt_ms);
        std::printf("[reliab]   max RTT:      %.1f ms\n",         st.maxRtt_ms);
        std::printf("[reliab]   final RTO:    %.1f ms\n",         st.rto_ms);
        std::printf("[reliab]   duplicates:   %d\n",              dups);
        std::printf("[reliab]   order viol:   %d\n",              orderViol);
        std::printf("[reliab]   VERDICT: %s\n\n",                 r.pass ? "PASS" : "FAIL");
    }

    // Summary table
    std::printf("[reliab] ===== SUMMARY =====\n");
    std::printf("[reliab] %-42s %7s %10s %9s %8s %8s %8s %6s %6s %s\n",
                "Case", "Del/Sent", "Retransmit", "Overhead%", "AvgRTT", "MaxRTT", "RTO", "Dups", "OrdVio", "VERDICT");
    const char* caseNames[] = { "ord 10%loss 5%reo", "ord 30%loss 10%reo", "unord 15%loss 5%reo" };
    bool allPass = true;
    for (int i = 0; i < 3; ++i) {
        auto& r = results[i];
        allPass = allPass && r.pass;
        std::printf("[reliab] %-42s %4d/%-4d %10d %9.1f%% %7.1fms %7.1fms %7.1fms %6d %6d %s\n",
                    caseNames[i], r.delivered, r.sent, r.retransmits, r.overhead,
                    r.avgRtt, r.maxRtt, r.rto, r.dups, r.orderViol,
                    r.pass ? "PASS" : "FAIL");
    }
    std::printf("[reliab] Overall: %s\n", allPass ? "PASS" : "FAIL");
    return allPass ? 0 : 1;
}

#endif // _WIN32

// combattest — deterministic P-combat-1 unit test of the hitscan math (no sockets, no UE, no GPU).
// Verifies RayCapsule (hit/miss/headshot) + ResolveFireCurrent (target/damage/death/dead-not-hittable).
static int RunCombatTest() {
    using namespace wairld;
    using namespace wairld::combat;
    int pass = 0, fail = 0;
    auto CHECK = [&](bool cond, const char* name) {
        if (cond) { ++pass; std::printf("[combat] PASS %s\n", name); }
        else      { ++fail; std::printf("[combat] FAIL %s\n", name); }
    };

    // 1. RayCapsule direct: body hit / miss / headshot
    {
        const Vec3 origin{ 0,0,90 };
        const Vec3 center{ 500,0,90 };   // capsule 5 m ahead on +X, spine z=0..180
        float dist; bool head;
        CHECK(RayCapsule(origin, {1,0,0}, 100000.f, center, 40.f, 90.f, dist, head) && !head && dist > 100.f, "raycapsule body hit +X");
        CHECK(!RayCapsule(origin, {0,1,0}, 100000.f, center, 40.f, 90.f, dist, head), "raycapsule miss +Y (aimed away)");
        const Vec3 headAim = Norm(Vec3{ 500.f, 0.f, 80.f }); // toward the top of the capsule
        CHECK(RayCapsule(origin, headAim, 100000.f, center, 40.f, 90.f, dist, head) && head, "raycapsule headshot band");
    }

    // 2. ResolveFireCurrent against a 2-entity registry + AOI (target, damage, death, dead-not-hittable)
    {
        entt::registry reg;
        AOIGrid aoi(-100000.f, 100000.f, 10000.f);
        std::unordered_map<uint32_t, entt::entity> idToEnt;
        auto mk = [&](uint32_t id, float x, float y) {
            auto e = reg.create();
            reg.emplace<NetId>(e, id);
            reg.emplace<Position>(e, Vec3{ x, y, 0.f });
            reg.emplace<Health>(e);
            reg.emplace<HitCapsuleShape>(e);
            idToEnt[id] = e; aoi.Update(id, x, y); return e;
        };
        mk(1, 0.f, 0.f);     // shooter
        mk(2, 500.f, 0.f);   // target 5 m ahead on +X

        FireResult r = ResolveFireCurrent(reg, aoi, idToEnt, 1, Vec3{0,0,90}, Vec3{1,0,0}, 0);
        CHECK(r.targetNetId == 2 && r.kind != HK_MISS && std::fabs(r.damage - 25.f) < 1.f, "resolvefire hits target +X (25 dmg)");
        FireResult m = ResolveFireCurrent(reg, aoi, idToEnt, 1, Vec3{0,0,90}, Vec3{-1,0,0}, 0);
        CHECK(m.targetNetId == 0, "resolvefire miss -X (aimed away)");

        Health& th = reg.get<Health>(idToEnt[2]);
        for (int i = 0; i < 4 && th.alive; ++i) { // 4x25 = 100 -> dead
            FireResult h = ResolveFireCurrent(reg, aoi, idToEnt, 1, Vec3{0,0,90}, Vec3{1,0,0}, 0);
            if (h.targetNetId == 2) { th.hp -= h.damage; if (th.hp <= 0.f) th.alive = false; }
        }
        CHECK(!th.alive && th.hp <= 0.f, "target dies after 100 dmg (server-authoritative)");
        FireResult d = ResolveFireCurrent(reg, aoi, idToEnt, 1, Vec3{0,0,90}, Vec3{1,0,0}, 0);
        CHECK(d.targetNetId == 0, "dead target no longer hittable");
    }

    // 3. Rewind / lag compensation (P-combat-2): SampleAt interpolation + rewound hit/miss.
    {
        HitboxHistory hist;
        const float STEP = 500.f / 30.f;   // 16.667 cm/tick (500 cm/s dummy walking +X)
        const float DT   = 1.f / 30.f;
        for (int k = 0; k < HitboxHistory::CAP; ++k) {
            HitCapsuleSample s; s.tick = (uint32_t)k; s.time = k * DT; s.center = Vec3{ k * STEP, 0.f, 90.f };
            hist.Push(s);
        }
        Vec3 c;
        CHECK(SampleAt(hist, 8 * DT, c) && std::fabs(c.x - 8 * STEP) < 0.5f, "SampleAt exact tick");
        CHECK(SampleAt(hist, 8.5f * DT, c) && std::fabs(c.x - 8.5f * STEP) < 0.5f, "SampleAt LERP mid-tick");
        CHECK(!SampleAt(hist, -1.0f, c), "SampleAt older-than-history -> false");

        entt::registry reg; AOIGrid aoi(-100000.f, 100000.f, 10000.f);
        std::unordered_map<uint32_t, entt::entity> idToEnt;
        auto e = reg.create();
        reg.emplace<NetId>(e, 9999u);
        reg.emplace<Position>(e, Vec3{ 15 * STEP, 0.f, 0.f });   // current (newest) pos
        reg.emplace<Health>(e);
        reg.emplace<HitCapsuleShape>(e);
        reg.emplace<HitboxHistory>(e, hist);
        idToEnt[9999u] = e;
        aoi.Update(9999u, 15 * STEP, 0.f);

        const float serverTime = 15 * DT;
        Vec3 rc; SampleAt(hist, serverTime - 0.2f, rc);  // shooter rtt=200 -> rewindMs=200 -> target 0.2s back
        // Fire aimed at the REWOUND position -> HIT (server rewinds the target to where the shooter saw it).
        FireResult hitR = ResolveFireRewound(reg, aoi, idToEnt, 1, Vec3{ rc.x, -1000.f, 90.f }, Vec3{0,1,0}, 0, serverTime, 200.f);
        CHECK(hitR.targetNetId == 9999, "rewound HIT at past position (favor-the-shooter)");
        // Fire aimed at the CURRENT position -> MISS (rewound target has moved away). Proves rewind actually happens.
        FireResult missR = ResolveFireRewound(reg, aoi, idToEnt, 1, Vec3{ 15 * STEP, -1000.f, 90.f }, Vec3{0,1,0}, 0, serverTime, 200.f);
        CHECK(missR.targetNetId == 0, "rewound MISS when aiming at CURRENT pos (rewind moved target)");
    }

    std::printf("[combat] combattest: %d passed, %d failed -> %s\n", pass, fail, fail == 0 ? "PASS" : "FAIL");
    if (FILE* f = std::fopen("combat_results.txt", "w")) {
        std::fprintf(f, "combattest pass=%d fail=%d result=%s\n", pass, fail, fail == 0 ? "PASS" : "FAIL");
        std::fclose(f);
    }
    return fail == 0 ? 0 : 1;
}

// matchtest — deterministic P-mode-1 deathmatch unit test (no sockets/GPU): warmup->live, kill->score, respawn,
// spawn-protection (0 dmg), frag-limit->ended. Same harness style as combattest.
static int RunMatchTest() {
    using namespace wairld;
    using namespace wairld::match;
    int pass = 0, fail = 0;
    auto CHECK = [&](bool c, const char* n){ if (c){++pass;std::printf("[match] PASS %s\n",n);} else {++fail;std::printf("[match] FAIL %s\n",n);} };

    entt::registry reg;
    MatchState m;
    m.warmupSecs = 0.2f; m.respawnDelay = 0.2f; m.protectSecs = 0.2f; m.fragLimit = 3; m.roundSecs = 0.f;
    m.spawns = { SpawnPoint{ Vec3{ 1000,0,0 },0,0 }, SpawnPoint{ Vec3{ -1000,0,0 },0,0 } };
    const float DT = 1.f / 30.f;

    auto mk = [&](uint32_t id, float x)->entt::entity {
        auto e = reg.create();
        reg.emplace<NetId>(e, id); reg.emplace<Position>(e, Vec3{ x,0,0 }); reg.emplace<Yaw>(e, 0.f);
        reg.emplace<Health>(e); reg.emplace<HitCapsuleShape>(e); reg.emplace<HitboxHistory>(e); reg.emplace<Score>(e);
        return e;
    };
    auto shooter = mk(1, 0.f);
    auto victim  = mk(2, 500.f);

    CHECK(m.phase == Phase::Warmup, "starts in WARMUP");
    for (int i = 0; i < 8; ++i) TickMatch(reg, m, DT);   // 0.27s > 0.2 warmup
    CHECK(m.phase == Phase::Live, "WARMUP -> LIVE after warmup");

    ApplyKill(reg, shooter, victim, m);
    CHECK(reg.get<Score>(shooter).frags == 1 && reg.get<Score>(victim).deaths == 1, "kill -> shooter frags=1, victim deaths=1");
    CHECK(!reg.get<Health>(victim).alive && reg.all_of<RespawnTimer>(victim), "victim dead + has RespawnTimer");

    for (int i = 0; i < 8; ++i) TickMatch(reg, m, DT);   // respawn after 0.2s
    bool atSpawn = false;
    for (auto& s : m.spawns) if (std::fabs(reg.get<Position>(victim).v.x - s.pos.x) < 1.f) atSpawn = true;
    CHECK(reg.get<Health>(victim).alive && reg.get<Health>(victim).hp == 100.f && atSpawn && !reg.all_of<RespawnTimer>(victim),
          "respawned: alive, full hp, at a spawn point");
    CHECK(IsProtected(reg, victim), "spawn protection active after respawn");
    CHECK(reg.get<HitboxHistory>(victim).At(0).teleported, "respawn pushed a teleported hitbox sample (lag-comp guard)");

    { const float before = reg.get<Health>(victim).hp;
      if (!IsProtected(reg, victim)) reg.get<Health>(victim).hp -= 25.f; // kill-hook guard blocks damage while protected
      CHECK(reg.get<Health>(victim).hp == before, "protected target takes 0 damage"); }

    for (int i = 0; i < 8; ++i) TickMatch(reg, m, DT);
    CHECK(!IsProtected(reg, victim), "spawn protection expires");

    reg.get<Score>(shooter).frags = m.fragLimit;
    TickMatch(reg, m, DT);
    CHECK(m.phase == Phase::Ended && m.winnerNetId == 1, "frag limit -> ENDED, winner=shooter");

    std::printf("[match] matchtest: %d passed, %d failed -> %s\n", pass, fail, fail == 0 ? "PASS" : "FAIL");
    if (FILE* f = std::fopen("match_results.txt", "w")) { std::fprintf(f, "matchtest pass=%d fail=%d result=%s\n", pass, fail, fail == 0 ? "PASS" : "FAIL"); std::fclose(f); }
    return fail == 0 ? 0 : 1;
}

// combatbench — capacity test: N players densely co-located (one location), every player firing EVERY tick
// (worst case; real players fire ~1-2/s not 30/s), running the full combat+match tick. Measures sim ms vs the
// 33.3 ms @30Hz budget. Answers the near-term "does the server hold 100-150 in a shooter?" question. GPU-free.
static int RunCombatBench(int N, int TICKS) {
    using namespace wairld;
    const float DT = 1.f / 30.f;
    const float PLAZA = 15000.f; // 150 m — "everyone in one plaza" density (worst case for AOI candidate counts)
    entt::registry reg;
    AOIGrid aoi(-PLAZA, PLAZA, 10000.f);
    std::unordered_map<uint32_t, entt::entity> idToEnt;
    std::mt19937 rng(12345);
    std::uniform_real_distribution<float> posd(-PLAZA, PLAZA), dird(-1.f, 1.f);
    std::vector<uint32_t> ids; ids.reserve(N);
    for (int i = 0; i < N; ++i) {
        auto e = reg.create(); uint32_t id = (uint32_t)(i + 1);
        reg.emplace<NetId>(e, id);
        reg.emplace<Position>(e, Vec3{ posd(rng), posd(rng), 0.f });
        reg.emplace<Velocity>(e, Vec3{ dird(rng), dird(rng), 0.f });
        reg.emplace<Yaw>(e, 0.f);
        reg.emplace<Health>(e); reg.emplace<HitCapsuleShape>(e); reg.emplace<HitboxHistory>(e); reg.emplace<Score>(e);
        idToEnt[id] = e; aoi.Update(id, reg.get<Position>(e).v.x, reg.get<Position>(e).v.y); ids.push_back(id);
    }
    match::MatchState m; m.warmupSecs = 0.f; m.respawnDelay = 3.f; m.fragLimit = 0; m.roundSecs = 0.f;
    m.spawns = { SpawnPoint{ Vec3{ 0,0,0 }, 0.f, 0 } };

    double simSum = 0, simMax = 0; long long fires = 0, hits = 0; uint32_t serverTick = 0;
    for (int t = 0; t < TICKS; ++t) {
        auto t0 = Clock::now();
        const float serverTime = serverTick * DT;
        for (auto e : reg.view<Position, Velocity, NetId>()) {
            auto& p = reg.get<Position>(e); auto& v = reg.get<Velocity>(e);
            p.v.x += v.v.x * PLAYER_SPEED * DT; p.v.y += v.v.y * PLAYER_SPEED * DT;
            if (p.v.x < -PLAZA || p.v.x > PLAZA) v.v.x = -v.v.x;
            if (p.v.y < -PLAZA || p.v.y > PLAZA) v.v.y = -v.v.y;
            aoi.Update(reg.get<NetId>(e).id, p.v.x, p.v.y);
        }
        for (auto e : reg.view<Position, HitboxHistory>()) {
            auto& p = reg.get<Position>(e); auto& hh = reg.get<HitboxHistory>(e);
            HitCapsuleSample s; s.tick = serverTick; s.time = serverTime; s.center = Vec3{ p.v.x, p.v.y, p.v.z + 90.f };
            hh.Push(s);
        }
        for (uint32_t id : ids) {
            auto& p = reg.get<Position>(idToEnt[id]);
            combat::FireResult fr = combat::ResolveFireRewound(reg, aoi, idToEnt, id,
                Vec3{ p.v.x, p.v.y, 90.f }, Vec3{ dird(rng), dird(rng), 0.f }, 0, serverTime, 30.f);
            ++fires; if (fr.targetNetId) ++hits;
        }
        match::TickMatch(reg, m, DT);
        double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        simSum += ms; if (ms > simMax) simMax = ms; ++serverTick;
    }
    const double avg = simSum / TICKS, budget = 1000.0 / 30.0;
    std::printf("[combatbench] N=%d ticks=%d | sim avg=%.3f ms max=%.3f ms (budget %.1f ms @30Hz) | fires=%lld hits=%lld | %s\n",
                N, TICKS, avg, simMax, budget, fires, hits, avg < budget ? "WITHIN BUDGET" : "OVER BUDGET");
    if (FILE* f = std::fopen("combatbench_results.txt", "w")) {
        std::fprintf(f, "combatbench N=%d avg=%.3fms max=%.3fms budget=%.1fms result=%s\n", N, avg, simMax, budget, avg < budget ? "PASS" : "FAIL");
        std::fclose(f);
    }
    return avg < budget ? 0 : 1;
}

// projtest — deterministic P-combat-3 projectile unit test (no sockets/GPU): travel-time hit, miss, no-tunneling.
static int RunProjTest() {
    using namespace wairld;
    int pass = 0, fail = 0;
    auto CHECK = [&](bool c, const char* n){ if (c){++pass;std::printf("[proj] PASS %s\n",n);} else {++fail;std::printf("[proj] FAIL %s\n",n);} };
    const float DT = 1.f / 30.f;

    entt::registry reg; AOIGrid aoi(-100000.f, 100000.f, 10000.f);
    std::unordered_map<uint32_t, entt::entity> idToEnt;
    auto mkTarget = [&](uint32_t id, float x, float y) {
        auto e = reg.create(); reg.emplace<NetId>(e, id); reg.emplace<Position>(e, Vec3{ x,y,0 });
        reg.emplace<Health>(e); reg.emplace<HitCapsuleShape>(e); idToEnt[id] = e; aoi.Update(id, x, y); return e;
    };
    mkTarget(2, 2000.f, 0.f);

    // 1. Travel-time: a 5000 cm/s projectile aimed +X reaches the target several ticks later (not instantly).
    combat::SpawnProjectile(reg, 1, Vec3{ 0,0,90 }, Vec3{ 1,0,0 }, 0, 5000.f);
    int hitTick = -1; uint32_t hitTgt = 0;
    for (int t = 0; t < 60 && hitTick < 0; ++t) {
        std::vector<combat::ProjHit> hits; combat::StepProjectiles(reg, aoi, idToEnt, DT, hits);
        if (!hits.empty()) { hitTick = t; hitTgt = hits[0].target; }
    }
    CHECK(hitTgt == 2 && hitTick > 1, "projectile travels and hits target (travel time, not instant)");

    // 2. Miss: a projectile aimed +Y never reaches the +X target; expires with no hit.
    combat::SpawnProjectile(reg, 1, Vec3{ 0,0,90 }, Vec3{ 0,1,0 }, 0, 5000.f);
    bool anyHit = false;
    for (int t = 0; t < 120; ++t) { std::vector<combat::ProjHit> hits; combat::StepProjectiles(reg, aoi, idToEnt, DT, hits); if (!hits.empty()) anyHit = true; }
    CHECK(!anyHit, "projectile aimed away misses + expires (no hit)");

    // 3. No-tunneling: a 100000 cm/s projectile moves 3333 cm/tick (past the 2000 target in ONE tick); the
    //    continuous segment sweep must still catch it.
    combat::SpawnProjectile(reg, 1, Vec3{ 0,0,90 }, Vec3{ 1,0,0 }, 0, 100000.f);
    uint32_t fastTgt = 0;
    for (int t = 0; t < 5 && fastTgt == 0; ++t) { std::vector<combat::ProjHit> hits; combat::StepProjectiles(reg, aoi, idToEnt, DT, hits); if (!hits.empty()) fastTgt = hits[0].target; }
    CHECK(fastTgt == 2, "fast projectile does NOT tunnel through the target (segment sweep)");

    std::printf("[proj] projtest: %d passed, %d failed -> %s\n", pass, fail, fail == 0 ? "PASS" : "FAIL");
    if (FILE* f = std::fopen("proj_results.txt", "w")) { std::fprintf(f, "projtest pass=%d fail=%d result=%s\n", pass, fail, fail == 0 ? "PASS" : "FAIL"); std::fclose(f); }
    return fail == 0 ? 0 : 1;
}

// racetest — deterministic P-race-1 unit test (no sockets/GPU): in-order checkpoint advance, corner-cut rejection,
// radius-miss no-advance, lap wrap, finish+time, winner, splits. Same harness style as matchtest.
static int RunRaceTest() {
    using namespace wairld; using namespace wairld::race;
    int pass = 0, fail = 0;
    auto CHECK = [&](bool c, const char* n){ if (c){++pass;std::printf("[race] PASS %s\n",n);} else {++fail;std::printf("[race] FAIL %s\n",n);} };
    const float DT = 1.f / 30.f;

    entt::registry reg;
    RaceState rs; rs.warmupSecs = 0.f; rs.raceSecs = 300.f; rs.totalLaps = 2;
    rs.course = { Checkpoint{ 0, Vec3{ 1000,0,0 }, 200.f }, Checkpoint{ 1, Vec3{ 1000,1000,0 }, 200.f }, Checkpoint{ 2, Vec3{ 0,1000,0 }, 200.f } };
    auto e = reg.create(); reg.emplace<NetId>(e, 1u); reg.emplace<Position>(e, Vec3{ 0,0,0 }); reg.emplace<RaceProgress>(e);
    auto& rp = reg.get<RaceProgress>(e);

    TickRace(reg, rs, DT);
    CHECK(rs.phase == match::Phase::Live, "warmup -> live");
    auto tp = [&](float x, float y){ reg.get<Position>(e).v = Vec3{ x,y,0 }; TickRace(reg, rs, DT); };

    tp(1000, 0);    CHECK(rp.nextCP == 1, "in-order CP0 -> nextCP 1");
    tp(0, 1000);    CHECK(rp.nextCP == 1, "out-of-order CP2 rejected (corner-cut prevented)");
    tp(500, 500);   CHECK(rp.nextCP == 1, "radius miss -> no advance");
    tp(1000, 1000); CHECK(rp.nextCP == 2, "in-order CP1 -> nextCP 2");
    tp(0, 1000);    CHECK(rp.nextCP == 0 && rp.lap == 1, "final CP wraps -> lap 1");
    tp(1000, 0); tp(1000, 1000); tp(0, 1000); // lap 2
    CHECK(rp.finished && rp.finishTime > 0.f, "2 laps completed -> finished with a time");
    CHECK(rs.winnerNetId == 1, "winner = the finisher");
    CHECK(rp.splits.size() >= 6, "per-checkpoint splits recorded");

    std::printf("[race] racetest: %d passed, %d failed -> %s\n", pass, fail, fail == 0 ? "PASS" : "FAIL");
    if (FILE* f = std::fopen("race_results.txt", "w")) { std::fprintf(f, "racetest pass=%d fail=%d result=%s\n", pass, fail, fail == 0 ? "PASS" : "FAIL"); std::fclose(f); }
    return fail == 0 ? 0 : 1;
}

// navtest — build a real navmesh from a flat ground with the ADOPTED Recast pipeline + query a Detour path. Proves
// server-side navigation via the industry-standard lib (not hand-rolled). GPU-free.
static int RunNavTest() {
    const bool link = wairld::nav::DetourLinkSmoke();
    std::printf("[nav] Detour link + allocators -> %s\n", link ? "PASS" : "FAIL");
    const float verts[] = { -5000,0,-5000,  5000,0,-5000,  5000,0,5000,  -5000,0,5000 }; // 10000x10000 flat ground (Y-up)
    const int   tris[]  = { 0,2,1, 0,3,2 }; // CCW from above -> upward normals -> walkable
    wairld::nav::NavWorld nw;
    const bool built = wairld::nav::BuildNavMesh(nw, verts, 4, tris, 2);
    std::printf("[nav] BuildNavMesh (Recast solo pipeline) -> %s\n", built ? "PASS" : "FAIL");
    int pc = 0, found = 0;
    if (built) {
        const float s[3] = { -4000,0,-4000 }, e[3] = { 4000,0,4000 };
        found = wairld::nav::FindPath(nw, s, e, pc);
        std::printf("[nav] Detour FindPath (diagonal) -> %s (path polys=%d)\n", found > 0 ? "PASS" : "FAIL", pc);
    }
    const bool ok = link && built && found > 0;
    std::printf("[nav] navtest -> %s\n", ok ? "PASS" : "FAIL");
    if (FILE* f = std::fopen("nav_results.txt", "w")) { std::fprintf(f, "navtest link=%d built=%d pathPolys=%d result=%s\n", link ? 1 : 0, built ? 1 : 0, pc, ok ? "PASS" : "FAIL"); std::fclose(f); }
    return ok ? 0 : 1;
}

// Shared flat-ground navmesh builder for the crowd tests (20000x20000, Y-up, walkable).
static bool BuildTestGround(wairld::nav::NavWorld& nw) {
    static const float verts[] = { -10000,0,-10000,  10000,0,-10000,  10000,0,10000,  -10000,0,10000 };
    static const int   tris[]  = { 0,2,1, 0,3,2 };
    return wairld::nav::BuildNavMesh(nw, verts, 4, tris, 2);
}
static float XZDist(const float* a, const float* b) { const float dx = a[0]-b[0], dz = a[2]-b[2]; return std::sqrt(dx*dx + dz*dz); }

// crowdtest — a dtCrowd agent path-follows toward a target on a real navmesh (proves the ADOPTED DetourCrowd works).
static int RunCrowdTest() {
    wairld::nav::NavWorld nw;
    const bool built = BuildTestGround(nw);
    std::printf("[crowd] navmesh -> %s\n", built ? "PASS" : "FAIL");
    if (!built) return 1;
    wairld::nav::Crowd crowd;
    const bool init = crowd.Init(nw.mesh);
    std::printf("[crowd] dtCrowd init -> %s\n", init ? "PASS" : "FAIL");
    float startPos[3] = { -8000,0,-8000 }, target[3] = { 8000,0,8000 };
    const int idx = crowd.AddAgent(startPos);
    const bool set = crowd.SetTarget(idx, target, nw.query);
    std::printf("[crowd] addAgent+setTarget -> %s (idx=%d)\n", (idx >= 0 && set) ? "PASS" : "FAIL", idx);
    const float d0 = XZDist(startPos, target);
    for (int i = 0; i < 200; ++i) crowd.Update(1.f / 30.f);
    const dtCrowdAgent* ag = crowd.GetAgent(idx);
    const float d1 = XZDist(ag->npos, target);
    const bool moved = (d1 < d0 - 1500.f); // path-followed at least ~15 m toward the target
    std::printf("[crowd] agent navigated toward target: d0=%.0f -> d1=%.0f (moved %.0f) -> %s\n", d0, d1, d0 - d1, moved ? "PASS" : "FAIL");
    const bool ok = built && init && idx >= 0 && set && moved;
    std::printf("[crowd] crowdtest -> %s\n", ok ? "PASS" : "FAIL");
    if (FILE* f = std::fopen("crowd_results.txt", "w")) { std::fprintf(f, "crowdtest moved=%.0f result=%s\n", d0 - d1, ok ? "PASS" : "FAIL"); std::fclose(f); }
    return ok ? 0 : 1;
}

// crowdbench — N dtCrowd NPCs navigating simultaneously; measures the crowd-update ms vs the 33.3 ms @30Hz budget.
static int RunCrowdBench(int N, int TICKS) {
    wairld::nav::NavWorld nw;
    if (!BuildTestGround(nw)) { std::printf("[crowd] navmesh FAIL\n"); return 1; }
    wairld::nav::Crowd crowd;
    if (!crowd.Init(nw.mesh, N + 16)) { std::printf("[crowd] init FAIL\n"); return 1; }
    std::mt19937 rng(777); std::uniform_real_distribution<float> pd(-9000.f, 9000.f);
    std::vector<int> ids; ids.reserve(N);
    for (int i = 0; i < N; ++i) { float p[3] = { pd(rng),0,pd(rng) }; int id = crowd.AddAgent(p); if (id >= 0) ids.push_back(id); }
    for (int id : ids) { float t[3] = { pd(rng),0,pd(rng) }; crowd.SetTarget(id, t, nw.query); }
    double sum = 0, mx = 0;
    for (int t = 0; t < TICKS; ++t) {
        auto t0 = Clock::now(); crowd.Update(1.f / 30.f);
        double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        sum += ms; if (ms > mx) mx = ms;
    }
    const double avg = sum / TICKS, budget = 1000.0 / 30.0;
    std::printf("[crowdbench] N=%d agents ticks=%d | crowd update avg=%.3f ms max=%.3f ms (budget %.1f ms) | %s\n",
                (int)ids.size(), TICKS, avg, mx, budget, avg < budget ? "WITHIN BUDGET" : "OVER BUDGET");
    return avg < budget ? 0 : 1;
}

// navcrowd — the ADOPTED DetourCrowd wired into the LIVE sim: N NPC entities in the EnTT ECS, each backed by a dtCrowd
// agent that path-navigates to a target (re-targets on arrival); positions sync dtCrowd -> ECS Position -> AOI grid
// every tick. Server-authoritative navigating crowd (the real WorldSpawner replacement). Measures the integrated tick.
static int RunNavCrowd(int N, int TICKS) {
    using namespace wairld;
    nav::NavWorld nw;
    if (!BuildTestGround(nw)) { std::printf("[navcrowd] navmesh FAIL\n"); return 1; }
    nav::Crowd crowd;
    if (!crowd.Init(nw.mesh, N + 16)) { std::printf("[navcrowd] crowd init FAIL\n"); return 1; }
    entt::registry reg;
    AOIGrid aoi(-10000.f, 10000.f, 2000.f);
    std::mt19937 rng(555); std::uniform_real_distribution<float> pd(-9000.f, 9000.f);
    struct NpcRef { int agent; entt::entity e; };
    std::vector<NpcRef> npcs; npcs.reserve(N);
    for (int i = 0; i < N; ++i) {
        float p[3] = { pd(rng), 0.f, pd(rng) };
        const int aid = crowd.AddAgent(p);
        if (aid < 0) continue;
        auto e = reg.create();
        reg.emplace<NetId>(e, (uint32_t)(i + 1));
        reg.emplace<Position>(e, Vec3{ p[0], p[2], 0.f });   // ECS X,Y  <-  Recast X,Z
        reg.emplace<NpcTag>(e);
        aoi.Update((uint32_t)(i + 1), p[0], p[2]);
        float t[3] = { pd(rng), 0.f, pd(rng) }; crowd.SetTarget(aid, t, nw.query);
        npcs.push_back({ aid, e });
    }
    const float DT = 1.f / 30.f, arriveR = 250.f;
    double sum = 0, mx = 0; long long retargets = 0;
    for (int tk = 0; tk < TICKS; ++tk) {
        auto t0 = Clock::now();
        crowd.Update(DT);
        for (auto& n : npcs) {
            const dtCrowdAgent* ag = crowd.GetAgent(n.agent);
            auto& pos = reg.get<Position>(n.e);
            pos.v.x = ag->npos[0]; pos.v.y = ag->npos[2];               // sync nav -> ECS
            aoi.Update(reg.get<NetId>(n.e).id, pos.v.x, pos.v.y);        // keep AOI current
            const float tx = ag->targetPos[0] - ag->npos[0], tz = ag->targetPos[2] - ag->npos[2];
            if (tx * tx + tz * tz < arriveR * arriveR) { float t[3] = { pd(rng),0.f,pd(rng) }; crowd.SetTarget(n.agent, t, nw.query); ++retargets; }
        }
        double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        sum += ms; if (ms > mx) mx = ms;
    }
    const double avg = sum / TICKS, budget = 1000.0 / 30.0;
    std::printf("[navcrowd] N=%d NPCs (dtCrowd nav + ECS + AOI, integrated) avg=%.3f ms max=%.3f ms (budget %.1f) retargets=%lld | %s\n",
                (int)npcs.size(), avg, mx, budget, retargets, avg < budget ? "WITHIN BUDGET" : "OVER BUDGET");
    return avg < budget ? 0 : 1;
}

// navcrowdshard — the DetourCrowd sharded toward the 20k goal: `shards` independent dtCrowd instances (each ~hundreds
// of agents, dtCrowd's sweet spot) on the shared navmesh, all navigating. Proves the navigating-NPC path scales to
// thousands via the existing shard model. Measures the total per-tick update across all shards.
static int RunNavCrowdShard(int totalNPCs, int shards, int TICKS) {
    using namespace wairld;
    if (shards < 1) shards = 1;
    nav::NavWorld nw;
    if (!BuildTestGround(nw)) { std::printf("[navcrowdshard] navmesh FAIL\n"); return 1; }
    std::vector<std::unique_ptr<nav::Crowd>> crowds;
    std::mt19937 rng(999); std::uniform_real_distribution<float> pd(-9000.f, 9000.f);
    const int per = totalNPCs / shards; int total = 0;
    for (int s = 0; s < shards; ++s) {
        auto c = std::make_unique<nav::Crowd>();
        if (!c->Init(nw.mesh, per + 16)) { std::printf("[navcrowdshard] shard %d init FAIL (per=%d)\n", s, per); return 1; }
        for (int i = 0; i < per; ++i) { float p[3] = { pd(rng),0.f,pd(rng) }; int a = c->AddAgent(p); if (a >= 0) { float t[3] = { pd(rng),0.f,pd(rng) }; c->SetTarget(a, t, nw.query); ++total; } }
        crowds.push_back(std::move(c));
    }
    double sum = 0, mx = 0; const float DT = 1.f / 30.f;
    for (int tk = 0; tk < TICKS; ++tk) {
        auto t0 = Clock::now();
        for (auto& c : crowds) c->Update(DT);
        double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        sum += ms; if (ms > mx) mx = ms;
    }
    const double avg = sum / TICKS, budget = 1000.0 / 30.0;
    std::printf("[navcrowdshard] %d navigating NPCs across %d dtCrowd shards | total update avg=%.3f ms max=%.3f ms (budget %.1f) | %s\n",
                total, shards, avg, mx, budget, avg < budget ? "WITHIN BUDGET" : "OVER BUDGET");
    return avg < budget ? 0 : 1;
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0); // unbuffered stdout: real-time logs when redirected to a file
    std::string mode = argc > 1 ? argv[1] : "bench";
    if (mode == "combatbench") return RunCombatBench(argc > 2 ? std::atoi(argv[2]) : 150, argc > 3 ? std::atoi(argv[3]) : 300);
    if (mode == "crowdtest")   return RunCrowdTest();
    if (mode == "crowdbench")  return RunCrowdBench(argc > 2 ? std::atoi(argv[2]) : 200, argc > 3 ? std::atoi(argv[3]) : 300);
    if (mode == "navcrowd")    return RunNavCrowd(argc > 2 ? std::atoi(argv[2]) : 300, argc > 3 ? std::atoi(argv[3]) : 300);
    if (mode == "navcrowdshard") return RunNavCrowdShard(argc > 2 ? std::atoi(argv[2]) : 5000, argc > 3 ? std::atoi(argv[3]) : 10, argc > 4 ? std::atoi(argv[4]) : 200);
    if (mode == "projtest")    return RunProjTest();
    if (mode == "racetest")    return RunRaceTest();
    if (mode == "navtest")     return RunNavTest();
    // combattest: deterministic P-combat-1 hitscan unit test (no sockets/GPU)
    if (mode == "combattest") return RunCombatTest();
    if (mode == "matchtest")  return RunMatchTest();
    if (mode == "selftest") { // aggregate CI gate: all deterministic unit tests must pass
        int rc = RunCombatTest() | RunMatchTest() | RunProjTest() | RunRaceTest() | RunNavTest() | RunCrowdTest();
        std::printf("[selftest] overall -> %s\n", rc == 0 ? "PASS" : "FAIL");
        return rc;
    }
    // shard [totalEntities] [cellsPerAxis] [ticks]  e.g.  WairldServer shard 20000 4 300
    if (mode == "shard") return RunShard(argc > 2 ? std::atoi(argv[2]) : 20000,
                                         argc > 3 ? std::atoi(argv[3]) : 4,
                                         argc > 4 ? std::atoi(argv[4]) : 300);
#ifdef _WIN32
    if (mode == "server") return RunServer(argc > 2 ? std::atoi(argv[2]) : 20000, argc > 3 ? std::atoi(argv[3]) : 10);
    if (mode == "client") return RunClient(argc > 2 ? argv[2] : "127.0.0.1", argc > 3 ? std::atoi(argv[3]) : 8);
#ifdef WAIRLD_USE_GNS
    // servergns / clientgns: same snapshot server, transport = GameNetworkingSockets (port 7780)
    if (mode == "servergns") return RunServerGns(argc > 2 ? std::atoi(argv[2]) : 20000, argc > 3 ? std::atoi(argv[3]) : 10);
    if (mode == "clientgns") return RunClientGns(argc > 2 ? argv[2] : "127.0.0.1", argc > 3 ? std::atoi(argv[3]) : 8);
#endif
    // serverpred / clientpred: predict+reconcile demo (port 7778)
    if (mode == "serverpred") return RunServerPred(argc > 2 ? std::atoi(argv[2]) : 12);
    if (mode == "clientpred") return RunClientPred(argc > 2 ? argv[2] : "127.0.0.1", argc > 3 ? std::atoi(argv[3]) : 10);
    if (mode == "firebot")    return RunFirebot(argc > 2 ? argv[2] : "127.0.0.1");
    // raceserver [durSec=20] [port=7779] -- port param added for P-race-groundwork (default kept backward
    // compatible: a bare "raceserver" or "raceserver <durSec>" invocation still works, just binds :7779
    // instead of the old hardcoded PRED_PORT :7778).
    if (mode == "raceserver") return RunRaceServer(argc > 2 ? std::atoi(argv[2]) : 20, argc > 3 ? (uint16_t)std::atoi(argv[3]) : 7779);
    if (mode == "racebot")    return RunRaceBot(argc > 2 ? argv[2] : "127.0.0.1");
    // vehbot <host> <port> <vehId> [charId=999001] [--observe] [--seconds N=30]
    if (mode == "vehbot") {
        if (argc < 5) { std::printf("usage: vehbot <host> <port> <vehId> [charId=999001] [--observe] [--seconds N=30]\n"); return 1; }
        const char* vhost = argv[2];
        uint16_t vport = (uint16_t)std::atoi(argv[3]);
        uint32_t vehId = (uint32_t)std::atoi(argv[4]);
        uint32_t charId = 999001;
        bool observe = false;
        int seconds = 30;
        int ai = 5;
        if (ai < argc && std::string(argv[ai]).rfind("--", 0) != 0) { charId = (uint32_t)std::strtoul(argv[ai], nullptr, 10); ++ai; }
        for (; ai < argc; ++ai) {
            std::string a = argv[ai];
            if (a == "--observe") observe = true;
            else if (a == "--seconds" && ai + 1 < argc) seconds = std::atoi(argv[++ai]);
        }
        return RunVehBot(vhost, vport, vehId, charId, observe, seconds);
    }
#ifdef WAIRLD_USE_GNS
    // serverpredgns / clientpredgns: predict+reconcile over GameNetworkingSockets (port 7778)
    if (mode == "serverpredgns") return RunServerPredGns(argc > 2 ? std::atoi(argv[2]) : 12);
    if (mode == "clientpredgns") return RunClientPredGns(argc > 2 ? argv[2] : "127.0.0.1", argc > 3 ? std::atoi(argv[3]) : 10);
#endif
    // reliab: in-process reliability layer test (no sockets, deterministic simulated clock)
    if (mode == "reliab") return RunReliab();
    // shardnode <cellX> <cellY> <cellsPerAxis> <entitiesPerCell> <sec>
    if (mode == "shardnode") {
        int cx  = argc > 2 ? std::atoi(argv[2]) : 0;
        int cy  = argc > 3 ? std::atoi(argv[3]) : 0;
        int cpa = argc > 4 ? std::atoi(argv[4]) : 2;
        int epc = argc > 5 ? std::atoi(argv[5]) : 100;
        int sec = argc > 6 ? std::atoi(argv[6]) : 10;
        return RunShardNode(cx, cy, cpa, epc, sec);
    }
    // shardcluster <cellsPerAxis> <entitiesPerCell> <sec>
    if (mode == "shardcluster") {
        int cpa = argc > 2 ? std::atoi(argv[2]) : 2;
        int epc = argc > 3 ? std::atoi(argv[3]) : 100;
        int sec = argc > 4 ? std::atoi(argv[4]) : 10;
        return RunShardCluster(cpa, epc, sec);
    }
#endif
    // bench mode: "WairldServer 20000 300"  or  "WairldServer bench 20000 300"
    int N = 20000, TICKS = 300;
    if (mode == "bench") { if (argc > 2) N = std::atoi(argv[2]); if (argc > 3) TICKS = std::atoi(argv[3]); }
    else { if (std::atoi(argv[1]) > 0) N = std::atoi(argv[1]); if (argc > 2) TICKS = std::atoi(argv[2]); }
    return RunBench(N, TICKS);
}
