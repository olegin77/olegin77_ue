// Datagram framing: a snapshot larger than the MTU is split into fragments, each with a header,
// and reassembled by msgId on the receiver. Also carries seq/ack for a future reliability layer.
// This is the application-level fragmentation that GameNetworkingSockets does internally — kept
// explicit here so the custom transport is MTU-safe on real networks (IP fragmentation is fragile).
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>
#include <unordered_map>

namespace wairld::pkt {

constexpr uint16_t MAGIC      = 0x5741;   // 'WA'
constexpr int      MTU_SAFE   = 1200;     // conservative payload budget per datagram
#pragma pack(push, 1)
struct Header {
    uint16_t magic;
    uint32_t seq;        // monotonic per-connection datagram counter
    uint32_t ack;        // last seq seen from peer (reliability hook)
    uint32_t msgId;      // snapshot id (fragments of one snapshot share this)
    uint16_t fragIndex;  // 0..fragCount-1
    uint16_t fragCount;  // total fragments for this msg
};
#pragma pack(pop)
constexpr int HDR = sizeof(Header);           // 18 bytes
constexpr int FRAG_PAYLOAD = MTU_SAFE - HDR;  // bytes of snapshot per fragment

// Split 'payload' into datagrams [Header|chunk]. Returns datagrams to send in order.
inline std::vector<std::vector<uint8_t>> Fragment(const uint8_t* payload, int len,
                                                  uint32_t& seq, uint32_t ack, uint32_t msgId) {
    const int count = len <= 0 ? 1 : (len + FRAG_PAYLOAD - 1) / FRAG_PAYLOAD;
    std::vector<std::vector<uint8_t>> out;
    out.reserve(count);
    for (int i = 0; i < count; ++i) {
        const int off = i * FRAG_PAYLOAD;
        const int n = (len - off) < FRAG_PAYLOAD ? (len - off) : FRAG_PAYLOAD;
        std::vector<uint8_t> dg(HDR + (n > 0 ? n : 0));
        Header h{ MAGIC, seq++, ack, msgId, static_cast<uint16_t>(i), static_cast<uint16_t>(count) };
        std::memcpy(dg.data(), &h, HDR);
        if (n > 0) std::memcpy(dg.data() + HDR, payload + off, n);
        out.push_back(std::move(dg));
    }
    return out;
}

// Reassembles fragments by msgId. Feed each received datagram; returns true + fills 'outMsg'
// when a complete snapshot is assembled.
class Reassembler {
public:
    bool Feed(const uint8_t* dg, int len, std::vector<uint8_t>& outMsg, uint32_t& outSeq) {
        if (len < HDR) return false;
        Header h; std::memcpy(&h, dg, HDR);
        if (h.magic != MAGIC) return false;
        outSeq = h.seq;
        auto& e = Pending[h.msgId];
        if (e.parts.empty()) { e.parts.resize(h.fragCount); e.have = 0; e.count = h.fragCount; }
        if (h.fragIndex >= e.count || !e.parts[h.fragIndex].empty()) {
            // duplicate or bad index for already-complete part
            if (h.fragIndex < e.count && e.parts[h.fragIndex].empty()) {} else return false;
        }
        e.parts[h.fragIndex].assign(dg + HDR, dg + len);
        ++e.have;
        if (e.have == e.count) {
            outMsg.clear();
            for (auto& p : e.parts) outMsg.insert(outMsg.end(), p.begin(), p.end());
            Pending.erase(h.msgId);
            return true;
        }
        return false;
    }
private:
    struct Entry { std::vector<std::vector<uint8_t>> parts; uint16_t have = 0, count = 0; };
    std::unordered_map<uint32_t, Entry> Pending;
};

} // namespace wairld::pkt
