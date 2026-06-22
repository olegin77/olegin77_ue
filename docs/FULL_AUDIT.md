# LittleWerse / WAIRLD — FULL PROJECT AUDIT (2026-06-21, read-only)

Systematic inventory of EVERYTHING via the Asset Registry (`_full_audit.py`, headless `-nullrhi`, no risk).
Scope: `/Game` = **31,299 assets, 110 maps**.

## Asset inventory (by class)
| Class | Count | | Class | Count |
|---|---|---|---|---|
| StaticMesh | 10,329 | | SkeletalMesh | 364 |
| Texture2D | 9,171 | | Skeleton | 63 |
| MaterialInstanceConstant | 3,726 | | AnimBlueprint | 81 |
| AnimSequence | 2,079 | | AnimMontage | 67 |
| Material | 1,350 | | ControlRigBlueprint | 46 |
| Blueprint | 913 | | IKRig / IKRetargeter | 33 / 27 |
| PoseAsset | 540 | | GroomAsset / Binding | 38 / 38 (hair) |
| MaterialFunction | 478 | | NiagaraSystem / Script | 33 / 24 |
| SoundWave | 333 | | ParticleSystem (legacy) | 64 |
| WidgetBlueprint | 178 | | SoundCue | 78 |
| PhysicsAsset | 146 | | World (maps) | 110 |
| FoliageType (ISM) | 120 | | DataTable | 52 |
| TextureCube | 39 | | LevelSequence | 12 |

## TEXTURES — 9,171 (~63 GB uncompressed; main VRAM/disk driver)
| Max dim | Count |
|---|---|
| 8192 (8K) | **146** |
| 4096 (4K) | **2,557** |
| 2048 | 3,582 |
| 1024 | 1,257 |
| <1024 | 1,629 |
- 🔴 **8K textures are mostly MetaHuman body/face maps, and DUPLICATED**: the same maps exist under BOTH
  `/Game/MetaHumans/Common/...` AND `/Game/LittleWerseContent/CarsShop/MetaHumans/Common/...` (female/male body
  cavity/normal/roughness/mask, faces). → dedup opportunity (reclaim GB; one source + redirectors).
- Mitigation already applied for the 16GB box: MaxTextureSize=1024 on the heavy packs+MetaHumans (reversible).
- For SHIP: keep 8K only on hero assets; 4K→2K on background; the 2,557 4K textures are the next optimization tier.

## ANIMATIONS — 2,079 AnimSequence (+540 PoseAsset, 67 Montage, 81 AnimBP)
- Registry "Skeleton" tag empty on only **1** (SWdesigner/Packs). BUT the cook crashed on ~421 `am_SitChairTable_*`
  (AI_Chat/MC_Seated_Pack) with "Skeleton == nullptr": those anims reference a skeleton PATH that is MISSING
  (migration lost the skeleton asset), not an empty tag. → restore/repoint the referenced UE4 Mannequin skeleton. (#29)
- Rich anim tech: ControlRig (46), IKRig (33) + IKRetargeter (27), 540 PoseAssets — MetaHuman/retarget pipeline.

## MESHES — 10,329 StaticMesh + 364 SkeletalMesh
- Nanite usage not enumerated here (needs per-mesh load); `r.Nanite=True` project-wide. 120 FoliageType ISM
  (the BlackAlder/forest foliage — heavy). MERGED meshes present (SM_MERGED_* — anti-pattern, defeats culling).

## TECHNOLOGIES / PLUGINS in use (from .uproject + asset classes)
- **Rendering:** Nanite, Lumen (SW-RT now, HW-RT off for 16GB), Virtual Shadow Maps, Virtual Textures,
  NVIDIA **DLSS + Streamline (DLSS-G/Reflex/DeepDVC) + NIS** (enabled).
- **Characters:** MetaHumans (many), Groom/HairStrands (38 grooms), ControlRig + IKRig/Retargeter, RigLogic,
  LiveLink + AppleARKitFaceSupport (facial), CharacterCustomizer.
- **AI/companion:** ConvAI, VaRest, GenAIForUnreal, AI_Chat anim packs (dialog/seated/walking).
- **FX/audio:** Niagara (33 systems) + 64 legacy ParticleSystem (→ migrate to Niagara), ElectraPlayer, MetaSound.
- **Sky/world:** UltraDynamicSky (volumetric clouds/weather), Landscape, WorldSpawner (NPC spawning), Water.
- **Net/replication:** ReplicationGraph, SmoothSync, WairldNet (custom), + custom WairldServer (GNS-ready).
- **Tooling:** ModelContextProtocol (MCP), AllToolsets, our wairld-studio-tools skill.

## TOP ISSUES → optimization backlog (none destructive; all reversible)
1. **MetaHuman 8K texture duplication** (MetaHumans/ vs CarsShop/MetaHumans/) — dedup → reclaim GB + VRAM.
2. **421 MC_Seated anims missing skeleton** — restore/repoint (blocks cook). #29.
3. **2,557 4K textures** — selective 4K→2K for background assets (ship optimization).
4. **64 legacy ParticleSystems** — migrate to Niagara (modern, perf).
5. **Merged meshes (SM_MERGED_*)** — un-merge so Nanite culls per-cluster.
6. **66 GB vendor packs** — reference-audit → delete unreferenced (SWdesigner has unrelated packs: Bowling/Casino/Racing/etc.).
7. **MapForOleg editor-load crash** — single anomalous GPU alloc (#28; needs GPU profiler; doesn't block cook).
8. **World Partition** for the 552MB monolith (needs 24GB GPU for conversion).

Full live audit (Map Check, draw calls, lightmaps, PIE profiling) needs the editor up via MCP per the short-session workflow.
