// Minimal Winsock UDP transport (zero external deps). Datagram = [seq:u32][ack:u32][payload].
// Production swap-in: ValveSoftware/GameNetworkingSockets (adds crypto + congestion control).
#pragma once
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace wairld::net {

inline bool InitSockets() {
    WSADATA w; return WSAStartup(MAKEWORD(2, 2), &w) == 0;
}
inline void ShutdownSockets() { WSACleanup(); }

struct Endpoint {
    sockaddr_in addr{};
    bool operator==(const Endpoint& o) const {
        return addr.sin_addr.s_addr == o.addr.sin_addr.s_addr && addr.sin_port == o.addr.sin_port;
    }
    std::string Key() const {
        return std::to_string(addr.sin_addr.s_addr) + ":" + std::to_string(addr.sin_port);
    }
};

class UdpSocket {
public:
    bool Open(uint16_t bindPort /*0 = ephemeral*/) {
        Sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (Sock == INVALID_SOCKET) return false;
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = INADDR_ANY; a.sin_port = htons(bindPort);
        if (::bind(Sock, (sockaddr*)&a, sizeof(a)) == SOCKET_ERROR) return false;
        u_long nb = 1; ::ioctlsocket(Sock, FIONBIO, &nb); // non-blocking
        return true;
    }
    void Close() { if (Sock != INVALID_SOCKET) { ::closesocket(Sock); Sock = INVALID_SOCKET; } }

    int SendTo(const Endpoint& to, const uint8_t* data, int len) {
        return ::sendto(Sock, (const char*)data, len, 0, (const sockaddr*)&to.addr, sizeof(to.addr));
    }
    // Returns payload length, or -1 if nothing pending. Fills 'from'.
    int RecvFrom(Endpoint& from, uint8_t* buf, int cap) {
        int fl = sizeof(from.addr);
        int n = ::recvfrom(Sock, (char*)buf, cap, 0, (sockaddr*)&from.addr, &fl);
        return n == SOCKET_ERROR ? -1 : n;
    }
    static Endpoint Resolve(const char* host, uint16_t port) {
        Endpoint e{}; e.addr.sin_family = AF_INET; e.addr.sin_port = htons(port);
        ::inet_pton(AF_INET, host, &e.addr.sin_addr);
        return e;
    }
private:
    SOCKET Sock = INVALID_SOCKET;
};

} // namespace wairld::net
#endif // _WIN32
