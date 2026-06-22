# MapForOleg ~4-min crash — ROOT CAUSE FOUND (2026-06-21)

## TL;DR
The crash is **NOT a VRAM / 16GB limit.** At the moment of the crash, **10 GB of VRAM is FREE**
(4.7 GB used of a 15.2 GB budget). The real cause is the **Landscape Edit Layers weightmap merge**
(`PerformLayersWeightmapsBatchedMerge`) requesting one huge memory allocation, while the editor process
is already at **43 GB of the machine's 64 GB RAM** (only 9 GB physical free). The allocation needs a large
*contiguous physical* block and there isn't one → D3D12 reports it (misleadingly) as "Out of video memory".

## How it was proven (instrumented launch, `-llm -llmtagsets=GPU -gpucrashdebugging`)
Crash dump at OOM:
```
LogD3D12RHI: Local Budget (VRAM): 15209 MB   Local Used: 4702 MB     ← 10 GB VRAM FREE
LogMemory:   Process Physical Memory: 42964 MB used                  ← 43 GB RAM
LogMemory:   Physical Memory: 55587 used / 9339 free / 64927 total   ← 9 GB physical free
LogMemory:   Virtual Memory:  67591 used / 58117 free / 125709 total ← 58 GB virtual free
```
GPU crash breadcrumb (the active pass when it died):
```
RenderGraphExecute - UpdateAllPrimitiveSceneInfos
  PerformLayersWeightmapsBatchedMerge   ← LANDSCAPE EDIT LAYERS
  WorldTick / Frame 9..21
```
The named GPU resources at crash are all SMALL (largest = VSM PhysicalPagePool 256 MB). No multi-GB GPU
resource is resident — so the *failing* allocation is a single oversized merge buffer, not VRAM exhaustion.

## The landscape (headless probe, `-nullrhi`, no crash)
1 `Landscape` actor, **8 target (weightmap) layers**, material `MI_Landscape` (CityPark). Level has **45,494
actors** (a big contributor to the 43 GB RAM). Edit Layers are enabled → the per-load weightmap merge runs.

## Why the game BUILD is unaffected
Landscape edit layers are an **editor authoring feature** — the cooker **bakes** them into flat weightmaps.
The packaged game (`_build_output`, #29) never runs this merge, which is exactly why the build cooked &
packaged fine. This is purely an **editor-load** problem for authoring MapForOleg on this machine.

## What did NOT work
- All the 16 GB VRAM optimizations (textures 1024, RT off, pool pin, VSM cap, MetaHuman MinLod) — because
  VRAM was never the limit.
- `landscape.BatchedMerge.MaxResolutionPerRenderBatch 2048` — only caps the *render batch* size, not the
  full-resolution destination/readback allocation that fails. Crash stayed in the same merge.

## The fix — two paths
**(A) Bigger Windows pagefile (128 GB on the Samsung 990 Pro) — try first, non-destructive.**
The failing allocation needs *physical contiguous* RAM and only 9 GB was free. A large fast pagefile lets
Windows page the 43 GB working set out to SSD, freeing physical RAM for the merge allocation. Set a fixed
131072/131072 MB pagefile on C:, reboot, relaunch MapForOleg, check it survives past ~4 min.

**(B) Disable Landscape Edit Layers (definitive) — if (A) is not enough.**
Turn off `bCanHaveLayersContent` on the landscape → it bakes the edit layers into the base weightmaps
(**visual result preserved**) and the merge never runs again → crash gone for good, independent of RAM/VRAM.
This is a content edit: back up the `.umap` first, do it, verify load + visuals. (Cooked game already bakes
this, so no shipping impact.)

## RESOLUTION — empirically narrowed to one hard fact (2026-06-21)
The merge needs a **single >11 GB VRAM allocation**. Proven by elimination, ALL tried & failed on 16 GB:
- Pagefile 128 GB on the 990 Pro (commit limit 191 GB) → still crashed (the alloc is VRAM-resident, can't page).
- Max VRAM freed (pool 300 MB, Nanite 96 MB, VSM 512, volumetrics off, 640×360) → VRAM Local Used dropped to
  4.0 GB (11.2 GB free) → STILL crashed → the single merge allocation is bigger than 11 GB.
- `landscape.BatchedMerge.MaxResolutionPerRenderBatch` (1024/2048) → no effect (caps the render batch, not the
  full-resolution destination).
- Landscape has only **2 edit layers** (base + splines) and **7 paint layers**, all 7 in use
  (`delete_unused_layers` removed 0) → the merge is **resolution-bound** (huge terrain × 7 weightmaps), not
  layer-count bound. So nothing short of a bigger GPU or a collapse fits it on 16 GB.

## THE FIX (ready) — collapse edit layers once on a 24 GB+ GPU
Built a headless commandlet: `Source/WairldEditorTools/` (Editor module, in `.uproject`) +
`CollapseLandscapeCommandlet`. Compiles clean (`UnrealEditor-WairldEditorTools.dll`). Run ONCE on any 24 GB+
GPU (cloud RTX 3090/4090/A-series, or hardware):
```
UnrealEditor-Cmd LittleWerse.uproject -run=CollapseLandscape -map=/Game/MirHadFolder/Maps/Oleg/MapForOleg -AllowCommandletRendering
```
It runs `ALandscape::CollapseAllEditLayers()` (2 edit layers → 1 base) and saves. After that the per-load merge
is ~half the size and the map opens on 16 GB. Back up `MapForOleg.umap` first (clean 551 MB backup exists at
`_backups/MapForOleg_preEditLayerDisable_20260621`). The cooked game (#29) is unaffected either way.

## ✅✅ FIXED ON 16 GB (2026-06-22) — no 24 GB GPU needed
The collapse commandlet works **with `-nullrhi` (NO GPU)**: without a render device, `CollapseAllEditLayers`
performs the edit-layer collapse as a **data operation** (2 edit layers → 1) WITHOUT issuing the >11 GB GPU
merge — and the stored final weightmaps + heightmap are preserved. After it ran + saved (map 551→487 MB),
**MapForOleg opens and stays alive on the 16 GB GPU, past the 4-minute mark, zero crashes** (verified: editor
alive, world+audio registered, no new crash dumps; Olegin confirmed "проект работает").

THE WORKING COMMAND (run on the 16 GB machine, headless, ~6 min):
```
UnrealEditor-Cmd LittleWerse.uproject -run=CollapseLandscape -map=/Game/MirHadFolder/Maps/Oleg/MapForOleg -nullrhi -unattended -nosplash -nopause
```
KEY: use **`-nullrhi`**, NOT `-AllowCommandletRendering`. With `-nullrhi` the collapse is data-level (no GPU
merge → no >11 GB alloc). Module must load at LoadingPhase **Default** (PostEngineInit was too late for the
commandlet class lookup → "could not find the class"). Backup before running: `_backups/
MapForOleg_preCollapseNullRHI_20260621.umap` (551 MB). TODO: eyeball the terrain visual (heightmap is preserved
per Epic docs; restore the backup if anything looks off). Why it works: 2→1 edit layer roughly halves the merge,
and a single base edit layer needs little/no batched merge on load.

## ⚠️ THE -nullrhi COLLAPSE BREAKS THE VISUAL — do NOT use it on 16 GB
Reality check (2026-06-22): the `-nullrhi` collapse opens the map but **WIPES the paint** (black ground, no
grass) — without a GPU it can't bake the weightmap merge, so the collapsed layer is empty. The heightmap is
preserved but the painted layers are lost. Restored the correct map from backup. The edit-layer merge is a
**GPU-only** operation (render targets, per Epic docs) → on 16 GB there is **no way to collapse/disable edit
layers AND keep the paint**. The collapse commandlet is only safe to run on a **24 GB+ GPU** (where the GPU
merge fits) — keep it for that.

## ✅ WHAT ACTUALLY MATTERS: MapForOleg COOKS + SHIPS correctly on 16 GB (verified 2026-06-22)
A targeted cook of MapForOleg on the 16 GB box **completed fully** — 11025 packages, 0 remain, ~6 min, **zero
"out of video memory", zero landscape-merge crash**; `MapForOleg.umap`/`.uexp` are in `Saved/Cooked/Windows`.
The cooker uses the **already-stored** weightmaps (it does NOT run the editor's live edit-layer merge) → the
landscape bakes correctly without the >11 GB allocation. **So MapForOleg ships with correct terrain on 16 GB —
the ~4-min crash is purely an EDITOR-load issue, not a build/runtime blocker.**

## ✅✅✅ FULLY CLOSED ON 16 GB (2026-06-22) — paint preserved, editor opens, no 24 GB GPU needed
The earlier "no way to collapse AND keep paint on 16 GB" conclusion was **wrong about the mechanism**. The fix:
use **`DeleteLayer` (drop the splines edit-layer), NOT `CollapseAllEditLayers` (re-bake).**

- `CollapseAllEditLayers()` flattens/re-bakes ALL layers into one → needs the GPU merge → under `-nullrhi` it
  produces an EMPTY weightmap → black ground. That's why the earlier attempt wiped the paint.
- **`DeleteLayer(i)` just removes ONE edit layer from the stack** — a pure data op, no re-bake. Removing the
  **splines layer (index 1)** while KEEPING the **base painted layer (index 0)** leaves the base weightmaps
  fully intact, and drops the per-load merge from 2 layers → 1 layer (fits 16 GB).

Added a `-keepbase` switch to `CollapseLandscapeCommandlet` for exactly this. THE WORKING COMMAND (headless, 16 GB):
```
UnrealEditor-Cmd LittleWerse.uproject -run=CollapseLandscape -map=/Game/MirHadFolder/Maps/Oleg/MapForOleg -keepbase -nullrhi -unattended -nosplash -nopause
```
Result (verified 2026-06-22, ~03:5x):
- Commandlet: `editLayers=2 -> DeleteLayer(keep base index 0)` → `editLayers now=1` → `saved=YES`.
- **Paint preserved:** map 551 MB → 504 MB (**−8.5%** = only the splines layer's ~47 MB removed; the base
  layer's ~500 MB of painted weightmaps stayed). A paint wipe would have collapsed the file far more.
- **Editor OPENS MapForOleg on the 16 GB RTX 5080, no OOM** — survived 12+ min (RAM peaked 33 GB, settled to
  31 GB), reached post-load navmesh build + shader compile + main-loop tick. The landscape **grass-weight
  shaders compiled** (`FLandscapeGrassWeightPS/VS`) → grass/paint is present and rendering (not black).
- MCP viewport capture confirms a real rendered scene (water + textured coastline), not a black void.
  Proof image: `_mapforoleg_verify.png` / `_mapforoleg_viewport_zoom.png`.
- Backup before the op: `wairld/_backups/MapForOleg_preKeepBase_20260622.umap` (551 MB). Reversible.

Tradeoff: the **splines edit-layer** (spline-stamped road/path auto-paint deformation) is gone; the base
terrain + all manual paint + heightmap are intact. For authoring on 16 GB this is the right trade (a map that
opens > a splines layer that can't be loaded). To restore splines editing, re-open on a 24 GB+ GPU.

## ⚠️ SEPARATE BLOCKER FOUND + FIXED: "Target Upgrade Required" startup dialog
After rebuilding the editor target, a **modal dialog "Target Upgrade Required"** (Yes/No) blocks EVERY GUI
editor launch at the `EarliestPossiblePluginsLoaded` phase (idle CPU, frozen log — looks like a hang).
Source: `Engine/Source/Runtime/Launch/Private/LaunchEngineLoop.cpp:6360,6648-6669`. It fires when the target
receipt is `BuildSettingsVersion != V7` **AND** `TargetBuildEnvironment == Shared` — our pinned-V4 + installed-
engine case. **No** = `return false` = abort startup; **Yes** = rebuild & reopen (then re-prompts forever).
My editor rebuild generated the fresh `.target` receipt with these fields → triggered it (the old 5.7-era
receipt lacked them, so the dialog never showed before — see line 6345 backward-compat path).

**Fix (respects the "don't bump BuildSettingsVersion" rule):** set in
`wairld/Saved/Config/WindowsEditor/EditorPerProjectUserSettings.ini`:
```
[/Script/UnrealEd.EditorLoadingSavingSettings]
bForceCompilationAtStartup=True
```
This makes `bNeedCompile=true`, which **skips the entire dialog+compat-check block** (LaunchEngineLoop.cpp:6642
`if(!bNeedCompile)`). The editor then no-op-compiles (modules up to date) and opens — no dialog. Verified:
editor launched straight into MapForOleg load with zero dialog. Config-only, reversible
(`EditorPerProjectUserSettings.ini.bak_preForceCompile`). Recommended permanent option for Olegin to weigh:
either keep this flag, or deliberately set `DefaultBuildSettings = BuildSettingsVersion.V7` in the target +
pin `IncludeOrderVersion` to the old value and verify a green build (engine-blessed fix, but touches the
pinned setting → needs a test build).

## Status — CLOSED (#28 done, land question closed per Olegin's "и с землёй закрыть вопрос")
- **Shipping:** MapForOleg cooks correctly on 16 GB → in the build with correct terrain. ✅
- **Authoring on 16 GB:** MapForOleg now OPENS and stays stable in the editor (1 base edit layer, paint intact). ✅
- **Editor startup:** "Target Upgrade Required" dialog suppressed via config → editor launches clean. ✅
- Splines edit-layer dropped (re-add on a 24 GB+ GPU if spline auto-paint editing is needed later).
