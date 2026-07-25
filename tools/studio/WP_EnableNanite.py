"""
WP_EnableNanite.py
------------------
Headless UE 5.8 Python script: enable Nanite on all static meshes referenced
by MapForOleg actors (World Partition map).

Run command (editor must be open with -nullrhi OR with normal editor + PythonScriptPlugin):
  UnrealEditor.exe LittleWerse.uproject -nullrhi -run=pythonscript -script="D:/Unreal_claude/wairld_5.8/Tools/WP_EnableNanite.py"

Or via Execute Python Script in the editor console:
  py "D:/Unreal_claude/wairld_5.8/Tools/WP_EnableNanite.py"

API used (UE 5.8):
  StaticMeshEditorSubsystem.set_nanite_settings(mesh, nanite_settings_struct, apply_changes=True)
  Source: Engine/Source/Editor/StaticMeshEditor/Public/StaticMeshEditorSubsystem.h:226
  Struct:  Engine/Source/Runtime/Engine/Classes/Engine/EngineTypes.h:3280 (FMeshNaniteSettings)
  Field:   FMeshNaniteSettings::bEnabled  (EngineTypes.h:3286) -> Python: nanite_settings.enabled

Nanite builds on save (PostEditChangeProperty triggers DDC rebuild); no separate build step needed.
"""

import json
import unreal

# ---------------------------------------------------------------------------
# Configuration
# ---------------------------------------------------------------------------
ACTORS_JSON     = "D:/Unreal_claude/logs/MapForOleg_actors.json"
GC_INTERVAL     = 50    # call GC every N meshes to avoid memory pressure
SKIP_ENGINE     = True  # skip /Engine/ built-in meshes (read-only in editor)

# ---------------------------------------------------------------------------
# Step 1: Parse JSON, collect unique /Game/ (and /WorldSpawner/) package paths
# ---------------------------------------------------------------------------

def to_package_path(raw: str) -> str:
    """Strip the .ObjectName suffix to get the package path.
    '/Game/Foo/SM_Bar.SM_Bar' -> '/Game/Foo/SM_Bar'
    """
    if "." in raw:
        return raw.rsplit(".", 1)[0]
    return raw


unreal.log("[Nanite] Loading actor list from: " + ACTORS_JSON)
with open(ACTORS_JSON, "r", encoding="utf-8") as f:
    actors = json.load(f)

unique_pkgs: set = set()
for rec in actors:
    raw = rec.get("static_mesh", "")
    if not raw:
        continue
    pkg = to_package_path(raw)
    # Skip Engine built-ins (read-only; Nanite irrelevant for editor helpers)
    if SKIP_ENGINE and pkg.startswith("/Engine/"):
        continue
    unique_pkgs.add(pkg)

sorted_pkgs = sorted(unique_pkgs)
total = len(sorted_pkgs)
unreal.log(f"[Nanite] Unique mesh package paths to process: {total}")

# ---------------------------------------------------------------------------
# Step 2: Get subsystem handles
# ---------------------------------------------------------------------------
subsystem    = unreal.get_editor_subsystem(unreal.StaticMeshEditorSubsystem)
USE_SUBSYS   = subsystem is not None
unreal.log("[Nanite] StaticMeshEditorSubsystem available: %s (else direct nanite_settings property)" % USE_SUBSYS)
asset_lib    = unreal.EditorAssetLibrary

# ---------------------------------------------------------------------------
# Step 3: Enable Nanite on each mesh
# ---------------------------------------------------------------------------
enabled_count  = 0
skipped_count  = 0
failed_count   = 0

for idx, pkg_path in enumerate(sorted_pkgs, start=1):

    try:
        # Load the asset (returns UObject; cast to StaticMesh)
        mesh = unreal.EditorAssetLibrary.load_asset(pkg_path)
        if mesh is None:
            unreal.log_warning(f"[Nanite] [{idx}/{total}] LOAD FAILED (None): {pkg_path}")
            failed_count += 1
            continue

        if not isinstance(mesh, unreal.StaticMesh):
            unreal.log_warning(f"[Nanite] [{idx}/{total}] Not a StaticMesh ({type(mesh).__name__}): {pkg_path}")
            skipped_count += 1
            continue

        # Read current settings
        # API: StaticMeshEditorSubsystem.get_nanite_settings(mesh) -> MeshNaniteSettings
        # Source: StaticMeshEditorSubsystem.h:217
        if USE_SUBSYS:
            current_settings = subsystem.get_nanite_settings(mesh)
        else:
            current_settings = mesh.get_editor_property("nanite_settings")

        if current_settings.enabled:
            # Already Nanite — skip, don't dirty the asset
            skipped_count += 1
            if idx % 100 == 0:
                unreal.log(f"[Nanite] [{idx}/{total}] already enabled (skip): {pkg_path}")
            continue

        # Mutate the struct: set bEnabled = True
        # FMeshNaniteSettings::bEnabled -> Python property: .enabled
        # Source: EngineTypes.h:3285-3286
        current_settings.enabled = True

        # Write back via subsystem — bApplyChanges=True triggers PostEditChangeProperty
        # which marks the asset dirty and schedules DDC Nanite build on save.
        # API: StaticMeshEditorSubsystem.set_nanite_settings(mesh, settings, apply_changes)
        # Source: StaticMeshEditorSubsystem.h:226
        if USE_SUBSYS:
            subsystem.set_nanite_settings(mesh, current_settings, True)
        else:
            mesh.set_editor_property("nanite_settings", current_settings)

        # Save the asset (triggers the actual DDC Nanite compile)
        saved = unreal.EditorAssetLibrary.save_asset(pkg_path, only_if_is_dirty=True)
        if saved:
            enabled_count += 1
            unreal.log(f"[Nanite] [{idx}/{total}] ENABLED+SAVED: {pkg_path}")
        else:
            # save_asset can return False for read-only source control or
            # externally referenced assets; log but count as enabled (settings written)
            enabled_count += 1
            unreal.log_warning(f"[Nanite] [{idx}/{total}] ENABLED (save returned False — check SCC): {pkg_path}")

    except Exception as exc:
        unreal.log_error(f"[Nanite] [{idx}/{total}] ERROR on {pkg_path}: {exc}")
        failed_count += 1

    # Garbage-collect every GC_INTERVAL meshes to keep VRAM/RAM stable
    if idx % GC_INTERVAL == 0:
        unreal.EditorAssetLibrary.save_directory("/Game/", only_if_is_dirty=True)
        unreal.SystemLibrary.collect_garbage()
        unreal.log(f"[Nanite] GC @ {idx}/{total} — enabled so far: {enabled_count}")

# ---------------------------------------------------------------------------
# Step 4: Final summary
# ---------------------------------------------------------------------------
unreal.log("=" * 60)
unreal.log(f"[Nanite] DONE. enabled on {enabled_count} / {total} meshes")
unreal.log(f"[Nanite]   already-enabled (skipped) : {skipped_count}")
unreal.log(f"[Nanite]   failed / not StaticMesh   : {failed_count}")
unreal.log("=" * 60)
