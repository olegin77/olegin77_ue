# olegin77_ue — Claude Code Game Studio (UE 5.8)

A **virtual game studio** configuration for [Claude Code](https://claude.com/claude-code), specialized for
Unreal Engine 5.8 C++ / MMO development. This is the orchestration layer — agents, skills, rules, hooks — plus
the studio's original networking code (a custom 20k-player server) and supporting documentation.

> Used to build **LittleWerse / WAIRLD**, a dedicated-server MMO targeting **20,000 players in one location**.

## What's in here

### `.claude/` — the studio
- **`agents/`** — 39 role agents (programming, UE specialists, design, art/audio, production/QA, narrative/ops).
  e.g. `network-programmer`, `ue-replication-specialist`, `gameplay-programmer`, `performance-analyst`,
  `technical-director`, `producer`, `qa-lead`.
- **`skills/`** — 28 audited UE skills (each verified against the engine source): `ue-cpp-foundations`,
  `ue-networking-replication`, `ue-gameplay-abilities` (GAS), `ue-mass-entity`, `ue-character-movement`,
  `ue-materials-rendering`, `ue-world-level-streaming`, `ue-module-build-system`, and more.
- **`rules/`** — coding/workflow rules (UE 5.8 C++ conventions, server-authority, build discipline).
- **`hooks/`** — verification hooks (session start, pre/post tool-use guards, build/asset validation).
- **`settings.json`** — permissions + MCP wiring.
- **`CLAUDE.md`** — the studio brief loaded each session.

### `.agents/ue-project-context.md`
Engine / modules / plugins / build context that all UE skills read.

### `WairldServer/` — custom 20k-player C++ server (our IP)
Standalone headless authoritative simulator (UE = client). EnTT ECS + grid-AOI + quantized bit-packed delta
snapshots + MTU-safe UDP + sharding (cellapp) + client prediction/reconciliation + reliability (ack/retransmit)
+ a GameNetworkingSockets (Valve) transport. Source only (build with `cl.exe` C++20 or CMake; see its README).

### `Plugins/WairldNet/` — UE 5.8 client plugin (our IP)
`UWairldNetClient` GameInstanceSubsystem that connects to WairldServer over UDP, decodes the AOI snapshots,
renders the server-driven crowd (ISM + LOD tiers), and drives the local player server-authoritatively
(predict/reconcile). Plus `AWairldPlayerPawn` / `AWairldGameMode` for a clean server-bound player path.

### `docs/`
Studio output: project status, tooling research, the MapForOleg landscape-crash root-cause writeup,
output/AAA-optimization notes, and the quality audit.

## How to use the studio
1. Open this folder (or your UE project with `.claude/` copied in) in Claude Code.
2. The `CLAUDE.md` + agents + skills load automatically. Delegate work to role agents; pull `ue-*` skills.
3. Drive the live UE editor via the native Epic **Unreal MCP** plugin (see `.agents/ue-project-context.md`).

## License / scope
Studio configuration and the WairldServer/WairldNet source are the author's own work. See `NOTICE.md` for
what is **deliberately excluded** (third-party UE plugins, game content, secrets, build artifacts).
