# UE Project Context — LittleWerse / WAIRLD

> This file is read by all `ue-*` skills to tailor advice to this project.
> Keep it current when engine version, modules, or plugins change.

## Engine
- **Unreal Engine 5.8** — Launcher/**BINARY** install at `D:/Games/UE_5.8` (5.8.0, CL 55116800; `Engine/Build/InstalledBuild.txt`
  present, no source distribution). The `.uproject` binds via `"EngineAssociation": "5.8"` — no build GUID is registered on this machine.
  ⚠️ A binary engine **cannot build Server targets** — `MMOKitServer` requires a source-built engine.
- Project migrated from 5.6 → 5.8. Build settings: `BuildSettingsVersion.V4` + `bOverrideBuildEnvironment = true` in BOTH
  `Source/LittleWerseEditor.Target.cs` and `Source/LittleWerse.Target.cs` — UE 5.8's shared build environment defaults four
  warning levels to `Error` while V4 leaves them `Off`; the override lets us build in the shared env without an engine
  rebuild. Do not remove it — the Game target needs it for BuildCookRun packaging.
- Include order: **not set explicitly** on `LittleWerse` / `LittleWerseEditor` (left at the UBT default that follows
  `BuildSettingsVersion.V4`). Only `MMOKitClient.Target.cs` / `MMOKitServer.Target.cs` set it, both to
  `EngineIncludeOrderVersion.Latest`.

## Project
- **Name:** LittleWerse (working title / metaverse brand: **WAIRLD**)
- **Root:** `D:/Unreal_claude/wairld_5.8` — the ONE AND ONLY working project. `D:/Unreal_claude/wairld` = READ-ONLY foundation/эталон: never modify, never delete. (The `wairld_5.6` audit copy was deleted 2026-07-24; `wairld` is now the only historical reference left.)
- **Type:** C++ project (has `Source/`).
- **Primary module:** `LittleWerse` (Runtime).
- **Targets:** `LittleWerse` (Game), `LittleWerseEditor`, `MMOKitClient`, `MMOKitServer`.

## Multiplayer / Networking
- **Topology: dedicated server (MMO)** via the **MMOKit** framework (`Plugins/MMOKitCode`,
  `MMOKitClient.Target.cs`, `MMOKitServer.Target.cs`).
- Networking work should assume server authority + client/dedicated-server split.
- See skill `ue-networking-replication` and agent `network-programmer` / `ue-replication-specialist`.

## Active plugins (enabled)
**WairldNet** (20k-player netcode client, see §Massive-scale server), ModelContextProtocol,
ToolsetRegistry, MCPClientToolset, EditorToolset (native UE 5.8 MCP), MMOKitCode, KawaiiPhysics,
VehicleSystemPlugin, RuntimeAudioImporter, EasySkyV2, AsyncLoadingScreen, UIWidgetsLib,
ReadWritePlugin, ModelingToolsEditorMode, Water/WaterExtras, LiveLink, HairStrands, plus
standard engine plugins. Note: project plugins under `wairld_5.8/Plugins/` are enabled by default
even when absent from the `.uproject` "Plugins" array (runtime-confirmed: WairldNet /
VehicleSystemPlugin / MMOKitCode all log at runtime).

## Plugin migration status — ALL PORTED TO 5.8 (enabled, building green, runtime-validated)
All previously-5.6 plugins were hand-migrated to 5.8 and re-enabled in `LittleWerse.uproject`:
- **ConvAI** — `TScriptDelegate<>`, Json getters wrapped in `TEXT()`, `EAllowShrinking`, `*Key`.
- **DLSS** — `IRefCountedObject` (AddRef→void, Release/GetRefCount→`FReturnedRefCountValue`).
- **Streamline** family + **NIS** — `OnBackBufferReadyToPresent`→`ISlateViewportProvider::GetBackBufferResource()`,
  guarded out removed `OnPreResizeWindowBackBuffer`/`OnSlateWindowDestroyed` for <5.8. Runtime: `DLSS_G eOk`.
- **VaRest / GenAIForUnreal / SmoothSyncPlugin** — `TSharedString`→`FString`, `EAllowShrinking`, `FString::Chr`.
- **MMOKit/Vehicle/RuntimeAudioImporter/RuntimeMetaHumanLipSync/ZenDyn/WorldSpawner** — recompiled; all `.uplugin` `EngineVersion`→5.8.0.
- **UnrealMCP** (chongdashu) — superseded by native `ModelContextProtocol` + `ToolsetRegistry`/`MCPClientToolset`/`EditorToolset`.
  **Now `Enabled: false` in `.uproject`** (plugin folder `Plugins/UnrealMCP` still on disk, unused). Its Claude Code entry
  (`unreal`, TCP 55557) is likewise disabled in `.mcp.json` — do not re-enable either.

> ⚠️ KNOWN RISK (verify in PIE): the Streamline 5.8 port skips the removed resize/destroy cleanup hooks
> (view-untracking + `OnSwapchainDestroyed`) — possible stale view tracking on window resize. For 100%
> correct DLSS Frame Generation, NVIDIA's official UE 5.8 Streamline release is the clean drop-in.

## Build / run
```bash
# Build editor target
"D:/Games/UE_5.8/Engine/Build/BatchFiles/Build.bat" LittleWerseEditor Win64 Development \
  -Project="D:/Unreal_claude/wairld_5.8/LittleWerse.uproject" -WaitMutex
# Launch editor (detached; -unattended kills modals; ExecCmds starts the MCP server on :8000)
"D:/Games/UE_5.8/Engine/Binaries/Win64/UnrealEditor.exe" "D:/Unreal_claude/wairld_5.8/LittleWerse.uproject" \
  -unattended -nosplash -nopause -ExecCmds="ModelContextProtocol.StartServer"
```

## MCP (AI control of the editor)
- **Native Epic "Unreal MCP" plugin** serves MCP over HTTP at **`http://localhost:8000/mcp`**.
- Does **NOT** reliably auto-start — always launch the editor with
  `-ExecCmds="ModelContextProtocol.StartServer" -unattended` (proven recipe in skill `wairld-studio-tools`).
- Registered in Claude Code as MCP server `unreal_native_58` (http transport). The legacy `unreal`
  entry (chongdashu bridge, TCP 55557) is disabled in `.mcp.json` — do not use it.
- Enabled toolset plugins (22 total in `.uproject`): core `ModelContextProtocol`, `ToolsetRegistry`, `MCPClientToolset`, `EditorToolset`,
  plus **18 individual toolsets**: `AIModuleToolset`, `AnimationAssistantToolset`, `AutomationTestToolset`, `ConfigSettingsToolset`,
  `ConversationToolset`, `DataRegistryToolset`, `DataflowAgent`, `GameplayTagsToolset`, `GASToolsets`, `NiagaraToolsets`, `PCGToolset`,
  `PhysicsToolsets`, `PluginToolset`, `SemanticSearchToolset`, `SlateInspectorToolset`, `StateTreeToolset`, `UMGToolSet`, `WorldConditionsToolset`.
- ⚠️ **Never enable `AllToolsets`** — Epic's docs recommend it, but it BROKE our cook (GameFeatureData AssetManager error).
  `GameFeaturesToolset` is intentionally omitted. This is not a bug to be fixed.
- MCP tool calls run on the game thread → strictly **SEQUENTIAL**, never issue them in parallel.
- Tools are discovered on demand: `list_toolsets` → `describe_toolset` → `call_tool` (helper: `D:\Unreal_claude\mcp.ps1`).

## Massive-scale server (20k players in one location)
Stock UE / Replication Graph caps ~1000 co-located. For the 20k goal we run a **decoupled authoritative
C++ simulation server** (UE = render client), BigWorld/KBEngine **cellapp** model. Built & measured:
- **`D:/Unreal_claude/WairldServer`** — standalone C++20 (build with `cl.exe`, not cmake): EnTT ECS +
  grid-AOI (relevant-cap 150) + bit-packed delta protocol + MTU-safe UDP fragmentation + cellapp sharding
  (single- and **multi-process**, cross-process ghost-sync + handoff, ownership conserved).
  20k @30Hz = 0.3ms/tick single node; 4-process cluster = per-node 0.073ms.
- **`Plugins/WairldNet`** (UE client) — `UWairldNetClient` GameInstanceSubsystem: UDP recv, decode snapshots,
  LOD render (NEAR pooled character actors + FAR ISM). Proven end-to-end in PIE (3617 packets @30Hz).
- The project's `UMMOReplicationGraph` (in MMOKitCode) carries the 300→1000 tier (UE-native).
- **See `D:/Unreal_claude/PROJECT_STATUS.md` (master doc) and `WairldServer/README.md`.**

## Conventions
- Match surrounding code style. UE naming: `U`/`A`/`F`/`E` prefixes, `b` for bools.
- Prefer `FindFirstObject<T>()` over removed `ANY_PACKAGE` (5.8).
- Editor-only code guarded by `WITH_EDITOR` / placed in Editor modules.
- Use the studio: delegate to role agents (`network-programmer`, `unreal-specialist`, `ue-replication-specialist`,
  `performance-analyst`, etc.) with the matching `ue-*` skill. Build/verify before declaring done.
