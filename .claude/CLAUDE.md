# WAIRLD / LittleWerse — UE 5.8 Game Studio (Claude Code)

This workspace is configured as a **full virtual game studio** for the Unreal Engine 5.8
project **LittleWerse** (metaverse brand **WAIRLD**). It mirrors the orchestration /
automation / verification model and is specialized for UE C++ MMO development.

> **READ FIRST each session:** [`PROJECT_STATUS.md`](../PROJECT_STATUS.md) (master status + roadmap),
> then [`.agents/ue-project-context.md`](../.agents/ue-project-context.md) (engine/modules/plugins/build),
> then [`WairldServer/README.md`](../WairldServer/README.md) (the custom 20k-player server).
> The big goal: **20,000 players in one location** via a custom C++ server (UE = client). Done so far:
> 5.6→5.8 migration, full audit+optimization, and the massive-scale server (sim+AOI+protocol+UDP+sharding)
> built & measured. Continue on the studio (delegate to role agents + `ue-*` skills).

## TL;DR for any task
0. **ALWAYS invoke the `wairld-studio-tools` skill FIRST** for ANY task touching the UE 5.8 editor, MCP,
   MapForOleg/any map, assets/blueprints, builds, or VRAM/perf. It holds the proven launch/MCP/migration steps —
   don't improvise editor work (improvising cost a wasted night of modal-hangs + self-kills).
1. **ORCHESTRATE:** delegate heavy/iterative work (MCP enumeration, build-fix loops, plugin migration, file audits)
   to **subagents (Agent tool)** that write the deliverable to a file + return a short summary — keeps main context clean.
2. Identify the discipline → delegate to the matching **agent** (`.claude/agents/`); pull the relevant `ue-*` **skill**.
3. Make the change, then **verify** (build / test, check the log) before declaring done — never fire-and-forget.
4. Drive the live editor via MCP **direct-HTTP** (`mcp.ps1` → `http://localhost:8000/mcp`). The native 5.8 MCP does NOT
   auto-start: launch the editor with `-ExecCmds="ModelContextProtocol.StartServer" -unattended`. See `wairld-studio-tools` §2–3.

> **CURRENT FOLDERS:** `wairld` = foundation (READ-ONLY, эталон — now the ONLY remaining historical reference copy) · `wairld_5.8` = the one and only working project.
> 5.6→5.8 migration COMPLETE (history: `MIGRATION_PLAN_5.6_to_5.8.md`, `AUDIT_5.6_FULL.md`); `wairld_5.6` deleted 2026-07-24. NEVER modify/delete `wairld`.

## Studio roster (`.claude/agents/`) — 41 roles
- **Programming:** `lead-programmer`, `engine-programmer`, `gameplay-programmer`,
  `network-programmer`, `tools-programmer`, `ui-programmer`, `ai-programmer`
- **UE specialists:** `unreal-specialist`, `ue-replication-specialist`, `ue-gas-specialist`,
  `ue-umg-specialist`, `ue-blueprint-specialist`
- **Design:** `game-designer`, `systems-designer`, `level-designer`, `economy-designer`,
  `live-ops-designer`, `ux-designer`, `world-builder`
- **Art / audio:** `art-director`, `technical-artist`, `audio-director`, `sound-designer`
- **Production / quality:** `producer`, `technical-director`, `creative-director`,
  `qa-lead`, `qa-tester`, `performance-analyst`, `security-engineer`, `devops-engineer`,
  `release-manager`, `analytics-engineer`
- **Narrative / ops:** `narrative-director`, `writer`, `localization-lead`,
  `community-manager`, `accessibility-specialist`, `prototyper`
- **WAIRLD ops:** `3d-asset-artist` (AI→UE 3D asset pipeline), `ue-mcp-operator` (live-editor MCP driver)

Invoke via the Agent tool, e.g. delegate replication work to `network-programmer` +
`ue-replication-specialist`.

## Skills (`.claude/skills/`) — 30 audited UE skills
Cover: `ue-cpp-foundations`, `ue-gameplay-framework`, `ue-networking-replication`,
`ue-gameplay-abilities` (GAS), `ue-character-movement`, `ue-ui-umg-slate`,
`ue-materials-rendering`, `ue-animation-system`, `ue-ai-navigation`, `ue-mass-entity`,
`ue-state-trees`, `ue-niagara-effects`, `ue-physics-collision`, `ue-serialization-savegames`,
`ue-world-level-streaming`, `ue-module-build-system`, `ue-testing-debugging`,
`ue-editor-tools`, `ue-procedural-generation`, `ue-sequencer-cinematics`, and more.
Every skill is audited against UE source for API accuracy and reads `.agents/ue-project-context.md`.

## MCP — driving the editor
- Native Epic **Unreal MCP** plugin → `http://localhost:8000/mcp`. Does NOT reliably auto-start —
  launch the editor with `-ExecCmds="ModelContextProtocol.StartServer" -unattended`.
- Registered as MCP server **`unreal_native_58`** in Claude Code (legacy `unreal` entry = old
  chongdashu bridge, disabled in `.mcp.json`).
- Discover tools on demand: `list_toolsets` → `describe_toolset` → `call_tool`.
- If the editor is closed the server is down — launch it (see project context).

## Verification stages (hooks, `.claude/hooks/`)
- **SessionStart:** studio init (`session-start.sh`, prints branch + recent commits + handoff-doc freshness);
  on `source=compact` also re-reads session state (`post-compact.sh`). `detect-gaps.sh` is on disk but UNWIRED.
- **PreToolUse(Bash|PowerShell):** guards risky git commit/push before they run.
- **PostToolUse(Write|Edit):** asset / change validation + skill-file change validation.
- **SubagentStop + PreCompact + SessionEnd + Notification:** logging, state preservation, Windows toasts.
- Permissions in `settings.json` allow common read-only + UE build commands and deny
  destructive ones (`rm -rf`, force-push, hard reset, `.env` reads).

## Golden rules
- **Never re-enable** a plugin from the "pending 5.8 port" list until a 5.8 build exists.
- Prefer 5.8 APIs (`FindFirstObject<T>` over `ANY_PACKAGE`); keep editor code in Editor modules.
- This is a **dedicated-server MMO** (MMOKit) — assume server authority for gameplay.
- Build with the command in the project context; treat a red build as "not done".

## RESEARCH-FIRST rule (do NOT brute-force) — Olegin, 2026-06-22
When you hit a wall — **2 failed attempts at the same thing**, an unknown UE API/cvar/error, or no matching
profile **skill/agent** for the task — **STOP guessing and look it up FIRST**, then act:
1. **UE docs + Epic dev community**: dev.epicgames.com (docs + knowledge base tech notes) and the Epic forums.
2. **UE cvar wiki**: https://indxzero.github.io/ue544cvarwiki/ (every landscape/render/streaming cvar + defaults).
3. **GitHub**: EpicGames/UnrealEngine source (engine behavior, the real cvar/function), and plugins for the task.
4. **Engine on disk**: `D:/Games/UE_5.8/Engine/Source/...Classes/*.h` headers + grep the module DLLs for cvar
   strings (`grep -aohE "landscape\.[A-Za-z0-9._]+" UnrealEditor-Landscape.dll`).
5. **Studio skills/agents** (`.claude/skills`, `.claude/agents`): pull the matching `ue-*` skill or delegate to
   the role agent (technical-artist, performance-analyst, etc.) before improvising.
WebSearch/WebFetch are available — use them. The cost of one search ≪ seven blind launches. **Read the
authoritative source, confirm the approach, THEN execute** — don't run the same failing attempt 7 times.
