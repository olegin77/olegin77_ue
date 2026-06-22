---
name: wairld-studio-tools
description: WAIRLD/LittleWerse studio toolkit — how to DRIVE the live UE editor (direct-HTTP MCP), run safe headless asset operations (no OOM), apply the 16GB-VRAM optimization levers, and which external GitHub tools the studio uses. Use for ANY task touching the UE editor, MapForOleg, asset maintenance, VRAM/perf optimization, or studio tooling.
---

# WAIRLD studio tools (auto-loaded; use across all studio work)

Project: UE 5.8 dedicated-server MMO at `D:/Unreal_claude/wairld`. Dev box: RTX 5080 **16GB VRAM**, 63GB RAM.
Read [`PROJECT_STATUS.md`] + [`AUDIT_AND_PLAN.md`] + [`OPTIMIZATION_16GB_RESTORE.md`] first.

## 1. Driving the LIVE editor — DIRECT-HTTP MCP (the native Claude MCP client does NOT attach)
The Epic `unreal` MCP serves `http://localhost:8000/mcp` (auto-starts with the editor) but Claude Code's MCP
client fails to attach. **Workaround that WORKS:** call the server directly over HTTP via the PowerShell tool.
- Helper: `D:/Unreal_claude/mcp.ps1`, OR inline: POST `initialize` → grab `Mcp-Session-Id` header → POST
  `notifications/initialized` → POST `tools/call`. Parse SSE (`data:` lines).
- 3 MCP tools: `list_toolsets`, `describe_toolset {toolset_name}`, `call_tool {toolset_name, tool_name(short), arguments}`.
- ~40 toolsets. Key: `editor_toolset.toolsets.asset.AssetTools` (duplicate{path,new_path}, exists, move, delete,
  save_assets{asset_paths}, find_assets, create_folder, get_referencers), `...blueprint.BlueprintTools`
  (create{folder_path,asset_name,asset_type:{refPath}}), `EditorToolset.EditorAppToolset` (StartPIE, CaptureViewport,
  GetCameraTransform, SelectActors, SearchCVars), `...scene.SceneTools`, `EditorToolset.LogsToolset`.
- Launch editor for interactive work: `UnrealEditor.exe LittleWerse.uproject "<MapPkg>" -unattended -nosplash -nopause`
  (`-unattended` avoids the source-control startup-modal HANG).

## 2. SAFE headless asset operations (NO render → NO VRAM OOM, no time limit) — PREFER THIS for batch work
`UnrealEditor-Cmd.exe LittleWerse.uproject -run=pythonscript -script=<file>.py -EnablePlugins=PythonScriptPlugin -nullrhi -unattended -nosplash -nopause`
- Validated in-house scripts (reuse/adapt): `_texreduce.py` (cap MaxTextureSize, GC every 20 + per-folder —
  RAM-safe), `_refaudit.py` (AssetRegistry dependency/missing-ref audit; note: only scans /Game, NOT plugin content),
  `_metahuman_minlod.py` (raise SkeletalMesh MinLod). ALWAYS: GC every N loads (`unreal.SystemLibrary.collect_garbage()`),
  try/except per asset, write a restore-record file. Commandlet exit code 1 is usually just the warning tally — check the script's own output.

## 3. 16GB-VRAM optimization levers (all in Config, REVERSIBLE — see OPTIMIZATION_16GB_RESTORE.md)
Applied for MapForOleg: textures MaxTextureSize=1024; RayTracing OFF; texture pool pinned (`[TextureStreaming]
PoolSizeVRAMPercentage=0`, `r.Streaming.PoolSize=1500`); VSM cap; MetaHuman MinLod=2; Lumen/Reflections/DistanceFields
OFF; small editor window `-windowed -ResX=1280 -ResY=720`. RESULT: map loads + runs ~4 min then a persistent
single-large-render-alloc crash at the ~4-min mark (fragmentation / a specific post-load operation; NOT total VRAM).
Mode: SHORT-SESSION GUI work + headless for batch. Full stability needs 24GB+ GPU / World Partition.
`r.Streaming.PoolSizeVRAMPercentage` is a FAKE cvar — use the `[TextureStreaming]` ini section.

## 4. External GitHub tools (see STUDIO_TOOLING.md) — status
- `vendor/ProjectCleaner` (unused-asset audit; needs 5.8 port + build before enabling), `vendor/Fixup-Redirector`
  (NOT needed — project has 0 ObjectRedirectors), `vendor/vcpkg` + GameNetworkingSockets (built; wire into server = #19).
- Recommended (not installed): Claireon (2nd asset-MCP), Agones+Quilkin+Nakama (orchestration, Linux), Locust (load test).

## Golden rules for studio agents
- NEVER bulk-delete "template/starter" content without checking the MAIN MAP's references (past mistake: deleted
  StarterContent/vehicles that MapForOleg used → 8359 broken refs).
- Back up before mutating the main map; verify the editor C++ build stays GREEN after any plugin/config change.
- Prefer headless asset ops over GUI on this 16GB box.
