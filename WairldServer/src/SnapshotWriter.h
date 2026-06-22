// Bit-level snapshot serializer — the real wire format. Measures actual bytes/client so the
// bandwidth budget is verified, not estimated. Per-entity: changed-field bitmask + quantized
// fields. Unchanged fields cost 1 bit (delta vs the client's acked baseline).
#pragma once
#include <cstdint>
#include <vector>
#include <unordered_map>
#include "Protocol.h"

namespace wairld {

class BitWriter {
public:
    explicit BitWriter(std::vector<uint8_t>& buf) : Buf(buf) {}
    void WriteBits(uint32_t value, int bits) {
        for (int i = 0; i < bits; ++i) {
            if (Cur == 0) { Buf.push_back(0); Cur = 8; }
            int bit = (value >> i) & 1u;
            Buf.back() |= static_cast<uint8_t>(bit << (8 - Cur));
            --Cur;
        }
    }
private:
    std::vector<uint8_t>& Buf;
    int Cur = 0;
};

// One entity's last-sent (acked baseline) quantized state, per client.
struct Baseline { uint32_t qx=~0u, qy=~0u, qz=~0u; uint16_t qyaw=0xFFFF; bool seen=false; };

// Writes a delta snapshot for one client's AOI set into 'out'; updates that client's baselines.
// Returns bytes written. changed-bitmask: bit0=x bit1=y bit2=z bit3=yaw.
inline size_t WriteDeltaSnapshot(std::vector<uint8_t>& out,
                                 const std::vector<proto::EntitySnap>& aoi,
                                 std::unordered_map<uint32_t, Baseline>& baselines) {
    out.clear();
    BitWriter w(out);
    w.WriteBits(static_cast<uint32_t>(aoi.size()), 16); // entity count
    for (const auto& s : aoi) {
        Baseline& b = baselines[s.netId];
        const uint32_t cx = (!b.seen || b.qx != s.qx);
        const uint32_t cy = (!b.seen || b.qy != s.qy);
        const uint32_t cz = (!b.seen || b.qz != s.qz);
        const uint32_t cw = (!b.seen || b.qyaw != s.qyaw);
        w.WriteBits(s.netId, 20);                       // entity id (1M id space)
        const uint32_t mask = cx | (cy<<1) | (cz<<2) | (cw<<3);
        w.WriteBits(mask, 4);
        if (cx) w.WriteBits(s.qx, proto::POS_BITS);
        if (cy) w.WriteBits(s.qy, proto::POS_BITS);
        if (cz) w.WriteBits(s.qz, proto::POS_BITS);
        if (cw) w.WriteBits(s.qyaw, proto::YAW_BITS);
        b.qx=s.qx; b.qy=s.qy; b.qz=s.qz; b.qyaw=s.qyaw; b.seen=true;
    }
    return out.size();
}

} // namespace wairld
