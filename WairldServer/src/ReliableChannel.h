// Production reliability layer: per-connection reliable/ordered delivery on top of pkt::Header
// datagrams.  Wire format: [pkt::Header 18B][reliab::SubHeader 8B][app payload <=1174B].
// appSeq is a 16-bit reliable-channel counter distinct from pkt::Header::seq (raw datagram
// counter). pkt::Header::ack is reused as the latest received appSeq mirror; redundant coverage
// via ackBits (32-bit bitmask of the 32 prior appSeqs) makes loss recovery fast.
//
// RTT estimation: RFC 6298 Jacobson/Karels. Karn's algorithm (skip retransmitted samples).
// Exponential backoff per repeated retransmit. Unordered mode: deliver on arrival, no hold-back.
// Time is injectable (now_ms param) so unit tests can drive a deterministic simulated clock.
#pragma once
#include "Packet.h"
#include <cstdint>
#include <cstring>
#include <vector>
#include <deque>
#include <map>
#include <set>
#include <optional>
#include <functional>
#include <algorithm>
#include <cmath>

namespace wairld::reliab {

// ---- wire sub-header (sits immediately after pkt::Header in every datagram) -----------------
// Order chosen to pack to 8B without compiler padding: u32 first, then two u8, then u16.
#pragma pack(push, 1)
struct SubHeader {
    uint32_t ackBits;  // bitmask: bit N set -> (peerAppSeq - 1 - N) was received (N=0 = peer-1)
    uint8_t  flags;    // FLAG_* below
    uint8_t  pad;      // reserved, always 0
    uint16_t appSeq;   // reliable-channel sequence counter (wraps at 65536)
};
#pragma pack(pop)
static_assert(sizeof(SubHeader) == 8, "SubHeader must be 8 bytes");

constexpr uint8_t FLAG_RELIABLE  = 0x01;  // payload requires ack + possible retransmit
constexpr uint8_t FLAG_UNORDERED = 0x02;  // reliable but deliver immediately (no reorder hold)
constexpr uint8_t FLAG_ACK_ONLY  = 0x04;  // no payload; pure ack piggyback datagram

// Total fixed overhead per datagram
constexpr int RELIAB_HDR = pkt::HDR + static_cast<int>(sizeof(SubHeader)); // 26B
constexpr int MAX_PAYLOAD = pkt::MTU_SAFE - RELIAB_HDR;                     // 1174B

// ---- channel configuration ------------------------------------------------------------------
struct ChannelConfig {
    bool ordered    = true;   // false = unordered: deliver immediately on arrival
    // Max unacked reliable messages in-flight. MUST be <= 32: ackBits is a 32-bit selective
    // ack mask, so only the 32 seqs below peerAck are individually confirmable. A larger
    // window would let entries fall outside ack coverage and retransmit forever.
    int  windowSize = 32;
};

// ---- RTT / RTO state (RFC 6298) -------------------------------------------------------------
struct RttState {
    double srtt    = 0.0;    // smoothed RTT ms
    double rttvar  = 0.0;    // RTT variance ms
    double rto     = 200.0;  // current RTO ms  (clamped [100,3000])
    bool   seeded  = false;  // false until first valid sample

    void Update(double sample_ms) {
        if (!seeded) {
            srtt   = sample_ms;
            rttvar = sample_ms / 2.0;
            seeded = true;
        } else {
            // Jacobson/Karels
            const double diff = std::fabs(srtt - sample_ms);
            rttvar = 0.75 * rttvar + 0.25 * diff;
            srtt   = 0.875 * srtt  + 0.125 * sample_ms;
        }
        rto = std::clamp(srtt + 4.0 * rttvar, 100.0, 3000.0);
    }
};

// ---- per-message send window entry ----------------------------------------------------------
struct SendEntry {
    uint16_t             appSeq         = 0;
    std::vector<uint8_t> payload;         // original app bytes (not the full datagram)
    uint64_t             sentTime        = 0;   // ms when last (re)transmitted
    int                  retransmitCount = 0;
    uint8_t              flags           = FLAG_RELIABLE;
    bool                 wasRetransmitted = false;  // Karn: skip RTT sample if true
};

// ---- stats snapshot -------------------------------------------------------------------------
struct ChannelStats {
    double   avgRtt_ms   = 0.0;
    double   maxRtt_ms   = 0.0;
    double   rto_ms      = 200.0;
    uint64_t retransmits = 0;
    uint64_t sent        = 0;
    uint64_t delivered   = 0;
    uint64_t duplicates  = 0;
};

// ---- ReliableChannel ------------------------------------------------------------------------
class ReliableChannel {
public:
    explicit ReliableChannel(ChannelConfig cfg = {})
        : Cfg(cfg) {}

    // Enqueue one reliable message. Returns false if send window is full.
    bool Send(const uint8_t* payload, int len) {
        if (static_cast<int>(SendWin.size()) >= Cfg.windowSize) return false;
        SendEntry e;
        e.appSeq  = NextSendSeq++;
        e.payload.assign(payload, payload + len);
        e.flags   = FLAG_RELIABLE | (Cfg.ordered ? 0 : FLAG_UNORDERED);
        e.sentTime = 0;  // not yet transmitted; Tick() will send it
        SendWin.push_back(std::move(e));
        ++Stats.sent;
        return true;
    }

    // Drive retransmits and flush un-sent entries. sendFn(data,len) is called for each datagram.
    // now_ms = caller-supplied monotonic milliseconds (injectable for deterministic tests).
    void Tick(uint64_t now_ms, std::function<void(const uint8_t*, int)> sendFn) {
        bool sentAnything = false;

        for (auto& e : SendWin) {
            const double rto = Rtt.rto;
            // Compute per-message effective RTO with exponential backoff
            double msgRto = rto;
            for (int i = 0; i < e.retransmitCount; ++i)
                msgRto = (std::min)(msgRto * 2.0, 3000.0); // parens guard vs windows.h min macro

            const bool needsSend = (e.sentTime == 0);
            const bool needsRetransmit = (!needsSend && e.sentTime + static_cast<uint64_t>(msgRto) <= now_ms);

            if (needsSend || needsRetransmit) {
                if (needsRetransmit) {
                    e.wasRetransmitted = true;
                    ++e.retransmitCount;
                    ++Stats.retransmits;
                }
                e.sentTime = now_ms;
                EmitDatagram(e, now_ms, sendFn);
                sentAnything = true;
            }
        }

        // Pure ACK piggyback if we have a pending ack but sent nothing this tick.
        // Prevents ack starvation when the sender is silent.
        if (!sentAnything && AckPending) {
            EmitAckOnly(sendFn);
            AckPending = false;
        }
    }

    // Process an incoming datagram (raw bytes including pkt::Header + SubHeader).
    // Returns assembled app message if one is now deliverable, otherwise nullopt.
    // now_ms is used to compute RTT on ack receipt.
    std::optional<std::vector<uint8_t>> Receive(const uint8_t* dg, int len, uint64_t now_ms) {
        if (len < RELIAB_HDR) return std::nullopt;

        // Parse pkt::Header
        pkt::Header ph;
        std::memcpy(&ph, dg, pkt::HDR);
        if (ph.magic != pkt::MAGIC) return std::nullopt;

        // Parse reliab::SubHeader
        SubHeader sh;
        std::memcpy(&sh, dg + pkt::HDR, sizeof(SubHeader));

        // --- process acks from peer (peer is acking our sends) ---
        // ph.ack mirrors peer's latest received appSeq; sh.ackBits covers prior 32.
        ProcessAcks(ph.ack, sh.ackBits, now_ms);

        // Pure ack datagram — no payload to deliver
        if (sh.flags & FLAG_ACK_ONLY) return std::nullopt;

        // --- record that we received this appSeq so next outgoing datagram acks it ---
        UpdateRecvAck(sh.appSeq);
        AckPending = true;

        // Dedup: already delivered (below the low-watermark) or already buffered/seen.
        if (IsAlreadyHandled(sh.appSeq)) {
            ++Stats.duplicates;
            return std::nullopt;
        }

        // Extract app payload
        const uint8_t* payloadPtr = dg + RELIAB_HDR;
        const int      payloadLen = len - RELIAB_HDR;
        std::vector<uint8_t> payload(payloadPtr, payloadPtr + (payloadLen > 0 ? payloadLen : 0));

        // Unordered: deliver immediately; track for dedup via low-watermark + above-set.
        if (sh.flags & FLAG_UNORDERED) {
            MarkDelivered(sh.appSeq);
            ++Stats.delivered;
            return payload;
        }

        // Ordered: deliver the in-order head; buffer everything else. We intentionally do NOT
        // drain-and-discard the contiguous tail here — the caller pulls it via DrainAll() so
        // the payloads are actually surfaced (not just counted).
        if (sh.appSeq == NextDeliverSeq) {
            ++NextDeliverSeq;
            ++Stats.delivered;
            return payload;
        }
        ReorderBuf[sh.appSeq] = std::move(payload);
        return std::nullopt;
    }

    ChannelStats GetStats() const {
        ChannelStats s = Stats;
        s.avgRtt_ms = Rtt.srtt;
        s.maxRtt_ms = MaxRtt;
        s.rto_ms    = Rtt.rto;
        return s;
    }

    // For the test harness: drain any messages that were buffered while the first
    // Receive() call returned a message. In production you'd call Receive() in a loop;
    // here we expose the buffer directly so the test can pull multiple in-order delivers.
    // Returns all buffered deliverable messages (ordered drain only).
    std::vector<std::vector<uint8_t>> DrainAll() {
        std::vector<std::vector<uint8_t>> out;
        while (true) {
            auto it = ReorderBuf.find(NextDeliverSeq);
            if (it == ReorderBuf.end()) break;
            out.push_back(std::move(it->second));
            ReorderBuf.erase(it);
            ++NextDeliverSeq;
            ++Stats.delivered;
        }
        return out;
    }

    // Raw datagram counter used by pkt::Header::seq (distinct from appSeq).
    uint32_t& RawSeq() { return RawDgSeq; }

private:
    ChannelConfig            Cfg;
    uint16_t                 NextSendSeq    = 0;   // next appSeq to assign to a new send
    uint16_t                 NextDeliverSeq = 0;   // next expected in-order appSeq
    uint32_t                 RawDgSeq       = 0;   // pkt::Header::seq (raw datagram counter)

    // Receive-side ack tracking
    uint16_t                 LatestRecvAppSeq = 0; // highest appSeq received from peer
    bool                     LatestRecvValid  = false;
    uint32_t                 RecvAckBits      = 0; // bitmask for prior 32
    bool                     AckPending       = false;

    std::deque<SendEntry>                   SendWin;    // ordered by appSeq
    std::map<uint16_t, std::vector<uint8_t>> ReorderBuf; // out-of-order hold (ordered mode)
    // Dedup state: NextDeliverSeq is the low-watermark (everything below is delivered).
    // DeliveredAbove holds delivered seqs above the watermark that haven't been folded in yet
    // (unordered mode). Both stay bounded by the in-flight window (<=32), so neither grows.
    std::set<uint16_t>   DeliveredAbove;

    RttState             Rtt;
    double               MaxRtt    = 0.0;
    mutable ChannelStats Stats     = {};

    // Build and emit one full datagram for a SendEntry
    void EmitDatagram(const SendEntry& e, uint64_t /*now_ms*/,
                      std::function<void(const uint8_t*, int)>& sendFn) {
        const int totalLen = RELIAB_HDR + static_cast<int>(e.payload.size());
        std::vector<uint8_t> dg(totalLen);

        pkt::Header ph{};
        ph.magic     = pkt::MAGIC;
        ph.seq       = RawDgSeq++;
        ph.ack       = LatestRecvValid ? static_cast<uint32_t>(LatestRecvAppSeq) : 0xFFFFFFFF;
        ph.msgId     = static_cast<uint32_t>(e.appSeq); // convenience: mirrors appSeq
        ph.fragIndex = 0;
        ph.fragCount = 1;
        std::memcpy(dg.data(), &ph, pkt::HDR);

        SubHeader sh{};
        sh.appSeq  = e.appSeq;
        sh.ackBits = RecvAckBits;
        sh.flags   = e.flags;
        sh.pad     = 0;
        std::memcpy(dg.data() + pkt::HDR, &sh, sizeof(SubHeader));

        if (!e.payload.empty())
            std::memcpy(dg.data() + RELIAB_HDR, e.payload.data(), e.payload.size());

        sendFn(dg.data(), totalLen);
    }

    // Emit a pure ack-only datagram (no app payload)
    void EmitAckOnly(std::function<void(const uint8_t*, int)>& sendFn) {
        std::vector<uint8_t> dg(RELIAB_HDR);

        pkt::Header ph{};
        ph.magic     = pkt::MAGIC;
        ph.seq       = RawDgSeq++;
        ph.ack       = LatestRecvValid ? static_cast<uint32_t>(LatestRecvAppSeq) : 0xFFFFFFFF;
        ph.msgId     = 0;
        ph.fragIndex = 0;
        ph.fragCount = 1;
        std::memcpy(dg.data(), &ph, pkt::HDR);

        SubHeader sh{};
        sh.appSeq  = 0;
        sh.ackBits = RecvAckBits;
        sh.flags   = FLAG_ACK_ONLY;
        sh.pad     = 0;
        std::memcpy(dg.data() + pkt::HDR, &sh, sizeof(SubHeader));

        sendFn(dg.data(), RELIAB_HDR);
    }

    // Process ack + ackBits from peer, removing acked entries from SendWin.
    // peerLatestAck = the appSeq the peer last delivered to us (from ph.ack).
    void ProcessAcks(uint32_t peerLatestAck, uint32_t ackBits, uint64_t now_ms) {
        // Guard: if nothing has been sent, or ack sentinel, skip.
        if (peerLatestAck == 0xFFFFFFFF) return;

        const uint16_t peerAck = static_cast<uint16_t>(peerLatestAck);

        // Walk SendWin and remove appSeqs that are INDIVIDUALLY confirmed. This is a
        // SELECTIVE-ack channel (reorder buffer on the receiver), so peerAck is the peer's
        // *highest received* appSeq, NOT a cumulative "all <= this delivered" ack. A dropped
        // seq below peerAck must stay unacked so it retransmits — hence we never treat
        // s < peerAck as acked unless its ackBits bit is set. (bit N covers peerAck-1-N.)
        for (auto it = SendWin.begin(); it != SendWin.end(); ) {
            const uint16_t s = it->appSeq;
            bool acked = false;

            const int16_t delta = static_cast<int16_t>(peerAck - s); // >0 older, ==0 direct, <0 newer
            if (delta == 0) {
                acked = true;                 // directly the peer's latest received seq
            } else if (delta > 0) {
                const int bit = delta - 1;    // bit 0 == peerAck-1
                if (bit < 32 && (ackBits & (1u << bit))) acked = true;
            }
            // delta < 0: s is newer than anything the peer has acked -> still in flight.

            if (acked) {
                // RTT sample: only if not retransmitted (Karn's algorithm)
                if (!it->wasRetransmitted && it->sentTime > 0 && now_ms >= it->sentTime) {
                    const double sample = static_cast<double>(now_ms - it->sentTime);
                    Rtt.Update(sample);
                    if (sample > MaxRtt) MaxRtt = sample;
                }
                it = SendWin.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Update the receive-side cumulative ack state so we can piggyback acks on outgoing datagrams.
    void UpdateRecvAck(uint16_t appSeq) {
        if (!LatestRecvValid) {
            LatestRecvAppSeq = appSeq;
            LatestRecvValid  = true;
            RecvAckBits      = 0;
            return;
        }
        const int16_t delta = static_cast<int16_t>(appSeq - LatestRecvAppSeq);
        if (delta > 0) {
            // New highest: shift the bitmask
            if (delta < 32) {
                RecvAckBits = (RecvAckBits << delta) | (1u << (delta - 1));
            } else {
                RecvAckBits = 0; // gap too large; bitmap reset
            }
            LatestRecvAppSeq = appSeq;
        } else if (delta < 0) {
            // Below current highest: set the corresponding bit
            const int bit = (-delta) - 1;
            if (bit < 32) RecvAckBits |= (1u << bit);
        }
        // delta == 0: exact duplicate, don't update bits
    }

    // Has this seq already been delivered or is it currently buffered? Bounded, wrap-safe.
    bool IsAlreadyHandled(uint16_t appSeq) const {
        const int16_t d = static_cast<int16_t>(appSeq - NextDeliverSeq);
        if (d < 0) return true;                          // below low-watermark -> delivered
        if (Cfg.ordered) return ReorderBuf.count(appSeq) > 0;
        return DeliveredAbove.count(appSeq) > 0;         // unordered: delivered-above set
    }

    // Mark an unordered seq delivered, advancing the low-watermark over any contiguous run.
    void MarkDelivered(uint16_t appSeq) {
        if (appSeq == NextDeliverSeq) {
            ++NextDeliverSeq;
            while (DeliveredAbove.erase(NextDeliverSeq) > 0) ++NextDeliverSeq;
        } else {
            DeliveredAbove.insert(appSeq);
        }
    }
};

} // namespace wairld::reliab
