// GameNetworkingSockets transport for WairldServer (#19): production swap-in over raw Winsock UDP — adds
// encryption + congestion control + reliable/unreliable channels. Connection-oriented (listen/accept vs
// connectionless UDP), so this exposes a server (listen+pollgroup) and a client (connect). Our bit-packed
// snapshot/delta protocol + AOI ride ON TOP unchanged; GNS replaces the wire. Link: GameNetworkingSockets.lib.
#pragma once
#include <steam/steamnetworkingsockets.h>
#include <steam/isteamnetworkingutils.h>
#include <cstdint>
#include <vector>
#include <functional>
#include <cstdio>

namespace wairld::gns {

inline bool Init() {
    SteamNetworkingErrMsg err;
    if (!GameNetworkingSockets_Init(nullptr, err)) { std::printf("[gns] init failed: %s\n", err); return false; }
    return true;
}
inline void Kill() { GameNetworkingSockets_Kill(); }

// One received datagram: which connection it came from + the bytes.
struct GnsMessage { HSteamNetConnection conn; std::vector<uint8_t> data; };

// ---- shared connection-status plumbing (GNS dispatches via a global callback) -------------------------
// We route the global callback to whichever transport is currently polling (single-threaded server/client).
struct IGnsStatusSink { virtual void OnStatus(SteamNetConnectionStatusChangedCallback_t* info) = 0; };
inline IGnsStatusSink*& ActiveSink() { static IGnsStatusSink* s = nullptr; return s; }
inline void GlobalStatusCb(SteamNetConnectionStatusChangedCallback_t* info) {
    if (ActiveSink()) ActiveSink()->OnStatus(info);
}

// ---- Server: listen, accept, receive on a poll group, send per-connection ----------------------------
class GnsServer : public IGnsStatusSink {
public:
    bool Listen(uint16_t port) {
        sockets_ = SteamNetworkingSockets();
        SteamNetworkingUtils()->SetGlobalCallback_SteamNetConnectionStatusChanged(&GlobalStatusCb);
        SteamNetworkingIPAddr a; a.Clear(); a.m_port = port; // INADDR_ANY
        listen_ = sockets_->CreateListenSocketIP(a, 0, nullptr);
        pollGroup_ = sockets_->CreatePollGroup();
        return listen_ != k_HSteamListenSocket_Invalid && pollGroup_ != k_HSteamNetPollGroup_Invalid;
    }
    // Pump callbacks + drain received messages into out. Call each tick.
    int Poll(std::vector<GnsMessage>& out, int maxMsgs = 256) {
        ActiveSink() = this;
        sockets_->RunCallbacks();
        ISteamNetworkingMessage* msgs[256]; if (maxMsgs > 256) maxMsgs = 256;
        int n = sockets_->ReceiveMessagesOnPollGroup(pollGroup_, msgs, maxMsgs);
        for (int i = 0; i < n; ++i) {
            GnsMessage m; m.conn = msgs[i]->m_conn;
            const uint8_t* p = (const uint8_t*)msgs[i]->m_pData;
            m.data.assign(p, p + msgs[i]->m_cbSize);
            out.push_back(std::move(m));
            msgs[i]->Release();
        }
        return n;
    }
    void Send(HSteamNetConnection c, const uint8_t* data, int len, bool reliable = false) {
        sockets_->SendMessageToConnection(c, data, len,
            reliable ? k_nSteamNetworkingSend_Reliable : k_nSteamNetworkingSend_Unreliable, nullptr);
    }
    const std::vector<HSteamNetConnection>& Clients() const { return clients_; }
    void OnStatus(SteamNetConnectionStatusChangedCallback_t* info) override {
        switch (info->m_info.m_eState) {
        case k_ESteamNetworkingConnectionState_Connecting:
            sockets_->AcceptConnection(info->m_hConn);
            sockets_->SetConnectionPollGroup(info->m_hConn, pollGroup_);
            clients_.push_back(info->m_hConn);
            break;
        case k_ESteamNetworkingConnectionState_ClosedByPeer:
        case k_ESteamNetworkingConnectionState_ProblemDetectedLocally:
            for (size_t i = 0; i < clients_.size(); ++i) if (clients_[i] == info->m_hConn) { clients_.erase(clients_.begin()+i); break; }
            sockets_->CloseConnection(info->m_hConn, 0, nullptr, false);
            break;
        default: break;
        }
    }
    void Shutdown() { if (sockets_) { if (listen_) sockets_->CloseListenSocket(listen_); if (pollGroup_) sockets_->DestroyPollGroup(pollGroup_); } }
private:
    ISteamNetworkingSockets* sockets_ = nullptr;
    HSteamListenSocket listen_ = k_HSteamListenSocket_Invalid;
    HSteamNetPollGroup pollGroup_ = k_HSteamNetPollGroup_Invalid;
    std::vector<HSteamNetConnection> clients_;
};

// ---- Client: connect, send, receive on the connection -------------------------------------------------
class GnsClient : public IGnsStatusSink {
public:
    bool Connect(const char* hostPort /* "127.0.0.1:7780" */) {
        sockets_ = SteamNetworkingSockets();
        SteamNetworkingUtils()->SetGlobalCallback_SteamNetConnectionStatusChanged(&GlobalStatusCb);
        SteamNetworkingIPAddr a; a.Clear();
        if (!a.ParseString(hostPort)) return false;
        conn_ = sockets_->ConnectByIPAddress(a, 0, nullptr);
        return conn_ != k_HSteamNetConnection_Invalid;
    }
    int Poll(std::vector<std::vector<uint8_t>>& out, int maxMsgs = 256) {
        ActiveSink() = this;
        sockets_->RunCallbacks();
        ISteamNetworkingMessage* msgs[256]; if (maxMsgs > 256) maxMsgs = 256;
        int n = sockets_->ReceiveMessagesOnConnection(conn_, msgs, maxMsgs);
        for (int i = 0; i < n; ++i) {
            const uint8_t* p = (const uint8_t*)msgs[i]->m_pData;
            out.emplace_back(p, p + msgs[i]->m_cbSize);
            msgs[i]->Release();
        }
        return n;
    }
    void Send(const uint8_t* data, int len, bool reliable = false) {
        sockets_->SendMessageToConnection(conn_, data, len,
            reliable ? k_nSteamNetworkingSend_Reliable : k_nSteamNetworkingSend_Unreliable, nullptr);
    }
    bool Connected() const { return connected_; }
    void OnStatus(SteamNetConnectionStatusChangedCallback_t* info) override {
        if (info->m_hConn != conn_) return;
        if (info->m_info.m_eState == k_ESteamNetworkingConnectionState_Connected) connected_ = true;
        else if (info->m_info.m_eState == k_ESteamNetworkingConnectionState_ClosedByPeer ||
                 info->m_info.m_eState == k_ESteamNetworkingConnectionState_ProblemDetectedLocally) connected_ = false;
    }
    void Shutdown() { if (sockets_ && conn_) sockets_->CloseConnection(conn_, 0, nullptr, false); }
private:
    ISteamNetworkingSockets* sockets_ = nullptr;
    HSteamNetConnection conn_ = k_HSteamNetConnection_Invalid;
    bool connected_ = false;
};

} // namespace wairld::gns
