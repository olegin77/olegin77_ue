# UE 5.8 C++ rules (LittleWerse / WAIRLD)

## API / migration
- **No `ANY_PACKAGE`** — removed. Use `FindFirstObject<T>(TEXT("Name"))` /
  `StaticFindObject` with an explicit outer, or load by full path `/Script/Module.Class`.
- Prefer 5.8 container APIs: `TArray::Pop(EAllowShrinking::No)`, `RemoveAt(i, EAllowShrinking::No)`.
- `IRefCountedObject::AddRef/Release` now return `FReturnedRefCountValue` — match the signature.
- Keep editor-only code in `WITH_EDITOR` guards or Editor-type modules.

## Style
- UE naming: `U`*UObject*, `A`*AActor*, `F`*struct*, `E`*enum*, `I`*interface*; `b` prefix for bools.
- Match the style of the surrounding file (comment density, naming, idioms).
- One module dependency added to `*.Build.cs` per actual `#include` need — no speculative deps.

## Networking (dedicated-server MMO via MMOKit)
- Assume **server authority**. Validate on the server; never trust client input.
- Replicate via `GetLifetimeReplicatedProps` + `DOREPLIFETIME`; use RPCs with correct
  `Server`/`Client`/`Multicast` + reliability. See skill `ue-networking-replication`.
- Split client/dedicated-server concerns. `MMOKitClient` still builds, but **`MMOKitServer` CANNOT be built**
  on the binary/launcher UE 5.8 at `D:/Games/UE_5.8` ("Server targets are not currently supported from this
  engine distribution") — production authority is the custom C++ `WairldServer`.

## Build discipline
- After C++ changes, build `LittleWerseEditor Win64 Development` and treat a red build as not done.
- Don't bump `BuildSettingsVersion`/`IncludeOrderVersion` casually — the project is pinned for
  5.8 shared-environment compatibility (see `Source/LittleWerseEditor.Target.cs`).

## Plugins
- Do not re-enable any plugin from the "pending 5.8 port" list in
  [`.agents/ue-project-context.md`](../../.agents/ue-project-context.md) until a 5.8 build exists.
