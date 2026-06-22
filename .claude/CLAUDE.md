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
1. Identify the discipline → delegate to the matching **agent** (`.claude/agents/`).
2. Pull the relevant **skill** (`.claude/skills/`) for UE-accurate patterns.
3. Make the change, then **verify** (build / test) before declaring done.
4. Control the live editor through the **`unreal` MCP** server (`http://localhost:8000/mcp`).

## Studio roster (`.claude/agents/`) — 39 roles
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

Invoke via the Agent tool, e.g. delegate replication work to `network-programmer` +
`ue-replication-specialist`.

## Skills (`.claude/skills/`) — 27 audited UE skills
Cover: `ue-cpp-foundations`, `ue-gameplay-framework`, `ue-networking-replication`,
`ue-gameplay-abilities` (GAS), `ue-character-movement`, `ue-ui-umg-slate`,
`ue-materials-rendering`, `ue-animation-system`, `ue-ai-navigation`, `ue-mass-entity`,
`ue-state-trees`, `ue-niagara-effects`, `ue-physics-collision`, `ue-serialization-savegames`,
`ue-world-level-streaming`, `ue-module-build-system`, `ue-testing-debugging`,
`ue-editor-tools`, `ue-procedural-generation`, `ue-sequencer-cinematics`, and more.
Every skill is audited against UE source for API accuracy and reads `.agents/ue-project-context.md`.

## MCP — driving the editor
- Native Epic **Unreal MCP** plugin → `http://localhost:8000/mcp` (auto-starts with the editor).
- Registered as MCP server **`unreal`** in Claude Code.
- Discover tools on demand: `list_toolsets` → `describe_toolset` → `call_tool`.
- If the editor is closed the server is down — launch it (see project context).

## Verification stages (hooks, `.claude/hooks/`)
- **SessionStart:** studio init + gap detection.
- **PreToolUse(Bash):** guards risky git commands before they run.
- **PostToolUse(Write|Edit):** asset / change validation.
- **Subagent + compact + stop:** logging and state preservation.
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
