# `project/` — the UE project manifest only

`LittleWerse.uproject` is here **on its own, without the project it describes**. The actual UE project
(Content, Source, Plugins, maps) is hundreds of gigabytes and is not published.

## Why this file matters

It is the authoritative record of **which editor plugins and toolsets are enabled** — the thing that
decides whether Claude can actually drive the editor over MCP on a freshly set-up machine. 45 plugin
entries, of which **19 are toolsets**:

```
ToolsetRegistry   MCPClientToolset   EditorToolset          <- the MCP baseline
AIModuleToolset          AnimationAssistantToolset   AutomationTestToolset
ConfigSettingsToolset    ConversationToolset         DataRegistryToolset
GameplayTagsToolset      GASToolsets                 NiagaraToolsets
PCGToolset               PhysicsToolsets             PluginToolset
SemanticSearchToolset    SlateInspectorToolset       StateTreeToolset
WorldConditionsToolset
```

## ⚠️ Note what is deliberately ABSENT

`AllToolsets` and `GameFeaturesToolset` do **not** appear in this file, and must not be added.

Epic's own plugin documentation lists `AllToolsets` as a requirement. For this project it is a trap:
`AllToolsets` hard-requires `GameFeaturesToolset`, which hard-requires the `GameFeatures` plugin — and a
`.uproject` `"Enabled": false` override does **not** suppress a plugin's own transitive dependency
(verified empirically; the explicit `false` entry was silently ignored). Once `GameFeatures` is active,
its subsystem logs a cook-fatal error unless `DefaultGame.ini`'s `AssetManagerSettings` declares a
`GameFeatureData` `PrimaryAssetTypesToScan` rule.

That combination killed a full `BuildCookRun` roughly 12 minutes in — and an editor-boot fatal check did
not catch it, because the editor starts fine. Enabling the 18 sub-plugins individually, as this file
does, avoids the dependency entirely.

## Using it on a new machine

Don't copy this file over a working `.uproject` — the module and target sections are specific to the
original project. Instead, copy the **toolset entries** from its `Plugins` array into your own
`.uproject`, then restart the editor and run `ModelContextProtocol.RefreshTools` in the console
(re-registers every toolset live, no restart needed after the first).

Encoding note: the file is UTF-8 **with BOM**, so a plain `json.load()` fails on it — read it with
`encoding="utf-8-sig"`.
