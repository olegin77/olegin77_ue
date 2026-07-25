---
name: ue-mcp-driving
description: Drive the LIVE Unreal Engine 5.8 editor via the native Epic ModelContextProtocol MCP. THIS SKILL TAKES PRECEDENCE over the Epic plugin's generic `unreal-mcp` skill for this project — we run 18 individual toolsets WITHOUT `AllToolsets`; do not follow its `references/setup.md`. Use for ANY task that controls/inspects/verifies the running editor — spawning/inspecting actors, viewport/PIE control, asset import, blueprint/material edits, optimization checks. Covers launching the server with -ExecCmds="ModelContextProtocol.StartServer" -unattended, the mcp.ps1 direct-HTTP helper, the 3 meta-tools (list_toolsets / describe_toolset / call_tool), and enabling EditorToolset/Toolsets plugins for the EditorAppToolset (viewport/PIE/actors). Triggers on: MCP, drive editor, live editor, StartServer, ModelContextProtocol, call_tool, list_toolsets, EditorAppToolset, viewport, PIE, spawn actor, port 8000, monolith MCP, port 9316. Cross-reference wairld-studio-tools and 3d-asset-pipeline.
---

# Driving the live UE 5.8 editor via MCP

One MCP layer is live today: the **native Epic MCP** on :8000. A second, heavier driver (**monolith**, 5.8-native,
replication-aware) is built but not yet installed — see §B before assuming it is callable.

> Read `.agents/ue-project-context.md` (engine path `D:/Games/UE_5.8/`, project + Content dir).
> Never modify or delete `wairld` (READ-ONLY foundation/эталон). `wairld_5.8` is the ACTIVE project — all edits land there.

## A. Native Epic ModelContextProtocol MCP (baseline, port 8000)

Registered in `.mcp.json` as **`unreal_native_58`** → `http://localhost:8000/mcp`. Does **NOT**
reliably auto-start — always launch the editor with `-ExecCmds="ModelContextProtocol.StartServer"`.

### Launch / start the server
- **In an open editor:** if 8000 is not listening, run `ModelContextProtocol.StartServer` in the
  editor console — do not rely on auto-start.
- **Headless / on launch:** add to the editor command line
  `-ExecCmds="ModelContextProtocol.StartServer" -unattended` (combine with the studio's safe-launch
  rules in `wairld-studio-tools` to avoid the modal-hang / self-kill traps; never OOM MapForOleg).
- If the editor is closed the server is down — launch the editor first.
- **Persistent alternative** (from Epic's official `unreal-engine-skills-for-claude-code-plugin`,
  researched 2026-07-23): set `bAutoStartServer=True` under
  `[/Script/ModelContextProtocolEngine.ModelContextProtocolSettings]` in
  `Saved/Config/WindowsEditor/EditorPerProjectUserSettings.ini` once, and every future launch starts
  the server without needing `-ExecCmds` at all. Orthogonal to `-unattended -nosplash -nopause`
  (keep those — they fix the modal-hang trap, this just removes the StartServer exec). Not yet
  adopted studio-wide; still using `-ExecCmds` explicitly as of this writing.
- **After enabling a new toolset plugin mid-session**, run `ModelContextProtocol.RefreshTools` in the
  console instead of restarting the editor — re-registers every toolset live.
- **Naming gotcha**: Epic's own plugin's `unreal-mcp` skill self-diagnoses by checking for a server
  literally named `unreal-mcp` in the MCP client list. This studio's `.mcp.json` registers the same
  underlying server (same `http://localhost:8000/mcp`) as **`unreal_native_58`** — a different name,
  same server. Don't conclude the server is down just because a doc/skill looks for `unreal-mcp` and
  doesn't find it under that name.

### The 3 meta-tools (discover-on-demand, low context bloat)
The native MCP exposes everything through three meta-tools — call them in order:
1. **`list_toolsets`** — list available toolsets (e.g. `EditorScriptingToolset`, `EditorAppToolset`).
2. **`describe_toolset`** — get the concrete tool list + schemas for one toolset.
3. **`call_tool`** — invoke a specific tool by name with its args.

### Enable the toolset plugins for full control
For viewport / PIE / actor manipulation you need the **EditorAppToolset**, which lives behind the
**EditorToolset** plugin. Baseline 4-plugin set: `ModelContextProtocol`, `ToolsetRegistry`,
`MCPClientToolset`, `EditorToolset`. Restart the editor, then `list_toolsets` should show
`EditorAppToolset` (viewport camera, PIE start/stop, select/spawn actors).

**Beyond the baseline — 18 more toolsets, enabled 2026-07-23 (project currently at 51-52 registered
toolsets total).** The engine ships `Engine/Plugins/Experimental/Toolsets/AllToolsets/AllToolsets.uplugin`
— one flag unlocks 21 more toolsets (`AutomationTestToolset`, `GASToolsets`, `UMGToolSet`,
`StateTreeToolset`, `NiagaraToolsets`, `PCGToolset`, `PhysicsToolsets`, and more), all pure
`EditorOnly`/`TargetAllowList:[Editor]` plugins — no C++ rebuild needed, just `.uproject` edit +
restart + `ModelContextProtocol.RefreshTools`.
⚠️ **Do NOT enable `AllToolsets` as a single aggregator — enable its 18 safe sub-plugins
individually instead** (this project's `.uproject` now lists them one by one; see the live file for
the exact names, or `_studio_upgrade/RESEARCH_EPIC_PLUGIN_DIFF.md` for the full research). Reason:
`AllToolsets` hard-requires `GameFeaturesToolset`, which in turn hard-requires the `GameFeatures`
plugin — and `.uproject`-level `Enabled:false` overrides do **NOT** suppress a plugin's own
transitive dependency requirement (verified empirically: an explicit `false` entry after
`AllToolsets:true` was silently ignored). Once `GameFeatures` is active, its subsystem logs a
cook-fatal Error unless `DefaultGame.ini`'s `AssetManagerSettings` has a `GameFeatureData`
`PrimaryAssetTypesToScan` rule — broke a full `BuildCookRun` this way (12 min into the cook,
"Failure - 2 error(s)", not caught by a quick editor-boot fatal-count check). Fixed both ways this
session: the individual-toolset `.uproject` list (excludes `GameFeaturesToolset`) AND a no-op
`GameFeatureData` scan rule in `DefaultGame.ini` (belt-and-suspenders — the ini rule alone would
also have fixed it without giving up the toolset, if that's ever wanted back).
Also unlocked: **`AgentSkillToolset`** (`ListSkills`/`GetSkills`/`CreateSkill`/`UpdateSkill`) — a
LIVE, in-editor skill registry distinct from this repo's `.claude/skills/`, discoverable by any MCP
client. Not yet used by this studio; candidate for encoding the sharpest project-specific gotchas
(e.g. the MapForOleg landscape-merge VRAM trap) so they surface to any MCP session, not just ones
that loaded `wairld-studio-tools` first.

### Direct-HTTP helper (`mcp.ps1`)
When the registered MCP client isn't wired up (or for scripted/headless calls), POST MCP JSON-RPC
straight to `http://localhost:8000/mcp` via the studio's `mcp.ps1` direct-HTTP helper
(see `wairld-studio-tools` for the exact script). Pattern: `initialize` → `tools/list` →
`tools/call`. This is the robust path that survives a flaky client connection.

## B. monolith MCP plugin (heavy driver, port 9316)

Cloned at `D:/Unreal_claude/vendor/monolith` — **BUILT GREEN 2026-07-15** (`vendor/_monolith_build/Package`, see
`_studio_upgrade/MONOLITH_BUILD_REPORT.md`) but **NOT INSTALLED**: not copied into `wairld_5.8/Plugins/`, and its
`.mcp.json` entry is still `"disabled": true`. 1,400+ actions across 25+ namespaces (Blueprint, Material, Niagara, Animation, Mesh,
GAS, UI, Audio, Editor) plus **Reflection Intelligence** (`network` = replication inspection: replicated
classes, RPCs, OnRep handlers — directly useful for the server-authoritative MMO work).

- Builds on **UE 5.7 and 5.8** from one source tree; precompiled-DLL zips are engine-locked (grab
  `Monolith-vX.Y.Z-UE5.8.zip` for BP-only open, or build from source).
- Native C++ **`monolith_proxy.exe`** bridges stdio↔HTTP and keeps the AI session alive across editor
  restarts; offline **`monolith_query.exe`** answers source/asset/Reflection queries with the editor down.
- Listens on **port 9316**; look for `Monolith MCP server listening on port 9316` in the Output Log
  (filter `LogMonolith`). NOTE: binds all interfaces — firewall 9316 on untrusted LANs.

## Typical verification / optimization loop
1. Start editor with `-ExecCmds="ModelContextProtocol.StartServer"` → confirm 8000 with a `tools/list`.
2. `list_toolsets` → `describe_toolset EditorAppToolset` → `call_tool` to inspect actors / open an
   asset / read tris / LODs / Nanite state (e.g. after a `3d-asset-pipeline` import).
3. Drive PIE / viewport for behavior checks; pull `stat` groups or trigger an Insights capture.
4. Report findings; treat a red build / failed open as "not done".

## C. Epic's official plugin — INSTALLED 2026-07-25 (`unreal-engine-skills-for-claude-code` v3.0.4)
Installed non-interactively (the blocker in earlier sessions was assuming `/plugin install` needs an
interactive session — it does not; use the **shell** CLI):
```
claude plugin marketplace add anthropics/claude-plugins-official
claude plugin install unreal-engine-skills-for-claude-code@claude-plugins-official --scope project
```
(`claude.exe` lives at `~/AppData/Roaming/Claude/claude-code/<ver>/`, NOT on PATH.) Enabled via
`enabledPlugins` in `.claude/settings.json`. Adds 3 skills (`unreal-mcp`, `create-toolset`,
`unreal-skill`) + a SessionStart hook; ~813 tok always-on. No MCP server of its own — it drives the
same native `:8000` server we already use, so it does NOT conflict with `unreal_native_58`.

**Capabilities it surfaced that we did NOT have documented:**
- **`LiveCodingToolset.CompileLiveCoding`** — rebuild C++ **from the running editor**, blocking until
  the compile finishes and surfacing MSVC diagnostics. This removes our "kill editor → build → relaunch"
  cycle (editor holds the DLL). ⚠️ **Not enabled yet:** `LiveCodingToolset` ships with the engine but is NOT in our
  `.uproject` 18-toolset list — add `{"Name": "LiveCodingToolset", "Enabled": true}` and run
  `ModelContextProtocol.RefreshTools` before relying on it.
- **`AgentSkillToolset.ListSkills` / `.GetSkills`** — *in-engine* project skills, registered by the
  project/plugin and reachable ONLY through `call_tool` (they never appear in `list_toolsets`). Check
  these when starting unfamiliar work in a project; a matching project skill overrides generic defaults.
- Safety rules worth adopting: tool calls run on the **game thread** → strictly **sequential, never
  parallel**; always read the returned status (many tools fail without throwing); editor-only tools
  (asset creation) misbehave while PIE is running.

⚠️ **Gotchas for us:** Epic's docs say the plugin expects the MCP server to be named `unreal-mcp`; ours
is `unreal_native_58` (same URL, same 3 meta-tools — functionally fine, just a naming mismatch). Epic
also lists **AllToolsets** as a requirement — but AllToolsets broke our cook (`GameFeatureData`
AssetManager error); we run the 18-individual-toolset list **without `GameFeaturesToolset`** instead.
Do not "fix" that by re-enabling AllToolsets.

## See also
- `wairld-studio-tools` — `mcp.ps1` direct-HTTP helper, safe-launch rules, orchestration pattern.
- `3d-asset-pipeline` — what you're usually verifying/importing via this MCP.
