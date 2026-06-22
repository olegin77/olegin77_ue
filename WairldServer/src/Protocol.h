// Custom binary snapshot protocol primitives — bandwidth is the budget.
// Position is world-bounded fixed-point; yaw is a quantized angle. Per Gaffer-on-Games:
// naive full-float ~321 bits/entity -> quantized ~50 bits/entity (~256 kbps/client target).
// Delta is applied above this (changed-field bitmask vs an acked baseline) by the snapshot writer.
#pragma once
#include <cstdint>
#include <cmath>

namespace wairld::proto {

// World bounds shared by client & server; MUST match for bit-exact predict/reconcile.
constexpr float WORLD_MIN = -1048576.f; // cm
constexpr float WORLD_MAX =  1048576.f; // cm
constexpr int   POS_BITS  = 21;         // ~ (2^21) steps over 2,097,152 cm => ~1 cm precision

inline uint32_t QuantizePos(float v) {
    const float t = (v - WORLD_MIN) / (WORLD_MAX - WORLD_MIN);     // 0..1
    const float c = t < 0.f ? 0.f : (t > 1.f ? 1.f : t);
    return static_cast<uint32_t>(c * ((1u << POS_BITS) - 1u) + 0.5f);
}
inline float DequantizePos(uint32_t q) {
    const float t = static_cast<float>(q) / static_cast<float>((1u << POS_BITS) - 1u);
    return WORLD_MIN + t * (WORLD_MAX - WORLD_MIN);
}

constexpr int YAW_BITS = 12; // 4096 steps over 2*pi => ~0.09 deg
inline uint16_t QuantizeYaw(float radians) {
    float t = radians / (2.f * 3.14159265358979323846f);
    t -= std::floor(t);                                            // wrap 0..1
    return static_cast<uint16_t>(t * ((1u << YAW_BITS) - 1u) + 0.5f);
}
inline float DequantizeYaw(uint16_t q) {
    return (static_cast<float>(q) / static_cast<float>((1u << YAW_BITS) - 1u)) * (2.f * 3.14159265358979323846f);
}

// One entity row in an AOI-filtered snapshot. Bit-packed on the wire (writer not shown here);
// this struct is the logical payload. ~ NetId(32) + 3*POS_BITS(63) + YAW_BITS(12) ~= 107 bits
// before delta; delta drops unchanged fields to 1 bit each.
struct EntitySnap {
    uint32_t netId;
    uint32_t qx, qy, qz;
    uint16_t qyaw;
};

} // namespace wairld::proto
