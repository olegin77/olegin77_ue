# Output (ship build) optimization — findings & the one decision left for Olegin (2026-06-22)

## The build is ALREADY well-optimized
The packaged build (`_build_output`, #29) already uses every standard lever:
- **IoStore** (.ucas/.utoc) with **Oodle** compression — and IoStore does **chunk-level dedup**, so byte-identical
  content is stored ONCE automatically (no source dedup needed for the output).
- **BCn** GPU texture compression (applied at cook).
- **Map-filtered cook** — only `+MapsToCook` + their dependencies cook; the 27 GB unused vendor packs are NOT in
  the build (already archived out).

## Texture dedup — investigated, NOT done (correctly)
Checked 3 ways (name+dims → DiskSize → file-hash). Conclusion: the same-name 8K textures are mostly
**character-specific MetaHuman faces** (FaceNormal_MAIN etc. differ per character) — **deduping them = quality
loss**, which you forbade. True dups (shared base maps) are few, and IoStore already dedups identical content in
the build. Safe source-dedup (if wanted) = the editor's **Consolidate** tool (you confirm each merge), not headless.
Report: `TEXTURE_DEDUP_AUDIT.md`.

## ✅ THE real remaining output optimization = trim DEMO maps from the cook (your scope call)
`+MapsToCook` currently ships marketplace-demo / non-WAIRLD maps that pull in GBs of SWdesigner content. I already
removed 2 unambiguous ones (ShoppingMall/SHopping = archived/dangling, Test_RacIngGame = dev scratch). The rest is
**your decision** (I won't cut maps you might want):

| Map | Likely | Recommend |
|---|---|---|
| `/Game/MMOKit/MMO_Maps/IP_SET_LEVEL` | MMOKit game logic | **KEEP** |
| `/Game/MirHadFolder/Maps/Oleg/MapForOleg` | THE main map | **KEEP** |
| `/Game/MirHadFolder/Maps/MapForElbek` | game map (MirHadFolder) | **KEEP** |
| `/Game/LittleWerseContent/.../TestOnlineMap` | game content (online test) | keep? |
| `/Game/SWdesigner/Racing/Maps/Racing` + `RacingMap` + `garage1` | racing DEMO | **likely REMOVE** |
| `/Game/SWdesigner/OfficeInterior/Maps/Office_` | demo OR metaverse interior? | your call |
| `/Game/SWdesigner/HouseInterior/Level/Interior` + `ManhattanLivingInterior` | demo OR metaverse interior? | your call |

**If these are NOT WAIRLD game content**, removing them from `+MapsToCook` (DefaultGame.ini) + re-cooking makes the
build dramatically smaller with ZERO quality loss to the actual game. Tell me which to keep and I trim + repackage.
Config backup: `_backups/DefaultGame.ini.bak_preCookTrim`.

## ✅ SCOPE RESOLVED via teleport/reference analysis (2026-06-22) — `_teleport_scope.txt`
Used the project's OWN logic (what the teleports + game BPs reference) to decide scope, evidence-based:
- **MapForOleg** sublevels: `SWdesigner/Villas/VillaInterior_1` + `Car_Dealer/Maps/Demo` → in the game.
- **garage1** ← `MMOKit/MINIGAMES/Roam/BP_PC_ROAM` → it's a MINIGAME → keep.
- **Office_ / Interior / ManhattanLivingInterior** ← `BP_PC_SOLO`, `BP_PC_City`, `BP_BuildingCarrier` → metaverse
  interiors the building system places → keep.
- **Racing, RacingMap, TestOnlineMap** → **refs=0** (nothing references them, not teleport targets) → REMOVED.
  (The devs imported the racing pack but only wired `garage` as a minigame; Racing/RacingMap were dead weight.)
Final cook list = 7 real-game maps. Config backup: `_backups/DefaultGame.ini.bak_preCookTrim`.

## ✅ AAA MESH + TEXTURE OPTIMIZATION (2026-06-22, lossless / quality-preserving)
- **Nanite enabled on +204 opaque building/environment static meshes** (CityPark buildings, MapForOleg
  `_GENERATED` modeling geometry, architecture, merged roads). Coverage 85.4% → ~90% (4403 meshes total).
  Nanite is **lossless geometry** — it removes the draw-call explosion + LOD pop on the city/main map (the #1
  AAA perf+visual lever). Skipped 21 translucent + all hair/groom cards (Nanite unsuitable there) — verified safe.
  Cook rebuilt the Nanite data with **0 errors**. Reversible: `_nanite_changed.txt` (set `enabled=False`).
- **Texture streaming**: 40 large textures were flagged `NeverStream` (fully VRAM-resident forever) → switched to
  streaming. Same pixels, mips load on demand → lower VRAM. Reversible: `_texture_stream_changed.txt`.
- **NOT touched (would risk quality/breakage)**: texture resolution (8K hero stays 8K), Virtual Textures (needs
  material rewiring → black materials if done blind), foliage Nanite (wind WPO + masked leaves), vehicles (glass/WPO).
  These are GUI/judgement calls left for you.
- Tooling note (from GitHub research): native Python API does the Nanite batch-enable; for further LOD work the
  **Simplygon** plugin (free, Epic-owned, built into UE) and **Mesh Optimizer Champ** (free, draw-call merging) are
  the go-to. Nanite makes most of that unnecessary for static geometry.

## Bottom line
Output is compression/dedup-optimal (IoStore/Oodle/BCn). Applied the safe AAA wins: **scope-trim (−3 GB cook),
Nanite on the city/building geometry, texture-streaming**. The remaining levers are **decisions** (which demo maps
ship; Lumen-on-for-ship vs 16 GB; texture resolution) — content/hardware calls for you, not blind automation.
