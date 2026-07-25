---
name: wairld-studio-tools
description: WAIRLD/LittleWerse studio toolkit — ALWAYS load FIRST for ANY task touching the UE 5.8 editor, MCP, MapForOleg_WP/any map, assets/blueprints, C++ builds, cook/package, VRAM/perf, or the WairldServer. Covers driving the live editor via direct-HTTP MCP and the console bridge, the orchestration pattern (delegate heavy work to subagents), launch rules that avoid the modal-hang and self-kill traps, safe headless ops (no OOM), and the project-folder layout. Triggers on: редактор, запусти редактор, карта, сборка, билд, кук, ассет, блюпринт, производительность, машина, транспорт, editor, launch editor, map, build, cook, package, asset, blueprint, perf, VRAM, vehicle.
---

# WAIRLD studio tools (auto-load for ALL studio work)

**Invoke automatically for ANY task touching: the UE 5.8 editor, MCP, MapForOleg_WP/any map, assets/blueprints,
builds, cook/package, or VRAM/perf. Do NOT improvise editor/MCP/build work — follow these proven steps.**
Dev box: RTX 5080 **16GB VRAM**, 64GB RAM. Engine: **UE 5.8** `D:\Games\UE_5.8` — a BINARY/launcher build (cannot build Server targets). (UE 5.6 is still installed at `C:\Program Files\Epic Games\UE_5.6` but is no longer used by this project.)

## 0. PROJECT FOLDERS (migration COMPLETE — 5.8 only)
- `D:\Unreal_claude\wairld` — **FOUNDATION / эталон. READ-ONLY — NEVER modify or delete.**
- `D:\Unreal_claude\wairld_5.8` — **migration target on UE 5.8 (final)**. Native Epic MCP here.
- Docs: `PROJECT_POSTMORTEM.md`, `AUDIT_5.6_FULL.md` (full catalog), `MIGRATION_PLAN_5.6_to_5.8.md` (§12 = migration build).
- Networking (reusable): `WairldServer` (C++ AOI 20k), `WairldAuthServer` (C# REST :8088), `WairldNet` plugin.

## 1. ORCHESTRATION — delegate heavy work to subagents BY DEFAULT
Keep the main context clean. For heavy/iterative work (MCP enumeration with huge outputs, build-fix loops, plugin
migration, file audits): **spawn a subagent (Agent tool)** that does the work + **writes the deliverable to a file**
and returns only a ≤150-word summary. Give it: exact paths, the constraint "only modify wairld_5.8, never
wairld", and "write to <file>, return short summary". Run independent subagents in parallel (one message).
Proven this session: plugin 5.8-migration + crash-bisection done by subagents off the main context.

## 2. DRIVE THE LIVE EDITOR via MCP — direct-HTTP (Claude's MCP client does NOT auto-attach)
### 5.8 — NATIVE Epic MCP (`ModelContextProtocol`) — PREFERRED, deep control
- Does **NOT auto-start.** Launch editor with `-ExecCmds="ModelContextProtocol.StartServer"` → serves
  `http://localhost:8000/mcp` (DefaultServerPort). Enable plugins: `ModelContextProtocol`, `ToolsetRegistry`, `MCPClientToolset`, `EditorToolset` (gives EditorAppToolset: viewport/PIE/actors).
- Call via **`D:\Unreal_claude\mcp.ps1`** (POST initialize → `Mcp-Session-Id` → notifications/initialized → tools/call; parse SSE `data:`).
- **Console/Python on a LIVE editor without MCP:** `wairld_5.8\Tools\console_bridge.py` (file-queue bridge). Gotchas: MCP jams if a client died; `GConfig` is cached (edit the ini BEFORE launch); `load_asset`→`get_asset` must span ticks.
- **Perf regression gate:** `wairld_5.8\Tools\perf_gate.ps1` (one-shot; loads `MapForOleg_WP`).
- 3 meta-tools: `list_toolsets`, `describe_toolset {toolset_name}`, `call_tool {toolset_name, tool_name, arguments}`. Key toolsets:
  `EditorToolset.EditorAppToolset` (StartPIE, CaptureViewport, GetCameraTransform, SelectActors, SearchCVars),
  `...asset.AssetTools`, `...blueprint.BlueprintTools`, `...scene.SceneTools`, `EditorToolset.LogsToolset`.

## 3. LAUNCH RULES (hard-won — avoid the traps that wasted a night)
- **ALWAYS `-unattended -nosplash -nopause`** on GUI launches → avoids source-control + "built for different version" modal HANGS (editor sits at 0.3GB RAM forever).
- **`bForceCompilationAtStartup=True`** (Saved/Config/WindowsEditor/EditorPerProjectUserSettings.ini) → skips the "Target Upgrade Required" V4/V7 modal.
- **NEVER launch+monitor the editor in ONE foreground PowerShell command.** On the 2-min harness timeout (exit 143) the
  whole process tree is killed — including the editor. Launch DETACHED in one quick command (`Start-Process -PassThru`,
  return immediately); poll status in SEPARATE short (<2-min) commands.
- Gentle big-project first-open: `[/Script/UnrealEd.EditorLoadingSavingSettings] LoadLevelAtStartup=None` +
  `[DevOptions.Shaders] NumUnusedShaderCompilingThreads=4` + low `[ScalabilityGroups]` (shadows/GI/reflections=0).
- PowerShell 5.1: NO inline `if(...)` expression (use if/else statements); NO `tail` (use `Get-Content -Tail`).

## 4. SAFE HEADLESS asset ops (no render → no VRAM OOM) — PREFER for batch
`UnrealEditor-Cmd.exe <proj> -run=pythonscript -script=<f>.py -EnablePlugins=PythonScriptPlugin -nullrhi -unattended -nosplash -nopause`
- GC every N loads, try/except per asset, write a restore-record. Exit 1 = usually the warning tally (check the script's output).
- NOTE: the `ResavePackages` commandlet crashes headless on a `RegisteredElementType` (TypedElementFramework) assert — use the GUI editor for full-project resave/upgrade.

## 5. 16GB-VRAM optimization (Config, REVERSIBLE)
MapForOleg root cause = **monolithic landscape (~2076 components) + edit-layer batched merge needing >11GB in ONE alloc**
(5.8-specific; opened on 12GB in 5.6). **DONE — fixed via World Partition + LandscapeStreamingProxy:** `MapForOleg_WP`
is the live map (`EditorStartupMap`); the legacy monolithic `MapForOleg` is kept only as a fallback — do not open it.
Extra levers: `landscape.BatchedMerge.MaxResolutionPerRenderBatch`; MaxTextureSize=1024; `r.RayTracing=False`;
`[TextureStreaming] PoolSizeVRAMPercentage=0` + `r.Streaming.PoolSize=1500` (`r.Streaming.PoolSizeVRAMPercentage`=FAKE);
MetaHuman MinLod=2; Lumen/Reflections/DistanceFields off; small window `-windowed -ResX=1280 -ResY=720`.

## 6. MIGRATION 5.6→5.8 fixes (HISTORICAL — migration done; see MIGRATION_PLAN §12. The crash rule below is still live.)
- `LittleWerseEditor.Target.cs`: add `bOverrideBuildEnvironment = true` (V4 vs 5.8-shared Error warning levels).
- `.uplugin` EngineVersion "5.6"→"5.8.0" (else version-mismatch modal). Plugin C++ breaks: `IRefCountedObject::AddRef`→void;
  `FSlateRenderer::OnPreResizeWindowBackBuffer`/`OnSlateWindowDestroyed` removed→`ISlateViewportProvider`; JSON `FStringView`+`TEXT()`;
  `EAllowShrinking`; `UE::FSharedString` map keys. `ProjectCleaner` is enabled (needs `GuidedTutorials`) — but do NOT trust its output here: it misreports World Partition OFPA External Actors as "corrupted" (46 222 false positives), so never run its `-full_cleanup` / `-delete_files_corrupted` commandlets.
- **Crash fix:** NEVER load a Blueprint class in a UCLASS CONSTRUCTOR/CDO (e.g. AWairldGameMode `FClassFinder`) — runs before
  `RegisterEngineElements()` → `RegisteredElementType` assert. Resolve lazily (`GetDefaultPawnClassForController`).

## Golden rules
- `wairld` (foundation) is sacred — read-only, never mutate/delete. It is now the only remaining historical reference. Work in `wairld_5.8` — the one and only working project.
- Back up before mutating any main map; keep the editor C++ build GREEN after any plugin/config change.
- Prefer headless + subagents over interactive GUI on this 16GB box. **Verify each step — don't fire-and-forget.**
- Apply the RESEARCH-FIRST rule (CLAUDE.md): after 2 failed attempts, STOP and look it up (this skill, engine source, docs).
