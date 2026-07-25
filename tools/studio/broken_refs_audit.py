# Studio perf/validation gate script (see wairld_5.8/Tools/perf_gate.ps1 §6.9). Read-only:
# scans the AssetRegistry for broken /Game references + (informational, non-blocking) naming-
# convention drift against Allar's ue5-style-guide prefixes. Never deletes/modifies anything.
import unreal
from collections import defaultdict

OUT = r"D:\Unreal_claude\_bridge\broken_refs_latest.txt"

# Allar ue5-style-guide prefixes (_studio_upgrade/RESEARCH_UE_OPT.md item 10) - only the
# unambiguous, high-confidence subset. Informational only: this project predates the convention
# and a full retrofit is out of scope (per that research item's own recommendation - enforce
# going forward, don't mass-rename existing content).
NAMING_PREFIXES = {
    "Blueprint": "BP_",
    "WidgetBlueprint": "WBP_",
    "StaticMesh": "SM_",
    "SkeletalMesh": "SK_",
    "Material": "M_",
    "MaterialInstanceConstant": "MI_",
    "MaterialFunction": "MF_",
    "Texture2D": "T_",
    "DataTable": "DT_",
    "NiagaraSystem": "NS_",
}

ar = unreal.AssetRegistryHelpers.get_asset_registry()
ar.search_all_assets(True)

all_assets = ar.get_all_assets(include_only_on_disk_assets=True)
known = set()
game_pkgs = set()
for a in all_assets:
    p = str(a.package_name)
    known.add(p)
    if p.startswith("/Game"):
        game_pkgs.add(p)

unreal.log("BRA: known packages=%d, /Game packages=%d" % (len(known), len(game_pkgs)))

opts = unreal.AssetRegistryDependencyOptions(
    include_soft_package_references=True,
    include_hard_package_references=True,
    include_searchable_names=False,
    include_soft_management_references=False,
    include_hard_management_references=False,
)

missing_refs = defaultdict(list)   # missing_pkg -> [referencers]
nongame_missing = defaultdict(int) # non-/Game missing (plugin mounts etc) -> count
pairs_game = 0
done = 0

for pkg in game_pkgs:
    deps = ar.get_dependencies(pkg, opts)
    if deps:
        for d in deps:
            ds = str(d)
            if ds.startswith("/Script") or ds.startswith("/Memory") or ds.startswith("/Temp"):
                continue
            if ds in known:
                continue
            if ds.startswith("/Game"):
                missing_refs[ds].append(pkg)
                pairs_game += 1
            else:
                nongame_missing[ds] += 1
    done += 1
    if done % 10000 == 0:
        unreal.log("BRA: scanned %d/%d" % (done, len(game_pkgs)))

# Naming-convention drift (informational only, not counted in the pass/fail gate). Checks the
# asset's own short name against its class's expected Allar prefix; case-sensitive, prefix-only.
naming_violations = defaultdict(list)
for a in all_assets:
    p = str(a.package_name)
    if not p.startswith("/Game"):
        continue
    cls = str(a.asset_class_path.asset_name)
    prefix = NAMING_PREFIXES.get(cls)
    if not prefix:
        continue
    short_name = str(a.asset_name)
    if not short_name.startswith(prefix):
        naming_violations[cls].append(p)

with open(OUT, "w", encoding="utf-8") as f:
    f.write("SCAN DATE: 2026-07-16\n")
    f.write("KNOWN_PACKAGES=%d\nGAME_PACKAGES=%d\n" % (len(known), len(game_pkgs)))
    f.write("MISSING_GAME_PACKAGES=%d\nBROKEN_REF_PAIRS_GAME=%d\n" % (len(missing_refs), pairs_game))
    f.write("NONGAME_MISSING_PACKAGES=%d (informational: plugin/engine mounts, may be runtime-mounted false negatives)\n\n" % len(nongame_missing))
    f.write("=== MISSING /Game PACKAGES (by referencer count) ===\n")
    for m, refs in sorted(missing_refs.items(), key=lambda kv: -len(kv[1])):
        f.write("%5d  %s\n" % (len(refs), m))
    f.write("\n=== REFERENCERS PER MISSING (first 20 each) ===\n")
    for m, refs in sorted(missing_refs.items(), key=lambda kv: -len(kv[1])):
        f.write("\n%s (%d refs):\n" % (m, len(refs)))
        for r in refs[:20]:
            f.write("    %s\n" % r)
        if len(refs) > 20:
            f.write("    ... +%d more\n" % (len(refs) - 20))
    f.write("\n=== NON-/GAME MISSING (informational) ===\n")
    for m, c in sorted(nongame_missing.items(), key=lambda kv: -kv[1]):
        f.write("%5d  %s\n" % (c, m))
    f.write("\n=== NAMING-CONVENTION DRIFT vs Allar ue5-style-guide (informational, NOT gated) ===\n")
    total_violations = sum(len(v) for v in naming_violations.values())
    f.write("total non-conforming (of %d classes checked): %d\n" % (len(NAMING_PREFIXES), total_violations))
    for cls, prefix in NAMING_PREFIXES.items():
        v = naming_violations.get(cls, [])
        f.write("  %-24s expected '%s' prefix: %d violation(s)\n" % (cls, prefix, len(v)))
    f.write("(first 15 per class)\n")
    for cls, paths in sorted(naming_violations.items(), key=lambda kv: -len(kv[1])):
        f.write("\n%s (%d):\n" % (cls, len(paths)))
        for p in paths[:15]:
            f.write("    %s\n" % p)
        if len(paths) > 15:
            f.write("    ... +%d more\n" % (len(paths) - 15))

unreal.log("BRA: DONE missing_game=%d pairs=%d nongame=%d naming_violations=%d -> %s" %
           (len(missing_refs), pairs_game, len(nongame_missing), total_violations, OUT))
