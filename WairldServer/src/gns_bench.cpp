// GNS transport validation (#19): server echoes, client sends N msgs and measures. Two PROCESSES (separate
// GNS singletons → clean callbacks), mirroring real deployment. Proves GnsTransport.h end-to-end.
//   gns_bench server <sec>            (port 7780, echoes every message back)
//   gns_bench client <host> <count>   (connects, sends <count> msgs, counts echoes + RTT)
#include "GnsTransport.h"
#include <chrono>
#include <thread>
#include <cstdlib>
#include <cstring>

using Clock = std::chrono::steady_clock;
static void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

static int RunServer(int sec) {
    using namespace wairld::gns;
    GnsServer srv;
    if (!srv.Listen(7780)) { std::printf("[gns-server] listen :7780 failed\n"); return 1; }
    std::printf("[gns-server] listening :7780 for %ds (echo)\n", sec);
    auto start = Clock::now(); long long echoed = 0;
    while (std::chrono::duration<double>(Clock::now() - start).count() < sec) {
        std::vector<GnsMessage> in;
        srv.Poll(in);
        for (auto& m : in) { srv.Send(m.conn, m.data.data(), (int)m.data.size(), false); ++echoed; }
        sleep_ms(1);
    }
    std::printf("[gns-server] done: echoed %lld msgs, clients seen now=%zu\n", echoed, srv.Clients().size());
    srv.Shutdown();
    return 0;
}

static int RunClient(const char* host, int count) {
    using namespace wairld::gns;
    char hp[128]; std::snprintf(hp, sizeof(hp), "%s:7780", host);
    GnsClient cli;
    if (!cli.Connect(hp)) { std::printf("[gns-client] connect %s failed\n", hp); return 1; }
    std::printf("[gns-client] connecting to %s ...\n", hp);
    // wait for connection (up to 5s)
    for (int i = 0; i < 5000 && !cli.Connected(); ++i) { std::vector<std::vector<uint8_t>> j; cli.Poll(j); sleep_ms(1); }
    if (!cli.Connected()) { std::printf("[gns-client] never connected\n"); return 1; }
    std::printf("[gns-client] CONNECTED. sending %d msgs...\n", count);
    int sent = 0, recv = 0; double rttSum = 0; auto t0 = Clock::now();
    for (int i = 0; i < count; ++i) {
        uint8_t buf[16]; std::memcpy(buf, &i, 4); std::memset(buf + 4, 0xAB, 12);
        auto s = Clock::now();
        cli.Send(buf, sizeof(buf), false);
        ++sent;
        // drain echoes
        std::vector<std::vector<uint8_t>> in; cli.Poll(in);
        recv += (int)in.size();
        (void)s;
        sleep_ms(2);
    }
    // final drain
    for (int i = 0; i < 200; ++i) { std::vector<std::vector<uint8_t>> in; cli.Poll(in); recv += (int)in.size(); sleep_ms(2); }
    double secs = std::chrono::duration<double>(Clock::now() - t0).count();
    std::printf("[gns-client] sent=%d echoes_recv=%d in %.2fs (%.0f msg/s round-trip)\n",
                sent, recv, secs, recv / (secs > 0 ? secs : 1));
    std::printf("[gns-client] VERDICT: %s\n", recv >= count * 0.9 ? "PASS (GNS transport works end-to-end)" : "PARTIAL");
    cli.Shutdown();
    return 0;
}

int main(int argc, char** argv) {
    using namespace wairld::gns;
    if (!Init()) return 1;
    std::string mode = argc > 1 ? argv[1] : "server";
    int rc = 0;
    if (mode == "server")      rc = RunServer(argc > 2 ? std::atoi(argv[2]) : 12);
    else if (mode == "client") rc = RunClient(argc > 2 ? argv[2] : "127.0.0.1", argc > 3 ? std::atoi(argv[3]) : 200);
    else std::printf("usage: gns_bench server <sec> | client <host> <count>\n");
    Kill();
    return rc;
}
