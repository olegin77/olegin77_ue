# UE Project Context — LittleWerse / WAIRLD

> This file is read by all `ue-*` skills to tailor advice to this project.
> Keep it current when engine version, modules, or plugins change.

## Engine
- **Unreal Engine 5.8** (installed at `D:/Games/UE_5.8`, registered build GUID `{D996ACC1-4D85-F33F-CF0A-E583B28587BD}`).
- Project migrated from 5.6 → 5.8. Build settings: `BuildSettingsVersion.V4` with the four
  5.8 shared-environment warning levels forced to `Error` (see `Source/LittleWerseEditor.Target.cs`).
- Include order: `Unreal5_6` (not yet bumped to `Unreal5_8`).

## Project
- **Name:** LittleWerse (working title / metaverse brand: **WAIRLD**)
- **Root:** `D:/Unreal_claude/wairld`
- **Type:** C++ project (has `Source/`).
- **Primary module:** `LittleWerse` (Runtime).
- **Targets:** `LittleWerse` (Game), `LittleWerseEditor`, `MMOKitClient`, `MMOKitServer`.

## Multiplayer / Networking
- **Topology: dedicated server (MMO)** via the **MMOKit** framework (`Plugins/MMOKitCode`,
  `MMOKitClient.Target.cs`, `MMOKitServer.Target.cs`).
- Networking work should assume server authority + client/dedicated-server split.
- See skill `ue-networking-replication` and agent `network-programmer` / `ue-replication-specialist`.

## Active plugins (enabled)
ModelContextProtocol, MCPClientToolset (native UE 5.8 MCP), MMOKitCode, KawaiiPhysics,
VehicleSystemPlugin, RuntimeAudioImporter, EasySkyV2, AsyncLoadingScreen, UIWidgetsLib,
ReadWritePlugin, ModelingToolsEditorMode, Water/WaterExtras, LiveLink, HairStrands, plus
standard engine plugins listed in `LittleWerse.uproject`.

## Plugin migration status — ALL PORTED TO 5.8 (enabled, building green, runtime-validated)
All previously-5.6 plugins were hand-migrated to 5.8 and re-enabled in `LittleWerse.uproject`:
- **ConvAI** — `TScriptDelegate<>`, Json getters wrapped in `TEXT()`, `EAllowShrinking`, `*Key`.
- **DLSS** — `IRefCountedObject` (AddRef→void, Release/GetRefCount→`FReturnedRefCountValue`).
- **Streamline** family + **NIS** — `OnBackBufferReadyToPresent`→`ISlateViewportProvider::GetBackBufferResource()`,
  guarded out removed `OnPreResizeWindowBackBuffer`/`OnSlateWindowDestroyed` for <5.8. Runtime: `DLSS_G eOk`.
- **VaRest / GenAIForUnreal / SmoothSyncPlugin** — `TSharedString`→`FString`, `EAllowShrinking`, `FString::Chr`.
- **MMOKit/Vehicle/RuntimeAudioImporter/RuntimeMetaHumanLipSync/ZenDyn/WorldSpawner** — recompiled; all `.uplugin` `EngineVersion`→5.8.0.
- **UnrealMCP** (chongdashu) — disabled, superseded by native `ModelContextProtocol` + `AllToolsets`.

> ⚠️ KNOWN RISK (verify in PIE): the Streamline 5.8 port skips the removed resize/destroy cleanup hooks
> (view-untracking + `OnSwapchainDestroyed`) — possible stale view tracking on window resize. For 100%
> correct DLSS Frame Generation, NVIDIA's official UE 5.8 Streamline release is the clean drop-in.

## Build / run
```bash
# Build editor target
"D:/Games/UE_5.8/Engine/Build/BatchFiles/Build.bat" LittleWerseEditor Win64 Development \
  -Project="D:/Unreal_claude/wairld/LittleWerse.uproject" -WaitMutex
# Launch editor
"D:/Games/UE_5.8/Engine/Binaries/Win64/UnrealEditor.exe" "D:/Unreal_claude/wairld/LittleWerse.uproject"
```

## MCP (AI control of the editor)
- **Native Epic "Unreal MCP" plugin** serves MCP over HTTP at **`http://localhost:8000/mcp`**.
- Auto-starts on editor launch (`Config/DefaultEditorPerProjectUserSettings.ini` →
  `bAutoStartServer=True`, `ServerPortNumber=8000`).
- Registered in Claude Code as MCP server `unreal` (http transport).
- Tools are discovered on demand (`bEnableToolSearch=True`): `list_toolsets` → `describe_toolset` → `call_tool`.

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
