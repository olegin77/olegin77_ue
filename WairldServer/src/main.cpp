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

    struct PredClient {
        wairld::net::Endpoint ep;
        uint32_t netId = 0;
        uint32_t lastProcessedSeq = 0;
        long long inputsApplied = 0;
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

    while (std::chrono::duration<double>(Clock::now() - start).count() < durSec) {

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
                    idToEnt[nc.netId] = e;
                    clients.push_back(std::move(nc));
                    pc = &clients.back();
                    std::printf("[serverpred] client connected -> netId=%u\n", pc->netId);
                    continue;
                }

                if (!pc) continue; // unknown sender before HELLO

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
                        pc->lastProcessedSeq = seq;
                        ++pc->inputsApplied;
                        ++totalInputsApplied;
                    }
                }
            }
        }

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

        if (totalInputsApplied % 30 == 0 && !clients.empty()) {
            auto& pc = clients[0];
            auto e  = idToEnt[pc.netId];
            auto& pos = reg.get<wairld::Position>(e);
            std::printf("[serverpred] lastSeq=%u inputsApplied=%lld pos=(%.1f,%.1f)\n",
                        pc.lastProcessedSeq, pc.inputsApplied, pos.v.x, pos.v.y);
        }

        nextTick += std::chrono::milliseconds(33);
        std::this_thread::sleep_until(nextTick);
    }

    std::printf("[serverpred] done: %lld inputs applied from %zu client(s)\n",
                totalInputsApplied, clients.size());
    sock.Close(); ShutdownSockets(); return 0;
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

int main(int argc, char** argv) {
    std::string mode = argc > 1 ? argv[1] : "bench";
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
