# Project quality issues (2026-06-22, from cook logs)

⚠️ **ATTRIBUTION (Olegin, 2026-06-22):** the original team built on **UE 5.6** — the **5.6→5.8 migration was done
by us**, so migration-side breakage (the Enhanced Input `EnhancedInputAction None` nodes below) is OUR migration
debt, NOT the team's fault. The **team's actual systemic mistakes** are: (1) a **single monolithic landscape**
(one giant un-tiled land mass that doesn't fit/stream and OOM-crashed the editor — should have been World
Partition/tiled from the start); (2) **no optimization pass** (marketplace-pack assembly: tens of GB unused
content, dupes, untuned texture streaming, heavy persistent-level assets); (3) **Nanite not set up** (static
building/env geo shipped without Nanite → draw-call explosion + LOD pop); (4) **a network/replication tier never
designed for this online format** (stock UE can't hold 20k co-located → we built the custom C++ authoritative
server). The network tier (WairldServer/GNS/sharding/predict-reconcile) is ours and clean.

## 🔴 1. ~20 Blueprints fail to compile — botched Legacy Input → Enhanced Input migration
The biggest systemic defect: the devs switched the project to Enhanced Input but left **broken input nodes** in
many gameplay Blueprints. At cook these log `[Compiler]` errors ("InputAction references unknown action",
"input axis references unknown", "EnhancedInputAction None", "Action Value X/Y pin no longer exists"). Affected:
- **Vehicles:** `BP_VehicleBase`, `Vehicle_Hatchback`, `Vehicle_MilitaryMPV`, `Vehicle_Pickup`, `Vehicle_SemiTruck`,
  `Vehicle_DemoBase`, `Vehicle_DemoBase_Roket`, `BP_TestCarCarrier` — broken steering/throttle input axes.
- **Animals:** `ABP_Bear`, `ABP_Boar`, `ABP_DeerBP`, `ABP_Fox`, `ABP_Rabbit`, `ABP_Wolf` — input + BlendSpace player nodes.
- **Player/UI:** `BP_BaseMinimapPawn`, `BP_BasePawnController`, `DemoCharacter`, `WBP_NewCharSelectio`.
- **MetaHuman:** `RTG_metahuman_base_skel_AnimBP` (IK Retargeter), `BP_MANNY_META` (anim ref).
**Impact:** these actors will have broken/missing input + some broken anim at runtime. **Fix = GUI**: open each BP,
re-bind the input to the project's Enhanced Input Actions (or delete dead nodes), recompile. This is the #1 quality
item and it needs the editor (input-node surgery isn't safe headless).

## 🟠 2. 5,815 assets "saved with empty engine version"
A migration artifact (marketplace packs + the 5.6→5.8 move). Harmless at runtime but noisy and a compatibility
risk. **Fix = headless mass-resave** (re-stamps the engine version; content unchanged) — I can do this autonomously
if you want (batched + GC-safe). Deferred as low-priority (cook tolerates it).

## 🟡 3. Companion SEATED animations removed to unblock the cook (feature gap)
The MetaHuman-converted seated anims (`am_Sit*`) have a hard UE5.8 cook bug (Skeleton==nullptr/zero-key-hash).
I moved them to the archive so the game cooks; the AI companion currently has NO seated animations. To restore
the feature: re-import the seated anims from FBX source (the cook bug is in the converted assets) — needs the
source + the editor. Standing/talking companion anims are intact.

## 🟢 4. Marketplace-demo bloat (addressed)
The project carries ~66 GB of marketplace packs; most is unused. 27 GB of clearly-unused vendor packs archived;
unused cook maps (Racing/RacingMap/TestOnlineMap, 0 refs) trimmed. The BUILD was already map-filtered so demos
mostly weren't shipping; this trims the rest. See `OUTPUT_OPTIMIZATION.md`, `UNUSED_DELETE_LIST.md`.

## ✅ CONFIRMED from the LIVE editor loading MapForOleg (2026-06-22, via MCP)
With MapForOleg actually open in the editor, the log is authoritative:
- **3 hard `LogBlueprint: Error` (cook blockers):** `ImposterSystem/BP_BasePawnController`,
  `ImposterSystem/InDev/CarSystem/BP_TestCarCarrier` (InDev/dev-scratch), `MinimapSystem/BP_BaseMinimapPawn`.
- **19 distinct `[Compiler]` WARNING assets** (won't block cook but flag the migration debt): the VehicleSystem
  demo vehicles + ForestAnimals ABPs + UI/CC widgets listed above. Classic markers:
  `FMemberReference::ResolveMember (GetOwningPlayer / K2_GetComponentsByClass) bSelfContext==true, no scope`.
- **Harmless noise (ignore):** failed optional DLLs (VtuneApi, WinPixGpuCapturer, Wintab32, aqProf — not installed);
  ConvAI "EMBED API KEY MISSING" (hardcoded key, leave per Olegin); UDS_KA/M_Glass "missing Nanite usage flag"
  (cosmetic — a material used on a Nanite mesh; set the flag if you want it clean).

## 🟠 5. BROKEN SUBLEVEL in MapForOleg — FIXED (2026-06-22)
The live load surfaced: `LogLevelInstance: Error: Failed to load LevelInstance Actor 'MapForOleg...
LevelInstance_41' because it refers to an invalid package ('/Game/MirHadFolder/Packs/OldFactory/Maps/Demo')`.
Cause: I had archived `MirHadFolder/Packs/OldFactory` as "unused vendor pack" — but MapForOleg uses it as a
**LevelInstance sublevel**. **Restored** OldFactory (646 MB, 379 files) from `_archive_unused_assets` back to
`wairld/Content/MirHadFolder/Packs/OldFactory` → the sublevel resolves again. Verified the OTHER 12 archived
packs have **zero** references from MapForOleg (only OldFactory was wrongly archived). Lesson: a pack can be
referenced by a LevelInstance without showing in a flat dependency scan — always check LevelInstance refs.

## Recommended priority for a quality pass (with the editor / you)
1. Fix the **3 hard BP Errors** first (ImposterSystem ×2 + MinimapSystem) — these are the actual clean-cook
   blockers (#30). The 19 compiler *warnings* are quality debt, not cook blockers.
2. Fix the ~20 input-broken Blueprints (GUI) — the real gameplay-quality blocker.
3. Decide companion seated-anim restore (FBX re-import) vs leave.
4. Optional: mass-resave to clear the 5,815 empty-version warnings.
