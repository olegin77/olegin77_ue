// udpsim — deterministic bidirectional UDP proxy for network-condition emulation over the raw-FSocket
// relay transport. DESIGN.md §6: UE's FPacketSimulationSettings (PktLag/PktLoss/PktJitter) is enforced
// inside UNetConnection, which requires a NetDriver -- our transport (raw FSocket SendTo/RecvFrom on both
// the WairldServer relay and the WairldNet client) is invisible to it. This standalone proxy sits between
// a client and WairldServer instead, so lag/jitter/loss can be exercised on the real relay traffic.
//
// Usage: udpsim <listenPort> <fwdHost> <fwdPort> [--lag ms=0] [--jitter ms=0] [--loss pct=0] [--seed n=42]
//
// NAT-style: the first datagram received on the listen socket fixes the "client" endpoint; every
// datagram after that is relayed both ways through a due-time-sorted delay queue (lag + uniform
// [-jitter,+jitter]) with seeded Bernoulli loss (deterministic given --seed). Single-threaded select()
// loop, winsock -- same zero-dependency style as the rest of WairldServer.
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using Clock = std::chrono::steady_clock;

namespace {

// One in-flight datagram sitting in the delay queue, waiting for its due time.
struct QueuedPacket {
    std::vector<uint8_t> data;
    sockaddr_in to{};
    Clock::time_point due;
    bool toClient = false; // true -> deliver out the listen socket to the fixed client addr; false -> to fwd target
};

bool AddrEq(const sockaddr_in& a, const sockaddr_in& b) {
    return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0); // unbuffered: real-time logs when redirected to a file
    if (argc < 4) {
        std::printf("usage: udpsim <listenPort> <fwdHost> <fwdPort> [--lag ms=0] [--jitter ms=0] [--loss pct=0] [--seed n=42]\n");
        return 1;
    }
    const uint16_t listenPort = (uint16_t)std::atoi(argv[1]);
    const char* fwdHost = argv[2];
    const uint16_t fwdPort = (uint16_t)std::atoi(argv[3]);
    double lagMs = 0.0, jitterMs = 0.0, lossPct = 0.0;
    unsigned seed = 42;
    for (int i = 4; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--lag" && i + 1 < argc) lagMs = std::atof(argv[++i]);
        else if (a == "--jitter" && i + 1 < argc) jitterMs = std::atof(argv[++i]);
        else if (a == "--loss" && i + 1 < argc) lossPct = std::atof(argv[++i]);
        else if (a == "--seed" && i + 1 < argc) seed = (unsigned)std::atoi(argv[++i]);
    }
    std::printf("[udpsim] listen:%u -> %s:%u  lag=%.0fms jitter=%.0fms loss=%.1f%% seed=%u\n",
                listenPort, fwdHost, fwdPort, lagMs, jitterMs, lossPct, seed);

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { std::printf("[udpsim] WSAStartup failed\n"); return 1; }

    SOCKET listenSock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in listenAddr{}; listenAddr.sin_family = AF_INET; listenAddr.sin_addr.s_addr = INADDR_ANY; listenAddr.sin_port = htons(listenPort);
    if (::bind(listenSock, (sockaddr*)&listenAddr, sizeof(listenAddr)) == SOCKET_ERROR) {
        std::printf("[udpsim] bind UDP :%u failed\n", listenPort); WSACleanup(); return 1;
    }
    u_long nb1 = 1; ::ioctlsocket(listenSock, FIONBIO, &nb1); // non-blocking

    SOCKET fwdSock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    u_long nb2 = 1; ::ioctlsocket(fwdSock, FIONBIO, &nb2);
    sockaddr_in fwdAddr{}; fwdAddr.sin_family = AF_INET; fwdAddr.sin_port = htons(fwdPort);
    ::inet_pton(AF_INET, fwdHost, &fwdAddr.sin_addr);

    sockaddr_in clientAddr{}; bool haveClient = false;

    std::mt19937 rng(seed); // seeded -> deterministic loss pattern across runs, per spec
    std::uniform_real_distribution<double> jitterD(-jitterMs, jitterMs);
    std::uniform_real_distribution<double> lossD(0.0, 100.0);

    std::vector<QueuedPacket> queue; // due-time-sorted delay queue, applied both directions
    uint8_t buf[2048];

    auto scheduleDelay = [&](const uint8_t* data, int n, bool toClient, const sockaddr_in& to) {
        if (lossD(rng) < lossPct) return; // Bernoulli loss, seeded/deterministic
        const double delay = lagMs + (jitterMs > 0.0 ? jitterD(rng) : 0.0);
        QueuedPacket p;
        p.data.assign(data, data + n);
        p.to = to;
        p.toClient = toClient;
        p.due = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(delay > 0.0 ? delay : 0.0));
        queue.push_back(std::move(p));
    };

    std::printf("[udpsim] running (Ctrl+C to stop)\n");
    for (;;) {
        fd_set rfds; FD_ZERO(&rfds); FD_SET(listenSock, &rfds); FD_SET(fwdSock, &rfds);
        timeval tv{ 0, 2000 }; // 2 ms poll -- single-threaded select loop, no worker threads
        int rc = ::select(0, &rfds, nullptr, nullptr, &tv);
        if (rc > 0) {
            if (FD_ISSET(listenSock, &rfds)) {
                sockaddr_in from{}; int fl = sizeof(from);
                int n = ::recvfrom(listenSock, (char*)buf, sizeof(buf), 0, (sockaddr*)&from, &fl);
                if (n > 0) {
                    if (!haveClient) {
                        clientAddr = from; haveClient = true;
                        char ipbuf[64]; InetNtopA(AF_INET, &from.sin_addr, ipbuf, sizeof(ipbuf));
                        std::printf("[udpsim] client fixed: %s:%u\n", ipbuf, ntohs(from.sin_port));
                    }
                    if (AddrEq(from, clientAddr)) scheduleDelay(buf, n, /*toClient=*/false, fwdAddr); // client -> server
                }
            }
            if (FD_ISSET(fwdSock, &rfds)) {
                sockaddr_in from{}; int fl = sizeof(from);
                int n = ::recvfrom(fwdSock, (char*)buf, sizeof(buf), 0, (sockaddr*)&from, &fl);
                if (n > 0 && haveClient) scheduleDelay(buf, n, /*toClient=*/true, clientAddr); // server -> client
            }
        }
        // Flush every packet whose due time has arrived (both directions share one queue).
        const auto now = Clock::now();
        for (auto it = queue.begin(); it != queue.end(); ) {
            if (it->due <= now) {
                SOCKET s = it->toClient ? listenSock : fwdSock;
                ::sendto(s, (const char*)it->data.data(), (int)it->data.size(), 0, (const sockaddr*)&it->to, sizeof(it->to));
                it = queue.erase(it);
            } else {
                ++it;
            }
        }
    }
}
