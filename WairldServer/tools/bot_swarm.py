#!/usr/bin/env python3
# WairldServer load-test bot swarm (TODO §7.10). Research: _studio_upgrade/RESEARCH_LOADTESTING.md.
# Locust doesn't fit this protocol (request/response model, no raw UDP, no long-lived stream
# concept) — this is a from-scratch asyncio client that speaks the serverpred (:7778) wire
# protocol directly. Wire layout is copied byte-for-byte from src/main.cpp / src/Protocol.h;
# see the report for full file:line citations against both the server and the WairldNet UE
# client, so this stays a faithful third implementation of the same protocol, not a guess.
#
# Scope (step 1 of the research's staged plan): MOVING (MSG_INPUT/MSG_PLAYER_STATE) + VISIBLE
# (MSG_MYPOS/MSG_PLAYERS) loops only. Vehicle CLAIM/DRIVE/RELEASE is a deliberate follow-up once
# this base loop is validated against the existing single-client clientpred baseline — adding it
# here now would be untested scope creep.
#
# Usage:
#   python bot_swarm.py --host 127.0.0.1 --port 7778 --bots 20 --duration 30
#
# No third-party dependencies (stdlib asyncio/struct/socket only) so it runs on a bare Python
# install next to the server, no venv needed.

import argparse
import asyncio
import math
import random
import struct
import time

MSG_INPUT = 0x10
MSG_PLAYER_STATE = 0x11
MSG_PLAYERS = 0x12
MSG_MYPOS = 0x13
MSG_WELCOME = 0x23

PLAYER_SPEED_CMS = 500.0  # main.cpp PLAYER_SPEED — must match for the reconcile-error number to mean anything
INPUT_HZ = 30.0
MYPOS_HZ = 10.0

# Protocol.h quantization — MUST match the server bit-for-bit to dequantize MSG_PLAYER_STATE.
WORLD_MIN = -1048576.0
WORLD_MAX = 1048576.0
POS_BITS = 21


def dequantize_pos(q):
    steps = (1 << POS_BITS) - 1
    t = q / steps
    return WORLD_MIN + t * (WORLD_MAX - WORLD_MIN)


class Bot:
    """One simulated player: one UDP socket, one (IP,port) session — mirrors the server's own
    per-endpoint client model (main.cpp findClient()), not a shared connection."""

    def __init__(self, bot_id, host, port, char_id_base):
        self.id = bot_id
        self.host = host
        self.port = port
        self.char_id = char_id_base + bot_id
        self.net_id = None
        self.transport = None
        self.seq = 0
        self.send_time = {}  # seq -> monotonic send time, pruned once acked
        self.rtt_samples = []
        self.recon_err_samples = []  # |predicted - authoritative| after each ack, cm
        self.players_seen_counts = []
        self.px = 0.0
        self.py = 0.0
        self.start_angle = random.uniform(0, 2 * 3.141592653589793)
        self.stopped = False

    def circular_walk(self, t):
        # "synthetic circular-walk move vector," per clientpred's own header comment — a unit
        # vector that slowly rotates, not a random walk, so predicted motion is smooth like a
        # real analog-stick input rather than jitter that would never reconcile cleanly.
        angle = self.start_angle + 0.3 * t
        return math.cos(angle), math.sin(angle)

    def apply_move(self, mx, my, dt):
        self.px += mx * PLAYER_SPEED_CMS * dt
        self.py += my * PLAYER_SPEED_CMS * dt
        self.px = max(WORLD_MIN, min(WORLD_MAX, self.px))
        self.py = max(WORLD_MIN, min(WORLD_MAX, self.py))

    def on_datagram(self, data):
        if not data:
            return
        msg = data[0]
        if msg == MSG_WELCOME and len(data) >= 5:
            (self.net_id,) = struct.unpack_from("<I", data, 1)
        elif msg == MSG_PLAYER_STATE and len(data) >= 17:
            last_seq, qx, qy, qz = struct.unpack_from("<III I", data, 1)
            t_sent = self.send_time.pop(last_seq, None)
            if t_sent is not None:
                self.rtt_samples.append(time.monotonic() - t_sent)
                # drop everything older than the newly-acked seq (server processes in order)
                for s in [s for s in self.send_time if s <= last_seq]:
                    self.send_time.pop(s, None)
            ax, ay = dequantize_pos(qx), dequantize_pos(qy)
            self.recon_err_samples.append(((ax - self.px) ** 2 + (ay - self.py) ** 2) ** 0.5)
        elif msg == MSG_PLAYERS and len(data) >= 2:
            count = data[1]
            self.players_seen_counts.append(count)

    def send(self, buf):
        if self.transport is not None:
            self.transport.sendto(buf)

    def send_hello(self):
        self.send(b"HI\x00\x00")

    def send_input(self, mx, my, dt):
        buf = struct.pack("<BIfff", MSG_INPUT, self.seq, mx, my, dt)
        self.send_time[self.seq] = time.monotonic()
        self.send(buf)
        self.seq += 1

    def send_mypos(self):
        buf = struct.pack("<BffffI", MSG_MYPOS, self.px, self.py, 0.0, 0.0, self.char_id)
        self.send(buf)


class BotProtocol(asyncio.DatagramProtocol):
    def __init__(self, bot):
        self.bot = bot

    def connection_made(self, transport):
        self.bot.transport = transport

    def datagram_received(self, data, addr):
        self.bot.on_datagram(data)

    def error_received(self, exc):
        pass  # UDP has no connection to reset; a bad ICMP response is not fatal to the bot


async def run_bot(bot, duration_s, ramp_delay_s):
    await asyncio.sleep(ramp_delay_s)  # staggered join — avoid a thundering-herd of N HELLOs in one tick
    loop = asyncio.get_running_loop()
    transport, _ = await loop.create_datagram_endpoint(
        lambda: BotProtocol(bot), remote_addr=(bot.host, bot.port)
    )
    bot.send_hello()

    # Event-driven via loop.call_later — no busy-poll tick. At N=150+ bots a fixed 1ms
    # asyncio.sleep() poll per bot meant up to 150k wakeups/sec from the load generator itself,
    # which pollutes a "clean CPU sample of the server" run (the generator competes for the same
    # box's CPU/scheduler). Each timer now sleeps exactly until its own next due time.
    input_period = 1.0 / INPUT_HZ
    mypos_period = 1.0 / MYPOS_HZ
    t0 = loop.time()
    end_time = t0 + duration_s

    def tick_input():
        if bot.stopped or loop.time() >= end_time:
            return
        mx, my = bot.circular_walk(loop.time() - t0)
        bot.apply_move(mx, my, input_period)
        bot.send_input(mx, my, input_period)
        loop.call_later(input_period, tick_input)

    def tick_mypos():
        if bot.stopped or loop.time() >= end_time:
            return
        bot.send_mypos()
        loop.call_later(mypos_period, tick_mypos)

    def tick_keepalive():
        if bot.stopped or loop.time() >= end_time:
            return
        bot.send_hello()  # server only relays 'H'-prefixed unknowns as a fresh client if unseen; harmless keepalive otherwise
        loop.call_later(1.0, tick_keepalive)

    # phase-jitter each timer's first fire so N bots don't synchronize into a burst pattern the
    # server would never see from organic traffic (see RESEARCH_LOADTESTING.md §3.2).
    loop.call_later(random.uniform(0, input_period), tick_input)
    loop.call_later(random.uniform(0, mypos_period), tick_mypos)
    loop.call_later(1.0, tick_keepalive)

    remaining = end_time - loop.time()
    if remaining > 0:
        await asyncio.sleep(remaining)

    transport.close()


def percentile(sorted_vals, p):
    if not sorted_vals:
        return float("nan")
    k = (len(sorted_vals) - 1) * p
    f, c = int(k), min(int(k) + 1, len(sorted_vals) - 1)
    if f == c:
        return sorted_vals[f]
    return sorted_vals[f] + (sorted_vals[c] - sorted_vals[f]) * (k - f)


async def reporter(bots, stop_event):
    while not stop_event.is_set():
        await asyncio.sleep(1.0)
        rtts = sorted(r * 1000.0 for b in bots for r in b.rtt_samples[-50:])  # recent window, not full history
        errs = [e for b in bots for e in b.recon_err_samples[-50:]]
        connected = sum(1 for b in bots if b.net_id is not None)
        if rtts:
            print(
                f"[bot_swarm] t+{time.monotonic():.0f}  bots_connected={connected}/{len(bots)}  "
                f"rtt_ms p50={percentile(rtts, 0.50):.1f} p95={percentile(rtts, 0.95):.1f} "
                f"p99={percentile(rtts, 0.99):.1f}  recon_err_cm_avg={sum(errs)/len(errs) if errs else 0:.1f}"
            )
        else:
            print(f"[bot_swarm] t+{time.monotonic():.0f}  bots_connected={connected}/{len(bots)}  (no acks yet)")


def write_summary(bots, path, args):
    all_rtts = sorted(r * 1000.0 for b in bots for r in b.rtt_samples)
    all_errs = [e for b in bots for e in b.recon_err_samples]
    connected = sum(1 for b in bots if b.net_id is not None)
    fanout = [c for b in bots for c in b.players_seen_counts]
    with open(path, "w", encoding="utf-8") as f:
        f.write("WairldServer bot_swarm summary\n")
        f.write(f"host={args.host} port={args.port} bots={args.bots} duration_s={args.duration} "
                f"ramp_interval_s={args.ramp_interval}\n")
        f.write(f"connected (received MSG_WELCOME): {connected}/{args.bots}\n")
        f.write(f"MSG_INPUT samples acked (rtt): {len(all_rtts)}\n")
        if all_rtts:
            f.write(f"rtt_ms: p50={percentile(all_rtts,0.50):.2f} p95={percentile(all_rtts,0.95):.2f} "
                    f"p99={percentile(all_rtts,0.99):.2f} max={all_rtts[-1]:.2f}\n")
        if all_errs:
            f.write(f"reconcile_error_cm: avg={sum(all_errs)/len(all_errs):.2f} max={max(all_errs):.2f} "
                    f"(1 tick of drift at {PLAYER_SPEED_CMS} cm/s, {1.0/INPUT_HZ:.3f}s tick "
                    f"= {PLAYER_SPEED_CMS/INPUT_HZ:.1f} cm baseline)\n")
        if fanout:
            f.write(f"MSG_PLAYERS fanout count: avg={sum(fanout)/len(fanout):.1f} max={max(fanout)} "
                    f"(cap is 50 server-side)\n")
        dropped = sum(len(b.send_time) for b in bots)  # unacked seqs still pending at shutdown
        f.write(f"unacked MSG_INPUT at shutdown (approx drop indicator): {dropped}\n")
    print(f"[bot_swarm] summary written to {path}")


async def main_async(args):
    bots = [Bot(i, args.host, args.port, args.char_id_base) for i in range(args.bots)]
    stop_event = asyncio.Event()
    reporter_task = asyncio.ensure_future(reporter(bots, stop_event))
    await asyncio.gather(*(
        run_bot(b, args.duration, i * args.ramp_interval) for i, b in enumerate(bots)
    ))
    stop_event.set()
    await reporter_task
    write_summary(bots, args.summary_out, args)


def main():
    ap = argparse.ArgumentParser(description="WairldServer serverpred load-test bot swarm")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=7778)
    ap.add_argument("--bots", type=int, default=20)
    ap.add_argument("--duration", type=float, default=30.0, help="seconds each bot runs, post-ramp")
    ap.add_argument("--ramp-interval", type=float, default=0.05, help="seconds between successive bot joins")
    ap.add_argument("--char-id-base", type=int, default=900001, help="avoid colliding with real accounts")
    ap.add_argument("--summary-out", default="bot_swarm_results.txt")
    args = ap.parse_args()
    print(f"[bot_swarm] {args.bots} bots -> {args.host}:{args.port}, "
          f"{args.duration}s run, {args.ramp_interval}s ramp stagger")
    asyncio.run(main_async(args))


if __name__ == "__main__":
    main()
