# NOTICE — what is excluded from this repository (and why)

This repo contains the **Claude Code game-studio configuration** and the studio's **own** networking source.
The following are intentionally **NOT** included:

## Third-party UE plugins — licensed, not redistributable
The LittleWerse project uses commercial / third-party plugins that may not be redistributed here. Obtain each
from its original source:
- **ConvAI** (AI dialogue) — convai.com / Fab
- **NVIDIA DLSS, Streamline, NIS** — NVIDIA developer site
- **VaRest** (REST/JSON) — Fab
- **GenAIForUnreal**, **SmoothSync**, **KawaiiPhysics**, **RuntimeAudioImporter**,
  **RuntimeMetaHumanLipSync**, **MetaHumanSDK**, **VehicleSystemPlugin**, **EasySkyV2 / UltraDynamicSky**,
  **WorldSpawner**, **CharacterCustomizer**, **MMOKit** — from their respective marketplace / vendor sources.

## Game content — not included
`Content/` (maps, meshes, textures, audio, Blueprints, MetaHumans) is the game's own / marketplace-licensed
asset library and is not published here.

## Secrets — excluded
No API keys, tokens, or passwords are committed. (The live project carries a hardcoded ConvAI API key and a
server password — those live only in the private working copy and were verified absent from this repo.)

## Build artifacts — excluded
`Binaries/`, `Intermediate/`, `Saved/`, `obj/`, `build/`, and all compiled outputs (`*.exe`, `*.dll`, `*.lib`,
`*.pdb`) are ignored via `.gitignore`. Build from source.
