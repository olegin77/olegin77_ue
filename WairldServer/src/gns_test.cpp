// Minimal GameNetworkingSockets link/init test — confirms vcpkg GNS compiles + links with our cl.exe toolchain
// before wiring it into the server (#19). Build: see the cl line in the commit / _gns_build.log.
#include <steam/steamnetworkingsockets.h>
#include <steam/isteamnetworkingutils.h>
#include <cstdio>

int main() {
    SteamNetworkingErrMsg errMsg;
    if (!GameNetworkingSockets_Init(nullptr, errMsg)) {
        std::printf("[gns_test] GameNetworkingSockets_Init FAILED: %s\n", errMsg);
        return 1;
    }
    ISteamNetworkingSockets* sockets = SteamNetworkingSockets();
    ISteamNetworkingUtils*   utils   = SteamNetworkingUtils();
    std::printf("[gns_test] GNS init OK. ISteamNetworkingSockets=%p ISteamNetworkingUtils=%p\n",
                (void*)sockets, (void*)utils);
    // sanity: query local timestamp via utils
    if (utils) {
        SteamNetworkingMicroseconds t = utils->GetLocalTimestamp();
        std::printf("[gns_test] local timestamp = %lld us\n", (long long)t);
    }
    GameNetworkingSockets_Kill();
    std::printf("[gns_test] GNS shutdown OK — LINK+INIT SUCCESS.\n");
    return 0;
}
