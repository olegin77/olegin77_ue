# olegin77_ue — Claude Code Game Studio (UE 5.8)

A portable **virtual game studio** configuration for [Claude Code](https://claude.com/claude-code),
specialised for Unreal Engine 5.8 C++ / MMO development: 41 role agents, 30 audited UE skills, 10 wired
verification hooks, MCP wiring for driving the live editor, and the reusable tooling scripts.

> Built while developing **LittleWerse / WAIRLD**, a dedicated-server MMO targeting **20,000 players in
> one location** (custom C++ server, UE as the client).

**Runs on Claude Opus 5.** All 41 agents pin `model: opus`. Cost is scaled with the **effort** ladder
(`low`→`max`), not by downgrading to a weaker model — Opus 5 at low/medium effort holds quality at a
fraction of the tokens.

---

## Set up on a new machine

Everything below assumes you already have Claude Code installed and a UE 5.8 project to point it at.

### 1. Get the studio config into your project

```bash
git clone https://github.com/olegin77/olegin77_ue.git
```

Copy `.claude/`, `.agents/` and `.mcp.json` into the **root of your UE project folder** (the folder
containing your `.uproject`). That is where Claude Code looks for them.

> The read-first chain in `.claude/CLAUDE.md` (`PROJECT_STATUS.md` → `.agents/ue-project-context.md` →
> `WairldServer/README.md`) is written for the full working project layout. In this studio-only mirror
> the status docs live under `docs/`.

### 2. Point the project context at YOUR machine

Edit **`.agents/ue-project-context.md`** — every `ue-*` skill reads it. At minimum fix the engine path,
project root, and build command; the committed values point at the original box
(`D:/Games/UE_5.8`, `D:/Unreal_claude/wairld_5.8`).

### 3. Install Epic's official Unreal plugin

This does **not** need an interactive session — the shell command works headless:

```bash
claude plugin marketplace add anthropics/claude-plugins-official
claude plugin install unreal-engine-skills-for-claude-code@claude-plugins-official --scope project
```

On Windows `claude.exe` is **not on PATH** — it lives at
`~/AppData/Roaming/Claude/claude-code/<version>/claude.exe`.

Already declared in `.claude/settings.json` under `enabledPlugins`, so on a machine that has the
marketplace registered it activates on its own.

### 4. Enable the UE editor plugins

In your `.uproject`, enable: `ModelContextProtocol`, `ToolsetRegistry`, `MCPClientToolset`,
`EditorToolset` — that baseline gives you `EditorAppToolset` (viewport, PIE, actors).

For the full ~50-toolset set, enable the **18 toolset sub-plugins individually**.

> ⚠️ **Do NOT enable the `AllToolsets` aggregator**, even though Epic's own plugin docs list it as
> required. It hard-requires `GameFeaturesToolset` → `GameFeatures`, and a `.uproject` `Enabled:false`
> override does **not** suppress a transitive dependency. Once `GameFeatures` is live the cook dies
> ~12 minutes in unless `DefaultGame.ini`'s `AssetManagerSettings` has a `GameFeatureData`
> `PrimaryAssetTypesToScan` rule. This cost a full `BuildCookRun` once — the individual list avoids it.

### 5. Launch the editor so Claude can drive it

The native MCP server does **not** reliably auto-start:

```
UnrealEditor.exe "<your>.uproject" -unattended -nosplash -nopause -ExecCmds="ModelContextProtocol.StartServer"
```

It then serves `http://localhost:8000/mcp` — registered in `.mcp.json` as `unreal_native_58`.
Drive it with the 3 meta-tools: `list_toolsets` → `describe_toolset` → `call_tool`, or via
`tools/mcp.ps1` for direct HTTP.

**Launch rules that were learned the hard way:** always pass `-unattended` (avoids modal hangs), and
**never launch and monitor the editor in one command** — a tool timeout kills the whole process tree,
editor included. Launch detached, poll separately.

---

## What's in here

### `.claude/` — the studio
| | |
|---|---|
| `agents/` (41) | Role agents: programming, UE specialists, design, art/audio, production/QA, narrative/ops, plus `ue-mcp-operator` (live-editor driver) and `3d-asset-artist` (AI→UE asset pipeline). |
| `skills/` (30) | Audited UE skills, each verified against engine source: `ue-cpp-foundations`, `ue-networking-replication`, `ue-gameplay-abilities`, `ue-mass-entity`, `ue-character-movement`, `ue-world-level-streaming`, `wairld-studio-tools`, `ue-mcp-driving`, `3d-asset-pipeline`, … |
| `hooks/` (10 wired) | SessionStart init, PreToolUse git guards, PostToolUse asset/skill validation, compaction state preservation, Windows toasts. |
| `rules/` | UE 5.8 C++ conventions, server-authority, build discipline. |
| `settings.json` | Permissions (allow read-only + UE build commands, deny destructive ones) and `enabledPlugins`. |
| `CLAUDE.md` | The studio brief loaded every session. |

### `.agents/ue-project-context.md`
Engine / modules / plugins / build context that every UE skill reads. **Edit this first on a new box.**

### `tools/`
- `mcp.ps1` — drive the editor MCP by direct HTTP from PowerShell (init → tools/call).
- `studio/console_bridge.py` — run console commands **and** Python on a live editor via a file queue
  (closes the "MCP can't reach the console" gap).
- `studio/perf_gate.ps1` + `sweep.ps1` — perf gate: broken refs → editor+bridge → cold/warm CSV sweep →
  MemReport → PerfReportTool HTML → PASS/FAIL.
- `studio/broken_refs_audit.py` — headless AssetRegistry scan for broken references + naming drift.
- `studio/WP_EnableNanite.py`, `audit3_nanite_masked.py`, `audio_inventory.py` — headless asset passes.
- `Fixup-Redirector-Unreal/` (MIT), `ProjectCleaner/` (MIT, UE 5.8 port), `unreal-mcp/` — third-party.

> ⚠️ `ProjectCleaner`'s "Files Corrupted" / "Assets Unused" counts are **false on World Partition
> projects** — it uses an API that can't resolve OFPA external-actor paths (46,222 false "corrupted"
> on the source project). Never run its `-full_cleanup` / `-delete_*` on a WP project.

### `docs/`
Project status, tooling research, the MapForOleg landscape-crash root-cause writeup, optimization
notes, quality audit.

---

## Deliberately **not** in this repo

- **Game content and the UE project itself** — assets, maps, blueprints (hundreds of GB).
- **Server / gameplay source** — the custom 20k-player C++ server and the UE client plugin are the
  author's IP and are not part of this studio-config mirror.
- **Secrets** — no API keys, tokens, or account data. `.mcp.json` reads keys from environment
  variables (e.g. `${MESHY_API_KEY}`), never inline.
- **Build artifacts** — `Binaries/`, `Intermediate/`, `Saved/`, `DerivedDataCache/`, `*.exe`, `*.dll`.

See `NOTICE.md` for the full exclusion list.

---

## Working conventions worth knowing

- **Load `wairld-studio-tools` first** for anything touching the editor, MCP, maps, builds, or perf —
  it holds the proven launch/MCP recipes. Improvising editor work has repeatedly cost whole sessions.
- **Delegate heavy work to subagents** (MCP enumeration, build-fix loops, audits): they write the
  deliverable to a file and return a short summary, keeping the main context clean.
- **Research-first:** after 2 failed attempts at the same thing, stop and look it up — UE docs, the
  cvar wiki, EpicGames/UnrealEngine source, or the engine headers on disk — before trying again.
- **Verify before declaring done:** a red build is "not done", and "it ran" is not "it works".
- MCP tool calls execute on the **game thread** → issue them strictly sequentially, never in parallel.

## License / scope
Studio configuration is the author's own work. Third-party tools under `tools/` keep their own licenses
(MIT where noted).
