# WairldServer — headless authoritative simulation tier (WAIRLD / LittleWerse)

The path to **20,000 players in one location** that stock Unreal (even Replication Graph / Iris)
cannot reach. UE 5.8 becomes a render + input client; this standalone C++ service owns the
authoritative world. Architecture follows the BigWorld/KBEngine cellapp model and the
Gaffer-on-Games networked-physics lineage (see the architecture report in the session notes).

## Why
Independent benchmarks: ~100 co-located players already drop a UE dedicated server to ~10-20 FPS.
The ceiling of "make Unreal do it" is ~1000 (our `MMOReplicationGraph` handles that tier).
Beyond that you must **decouple the simulation from the engine**.

## Phase-1 foundation (built, compiles, runs)
- **ECS core:** EnTT (header-only, MIT) — authoritative registry of entities/components.
- **AOI:** uniform grid + nine-grid query (`AOIGrid.h`) + per-client **relevant-cap** (nearest ~150).
- **Protocol:** quantized binary snapshot primitives (`Protocol.h`) — fixed-point position, packed yaw.
- **Load harness:** `main.cpp` spawns N entities in one dense plaza, simulates @30 Hz, measures
  sim-tick time, AOI size, and bandwidth — the report's "build the bot-harness first" step.

### Measured (20,000 entities, 1 dense plaza, 30 Hz, one thread)
```
avg sim tick:          0.30 ms   (33.3 ms budget -> ~112x headroom)
raw nine-grid AOI:     1122 entities/client   (unbounded by density)
capped relevant AOI:   150 entities/client    (RELEVANT_CAP=150 -> bounded)
est downstream/client: ~94 kbps after delta   (target <=256 kbps)  ✅
```
The ECS sim trivially handles 20k; bounded interest keeps per-client bandwidth in budget.

## Build & run
```
# Option A (cmake): cmake -S . -B build && cmake --build build --config Release
# Option B (MSVC):
"…/VC/Auxiliary/Build/vcvars64.bat" && cl /std:c++20 /O2 /EHsc /I src /I third_party src\main.cpp /Fe:WairldServer.exe
WairldServer.exe 20000 300
```

## Sharding (cellapp) — PROTOTYPED & validated
**Single-process logic:** `WairldServer shard <entities> <cellsPerAxis> <ticks>` — world split into a
cell grid; each cell owns the reals inside its bounds, ghosts mirror boundary entities into neighbours,
crossers hand off. Measured (20k): 4x4 → load 1196-1315/cell (balanced), ownership exactly-one PASS,
**busiest cell 0.017 ms/tick vs single-node 0.245 ms → ~14.6x per-node headroom** (3.8x at 2x2).

**Multi-PROCESS (real deployment):** `WairldServer shardnode <cx> <cy> <cpa> <entPerCell> <sec>` —
each process owns ONE cell, binds UDP port 9000+cellIdx, exchanges ghosts + hands off entities with
neighbours over UDP. `WairldServer shardcluster <cpa> <entPerCell> <sec>` spawns the whole NxN cluster
(also run_cluster.ps1; each node writes node_<cx>_<cy>.txt). Measured 2x2 / 20k: cross-process
ghost-sync ~537k/node, handoff migSent≈migRecv, per-node sim ~0.073 ms, **ownership 19997/20000**.
netIds are globally unique per node (idBase = cellIndex*entPerCell); world-bounce CLAMPS position so
edge entities aren't lost.

**Reliable handoff — DONE.** The old MIGRATE-3x best-effort was replaced by a per-neighbour
`reliab::ReliableChannel` (selective ack + RTO retransmit, reliable-unordered, window 32). A real is
destroyed locally only after `Send()==true` (channel owns the bytes); if the window is momentarily
full the entity is kept and retried, so a hand-off in progress is never lost. After `durSec` each node
runs a 0.7 s **drain phase** (pump channels, no new sends) so in-flight migrations are acked/delivered.
Measured 2x2 / 20k, two runs: **ownership 20000/20000 (was 19997)**, and cluster-wide **migSent == migRecv
== 458** exactly — every hand-off delivered exactly once, zero loss.

## P2 Multiplayer visibility (2026-07-08) — IMPLEMENTED & 2-client-verified
serverpred now relays every client's SELF-REPORTED UE world transform to all other clients, so real players see
each other with full customization and true locomotion:
- `MSG_MYPOS  0x13` client→server (10 Hz): `[u8][f32 x][f32 y][f32 z][f32 yaw][u32 charId]` (21 B; 17 B legacy ok).
  Raw UE coordinates — no server↔UE mapping needed for rendering. `charId` = GLOBAL auth character id.
- `MSG_PLAYERS 0x12` server→each client (10 Hz): `[u8][u8 count][{u32 netId, f32 x,y,z, f32 yaw, u32 charId}*]`
  (24 B/entry, cap 50) — all OTHER clients. **Ghost guard:** clients silent >150 ticks (5 s) excluded.
- Appearance: the UE client fetches `POST /character/getpublic {id}` from WairldAuthServer (cosmetics are public;
  auth server now enforces globally-unique char ids + single-active-session-per-account), dresses the remote
  proxy through the CharacterCustomizer pipeline, and drives it via CharacterMovement (real walk animation).
Verified: two headless clients each logged appeared → blob received → dressed ("fully dressed"), dev AND packaged.

## Owned-player prediction + reconciliation — IMPLEMENTED & validated
`WairldServer serverpred <sec>` (authoritative, port 7778) + `WairldServer clientpred <host> <sec>` — the
Quake-style client predicts the local player from input, the server is authoritative, the client reconciles
against `MSG_PLAYER_STATE` (lastProcessedSeq + quantized pos). Measured: **242/243 inputs acked, 242
reconciles @30.3 Hz, avg error 16.7 cm = exactly one tick of `PLAYER_SPEED*DT` (500*0.0333)** — i.e. the
correct 1-frame prediction lookahead, bounded and stable (NOT runaway drift), ≤3 inputs in-flight. VERDICT PASS.
> Test with REAL detached processes (`Start-Process -NoNewWindow -RedirectStandardOutput`), not a PowerShell
> background-pipe — the latter doesn't flow loopback UDP and falsely reports 0 inputs.

## Reliability layer (ack / retransmit) — IMPLEMENTED & validated
`src/ReliableChannel.h` — per-connection reliable delivery on top of `Packet.h`. Wire = `[pkt::Header 18B]
[reliab::SubHeader 8B][payload]`; `appSeq` is a 16-bit reliable counter; `pkt::Header::ack` mirrors the peer's
latest received appSeq + a 32-bit `ackBits` selective mask (Gaffer/netcode style → **window <= 32**). RTO from
RFC 6298 SRTT/RTTVAR with Karn's algorithm (skip retransmitted RTT samples) + exponential backoff. Both
reliable-**ordered** (reorder buffer drained in-order via `DrainAll()`) and reliable-**unordered** (deliver on
arrival, low-watermark dedup). `WairldServer reliab` runs a deterministic in-process lossy-queue test:
**5000/5000 delivered, 0 duplicates, 0 order-violations at 10% / 30% / 15% loss with reordering — all PASS.**
Next: swap the sharding MIGRATE-3x handoff to use this channel.

## Roadmap 300 -> 1000 -> 5000 -> 20000
- **300 / 1000** — UE `MMOReplicationGraph` (already in the UE project). No server needed yet.
- **5000** — this server goes live: add **transport = Valve GameNetworkingSockets** (BSD-3, UDP,
  reliable+unreliable, crypto) + `netcode.io` connect-token auth issued by the existing MMOKit
  backend; wire the snapshot/delta protocol; UE client spawns proxy actors and **reuses SmoothSync**
  for remote interpolation + predict/reconcile for the local player.
- **20000** — spatial **sharding** across N sim nodes (cellapp ghost/real + mailbox addressing),
  **Agones** to lifecycle zone processes, **Quilkin** UDP edge. Recast/Detour for headless nav.

## Recommended stack (all MIT/BSD/Apache, proven, maintained)
EnTT/flecs · cloudwu/aoi (AOI) · ValveSoftware/GameNetworkingSockets + netcode.io · Recast/Detour ·
Agones + Quilkin. KBEngine & TrinityCore are reference-only (license). SpatialOS is deprecated — avoid.

## Next implementation steps (in order)
1. Integrate GameNetworkingSockets; connection accept + per-connection AOI subscription.
2. Snapshot writer: bit-pack `EntitySnap` + changed-field delta vs acked baseline.
3. UE5.8 client module: receive snapshots -> proxy actors -> SmoothSync; send input intents.
4. Local-player predict + reconcile (identical quantization both ends).
5. Sharding: cell boundaries + ghost/real entity migration.
