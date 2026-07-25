---
name: 3d-asset-pipeline
description: WAIRLD/LittleWerse AI-to-UE 3D asset pipeline. Use for ANY task that generates, cleans up, rigs, textures, or imports 3D models/characters/props for the UE 5.8 project — text/image→3D (Meshy / Rodin / Hunyuan3D / Tripo), Blender retopo/decimate/LOD/convert, glTF/FBX export, and UE Interchange + Nanite/auto-LOD ingestion. Triggers on: generate 3D, AI mesh, text-to-3D, image-to-3D, retopo, decimate, LOD, auto-rig, auto-animate, retexture, Substance, Blender MCP, Meshy, Rodin, Hunyuan3D, Tripo, Interchange import, Nanite, asset pipeline, hero asset, prop, car, vehicle, autopark, MetaHuman crowd, модель, меш, машина, ассет, риг, текстура. Cross-reference wairld-studio-tools and ue-mcp-driving.
---

# 3D Asset Pipeline (AI → UE 5.8)

The end-to-end path for turning a prompt/image into an engine-ready asset in LittleWerse.
**Pipeline:** prompt/image → mesh gen → retopo/LOD/UV cleanup → PBR texture → rig/anim →
UE Interchange import + Nanite/auto-LOD. Every stage is Claude-drivable via an MCP.

> Read `.agents/ue-project-context.md` first (engine path, modules, content dir). Never touch
> `wairld` (READ-ONLY эталон — now the only remaining historical reference). Asset imports target the ACTIVE
> project `wairld_5.8` only (Stage 4 ingest goes into `wairld_5.8/Content/...`).

## Stage map (which MCP drives each stage)

| Stage | Tool (MCP) | Use it for |
|-------|-----------|------------|
| 1. Mesh gen — heroes/characters | **Hyper3D Rodin** (Gen-2.5, Rodin3D Skills MCP) | Quad topology, proper UVs, PBR, T/A-pose — animation-ready companions & NPCs. |
| 1. Mesh gen — props + rig/anim | **Meshy** (`vendor/meshy-mcp-server`, `@meshy-ai/meshy-mcp-server`) | text/image/multi-image→3D, `meshy_rig`, `meshy_animate`, `meshy_retexture`. Best throughput — ⚠️ the `.mcp.json` entry is `disabled` until a real `MESHY_API_KEY` is supplied. |
| 1. Mesh gen — bulk/zero-cost | **Hunyuan3D-2.1 / PolyGen** (self-host GPU) | High-volume props with no per-asset API cost; PolyGen gives clean quad/tri topo. |
| 1. Mesh gen — fast props | **Tripo v2.5/P1** | Single-image→3D, game-ready topology, PBR ≤2048. |
| 2. Cleanup/LOD/convert | **mcp-blender** (RFingAdam, 218 tools, AGPL-3.0) | Auto-decimate → LOD chain, UV, retopo, export glTF/FBX/OBJ/USD. **Tool-side only — never link/ship AGPL code.** |
| 3. Texturing | **Substance 3D Painter MCP** / Meshy-Rodin retexture | PBR layers/masks/bake + one-click UE export preset. |
| 4. Ingest | **UE Interchange** (built-in 5.8) + **Nanite / auto-LOD** | Final import; script via monolith / native MCP for batch import + Nanite enable. |
| 4. Characters | **UE 5.8 MetaHuman Creator/Animator + MetaHuman Crowd (Mass+Nanite)** | Hero companion fidelity (ConvAI lip-sync) + thousands-on-screen client render. |

## Concrete workflow

1. **Pick the tier.** Hero/rigged character → Rodin. Rig/anim prop fast → Meshy. Bulk filler →
   self-hosted Hunyuan3D. Greybox/previz → TripoSR via mcp-blender.
2. **Generate** through that tool's MCP (e.g. Meshy: `meshy_text_to_3d` → `meshy_text_to_3d_refine`
   → `meshy_rig` → `meshy_animate`). Download the result (GLB/FBX) into a scratch staging dir,
   NOT into a `wairld*` project folder.
3. **Clean up in Blender (mcp-blender):** import → decimate to a LOD chain (LOD0 source-dense for
   Nanite, LOD1-3 decimated for skeletal/foliage) → check/repair UVs → export glTF (preferred) or FBX.
4. **Texture** (if not already PBR): Substance MCP batch-export a UE-ready set, or Meshy/Rodin
   retexture for fast iteration.
5. **Import to UE (Interchange):** drive `monolith` or the native 5.8 MCP to batch-import the glTF/FBX
   into the project Content dir, then **enable Nanite on dense static props** and **auto-LOD** on
   skeletal/foliage. Verify in-editor via `ue-mcp-driving` (open asset, check tris/LODs/material slots).
6. **Validate at scale:** for crowd/metaverse density use MetaHuman Crowd (Mass + Nanite); profile
   with Unreal Insights before committing the asset batch (defends the 20k-in-one-place frame budget).

## Rules

- **Server-authoritative MMO:** assets are client-render; gameplay-relevant collision/stats stay
  server-defined. Keep cosmetic mesh swaps off the server hot path.
- **Do NOT reattempt scripted Blender car-body restyling** — tried and dropped: scripted restyling of an existing
  car body yields blockout-grade junk. Route vehicle visuals to AI mesh-gen (Meshy/Rodin) or a human artist.
- **License hygiene:** mcp-blender is AGPL-3.0 → external tool station only, never compiled into or
  shipped with LittleWerse. Meshy MCP is MIT; Meshy/Rodin/Tripo APIs are paid — reserve for hero/rigged
  assets, self-host Hunyuan3D for volume.
- **Nanite first** for dense AI-gen static meshes; auto-LOD for skeletal/foliage. Most AI meshes are
  over-dense — never import raw without a LOD/Nanite decision.
- **Confirm 5.8** before trusting any new gen plugin in-engine (golden rule: no unported plugins).

## See also
- `ue-mcp-driving` — how to drive the live UE 5.8 editor (Interchange import, Nanite enable, verify).
- `wairld-studio-tools` — orchestration pattern, launch rules, project-folder layout.
- `ue-materials-rendering`, `ue-mass-entity`, `ue-animation-system` — downstream UE work.
