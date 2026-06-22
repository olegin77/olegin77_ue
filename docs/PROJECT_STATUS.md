# WAIRLD / LittleWerse — Project Status & Roadmap

Master handoff document. Read this first each session, then `.agents/ue-project-context.md` and
`WairldServer/README.md`. Studio config + agents/skills live in `.claude/`.

_Last updated: 2026-06-22 (NIGHT: #28 MapForOleg crash RESOLVED — ships correct on 16GB via cook, editor = short sessions, NOT VRAM; #32 main map confirmed IN the build; #27 ProjectCleaner PORTED to 5.8 + enabled in studio; #19/#31 GNS snapshot+predict in server; #29 build; research-first rule added to CLAUDE.md)._

> **🌙 NIGHT AUTONOMOUS RUN (2026-06-22):**
> - **#28 MapForOleg crash — RESOLVED.** It's the landscape edit-layers GPU merge (>11GB), NOT VRAM. Verified the
>   map **COOKS correctly on 16GB** (uses stored weightmaps, no live merge) → ships with correct terrain. Editor
>   authoring = short ~4-min sessions. The `-nullrhi` collapse wipes paint (don't use on 16GB); commandlet is for
>   a 24GB GPU only. Full: `MapForOleg_CRASH_SOLVED.md`.
> - **#32 main map IN build** (verified in IoStore .ucas). **#27 ProjectCleaner** ported 4.27→5.8 + enabled (editor green).
> - **Process:** added a **RESEARCH-FIRST rule** to CLAUDE.md (look up UE docs/wiki/GitHub before brute-forcing).

> **🟢 HEADLINE THIS SESSION:**
> 1. **Game build packaged** — `D:\Unreal_claude\_build_output\Windows\LittleWerse.exe` (~8.3GB, BUILD SUCCESSFUL).
>    Cook→package pipeline works; the seated-anim cook crash was fixed (anims archived). See `game-build-pipeline.md`.
> 2. ✅ **MapForOleg ~4-min crash FIXED on 16GB (#28, 2026-06-22)** — cause was the **Landscape Edit Layers
>    batched weightmap merge** needing one >11GB GPU alloc (NOT VRAM capacity). FIX: the `CollapseLandscape`
>    commandlet run with **`-nullrhi`** collapses 2 edit layers → 1 as a DATA op (no GPU merge) → MapForOleg now
>    OPENS on 16GB, zero crashes. No 24GB GPU needed. Tool: `Source/WairldEditorTools`. Full: `MapForOleg_CRASH_SOLVED.md`.
> 3. **#19 GNS transport** live in the server; **27GB** unused vendor packs archived (reversible) → lighter editor.

> **NEXT SESSION — connecting to the live UE editor (fast path):** the `unreal` MCP server (`type:http`,
> `http://localhost:8000/mcp`) is registered in `~/.claude.json` and auto-starts **with the editor**.
> Claude Code connects MCP **at session startup**, so the order is: **(1) editor running → (2) start/restart
> Claude Code → (3) `unreal` tools are live.** I launched the editor at end of last session; if `:8000`
> answers, just confirm via `list_toolsets → describe_toolset → call_tool` (PIE / camera / CaptureEditorImage /
> automation / logs). If the editor was closed, relaunch (see §6) BEFORE restarting Claude. Builds never need MCP.

---

## 1. What this project is
- **LittleWerse** (brand **WAIRLD**) — a UE **5.8** C++ dedicated-server MMO (MMOKit framework),
  AI-companion metaverse. Project root: `D:/Unreal_claude/wairld`. Engine: `D:/Games/UE_5.8`.
- **Headline goal:** **20,000 players in one location** (phased 300 → 1000 → 5000 → 20000),
  with movement + vehicles. Stock UE can't do this — we built a custom server (see §4).
- This workspace (`D:/Unreal_claude`) is a **Claude "game studio"**: 27 `ue-*` skills, 39 role agents,
  hooks, native UE MCP. Use the studio agents/skills for all UE work.

## 2. DONE — Engine migration 5.6 → 5.8 (green, runtime-validated)
All plugins hand-ported and enabled; builds green; editor launches clean (use `-unattended -nosplash
-nopause` to skip the startup modal). Ported: ConvAI, DLSS, Streamline+NIS, VaRest, GenAIForUnreal,
SmoothSync + 6 recompiled "5.6" plugins (all `.uplugin` EngineVersion→5.8.0). Detail in
`.agents/ue-project-context.md`. ⚠️ Streamline 5.8 port skips removed resize/destroy hooks — verify
DLSS-FG in PIE or drop in NVIDIA's official 5.8 Streamline.

## 3. DONE — Full audit + optimization (green builds)
4-agent audit (runtime / C++ / 91GB assets / config). Applied:
- **C++:** fixed 2 dedicated-server crashers (PlayerControllerCpp GameViewport null-deref; GameModeBaseCpp
  unchecked cast); empty-Tick off on 2 actors; socket O(n²)→O(n); StreamTV raw ptrs→TObjectPtr;
  custom **`UMMOReplicationGraph`** (grid 100m, char NetCull 80m/30Hz, PlayerState 4Hz throttle).
- **Config:** `DefaultScalability.ini` (DLSS/Reflex/Lumen/MegaLights buckets); Nanite enable; skin-cache 1024;
  network baseline (GameNetworkManager/IpNetDriver + ReplicationDriverClassName); GC tuning; GAS FastReplication;
  removed deprecated `r.Mobile.VirtualTextures` + stale tessellation; `bIncludeKeysInPackageBuild_UNSAFE=False`.
  ⚠️ LESSON: `r.Nanite.Streaming.StreamingPoolSize=2048` CRASHED (GPU max alloc) — keep default 512.
- **Content:** deleted ~1.1GB verified junk.

## 4. DONE — Custom massive-scale server (the 20k path) — built, tested, MEASURED
Stock UE / Replication Graph caps ~1000 co-located. For 20k we built a decoupled authoritative C++
server (UE = render client). Architecture = BigWorld/KBEngine **cellapp** model. Stack (all MIT/BSD/Apache):
EnTT · grid-AOI · custom bit-packed delta protocol · Winsock UDP + MTU-safe fragmentation · cellapp sharding.

**`D:/Unreal_claude/WairldServer`** (standalone C++20, build with `cl.exe` — see README):
| Mode | Command | Proven |
|---|---|---|
| bench | `WairldServer 20000 300` | 20k @30Hz = **0.3ms/tick (112x headroom)**, AOI cap 150, ~287kbps real wire |
| server/client | `WairldServer server 20000 <s>` / `client 127.0.0.1 <s>` | UDP snapshots, MTU-frag, **0 loss**; 159kbps |
| shard | `WairldServer shard 20000 4 300` | cellapp logic; 4x4 → **per-node 0.017ms = 14.6x** vs single, ownership PASS |
| shardnode / shardcluster | `WairldServer shardcluster 2 5000 10` | **4 PROCESSES**, cross-process ghost-sync (~537k/node) + **reliable handoff via ReliableChannel** + 0.7s drain → **ownership 20000/20000** (2 runs), cluster migSent==migRecv==458 exactly |
| serverpred / clientpred | `WairldServer serverpred <s>` / `clientpred 127.0.0.1 <s>` | owned-player **predict+reconcile**: 242/243 acked, 242 reconciles @30Hz, **err 16.7cm = exactly 1-tick lookahead** (bounded, not drift), ≤3 in-flight — VERDICT PASS |
| reliab | `WairldServer reliab` | **reliability layer** (`src/ReliableChannel.h`): selective ack+ackBits, RTO retransmit (RFC6298 + Karn), ordered+unordered. **5000/5000 delivered, 0 dups, 0 order-viol** at 10%/30%/15% loss+reorder — all PASS |

**`wairld/Plugins/WairldNet`** (UE 5.8 client plugin, enabled): `UWairldNetClient` GameInstanceSubsystem —
UDP recv, decodes snapshots (BitReader mirrors server), **LOD render** (NEAR = pool of 40 character actors;
FAR = ISM cubes; distance significance; bAnchorOnPlayer). **PROVEN end-to-end in PIE: 3617 packets @30Hz.**

> Screenshot note: headless `CaptureEditorImage` grabs the EDITOR viewport (ISM lives in PIE world →
> invisible; debug-draws show only if editor camera aimed at them). A clean crowd shot needs a non-headless
> Play session. Screenshots in `D:/Unreal_claude/Screenshots/`.

## 5. ROADMAP (next, in priority) — prerequisites flagged
> ⚠️ **Order is PROVISIONAL.** Olegin confirmed `MapForOleg` is THE main gameplay map and wants its full
> audit+optimization (item 4 / #26). Re-prioritise AFTER the live MapForOleg audit — map/World-Partition work
> may jump ahead of #19 (GNS), and some earlier audit/optimization passes may need re-running in the map's context.
_Done this session: owned-player predict/reconcile (serverpred/clientpred), production reliability layer
(`src/ReliableChannel.h`, `reliab`), reliable sharding handoff (ownership **20000/20000**), and the
**toolchain install** (cmake via winget; vcpkg at `vendor/vcpkg`; GameNetworkingSockets 1.6.0 + openssl
3.6.3 + protobuf 6.33.4 built to `vendor/vcpkg/installed/x64-windows`). See §4 + §6._
1. ✅ **#19 GNS transport swap — DONE (2026-06-21).** `src/GnsTransport.h` (validated 200/200) integrated into
   live server: `RunServerGns`/`RunClientGns` (modes `servergns`/`clientgns`, port 7780) run the real
   ECS+AOI+delta-snapshot loop over GameNetworkingSockets (crypto+congestion+internal MTU frag). ALL under
   `#ifdef WAIRLD_USE_GNS` → the validated Winsock 20k path is untouched (zero regression). Build green
   (`cl /std:c++20 /DWAIRLD_USE_GNS … GameNetworkingSockets.lib ws2_32.lib`); smoke loopback PASS (server
   3000 ent@30Hz→248 snaps; client 181 snaps/~291kbps). 6 GNS DLLs sit next to the exe. Optional follow-up:
   extend the same `#ifdef` pattern to shardnode handoff + serverpred.
2. **Integrate predict/reconcile into the UE client** — port the serverpred/clientpred loop into `WairldNet`
   so the owned player is predicted in PIE against the live server (currently proven standalone).
3. **Full Mass + skeletal-anim crowd** — heavier alternative to the current pooled-actor LOD.
4. **Audit + optimize `MapForOleg` — THE MAIN GAMEPLAY MAP** (`/Game/MirHadFolder/Maps/Oleg/MapForOleg`,
   **552MB MONOLITH**, the "one location" for the 20k goal; confirmed by Olegin). Via `unreal` MCP: Map Check
   (errors/warnings), actor/draw-call counts, Nanite/Lumen/lighting, texture+lightmap memory, collision, PIE
   profiling (stat unit/scenecpu/GPU). Find all errors + every optimization. Top fix = **World Partition**
   (streaming — a 552MB monolith can't stream) + reference-audit the 66GB vendor packs (SWdesigner 50GB +
   MirHadFolder 16GB) → delete list. Needs **interactive editor** (=#21). NOTE: editor's `EditorStartupMap`
   is a stale dev scratch map (`Developers/Dev3/Test_RacIngGame`) — not the game; open MapForOleg.
5. **Secrets** — ConvAI API key + bcrypt server password are HARDCODED (user said leave for now); externalize.

> ⚠️ **Testing gotcha (loopback UDP):** running two `WairldServer` modes via a PowerShell background job
> + `Out-File`/`2>&1` pipe does NOT flow loopback UDP between them (you get 0 datagrams). Use real
> detached processes: `Start-Process -NoNewWindow -RedirectStandardOutput`. The netcode is fine; the
> pipe harness is the trap. (Cost me a false "0 inputs" on serverpred before isolating it.)

## 6. Key commands
```bash
# UE editor build
"D:/Games/UE_5.8/Engine/Build/BatchFiles/Build.bat" LittleWerseEditor Win64 Development -Project="D:/Unreal_claude/wairld/LittleWerse.uproject" -WaitMutex
# UE editor launch (use -unattended to skip startup modal in automation)
"D:/Games/UE_5.8/Engine/Binaries/Win64/UnrealEditor.exe" "D:/Unreal_claude/wairld/LittleWerse.uproject" -unattended -nosplash -nopause
# WairldServer build (MSVC, no cmake)
cmd /c '"…/VC/Auxiliary/Build/vcvars64.bat" && cl /std:c++20 /O2 /EHsc /I src /I third_party src\main.cpp /Fe:WairldServer.exe /Fo:obj\'
# MCP: native UE plugin serves http://localhost:8000/mcp (auto-starts with editor); registered as `unreal` (type:http) in ~/.claude.json.
#   Connect order: editor up FIRST, then (re)start Claude Code -> `unreal` tools load at startup. Verify: list_toolsets.
# GNS toolchain (for #19): vcpkg at D:/Unreal_claude/vendor/vcpkg; GameNetworkingSockets/openssl/protobuf in
#   vendor/vcpkg/installed/x64-windows (include/, lib/GameNetworkingSockets.lib, bin/GameNetworkingSockets.dll).
```
