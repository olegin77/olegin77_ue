# AUDIT 3 (TODO §6.2): Nanite x Masked materials — masked on Nanite ~2x opaque cost.
# Finds Nanite-enabled static meshes whose hard-dep materials are Masked; checks OpacityMaskClipValue >= 0.333.
import unreal

ar = unreal.AssetRegistryHelpers.get_asset_registry()
sms = ar.get_assets_by_class(unreal.TopLevelAssetPath("/Script/Engine", "StaticMesh"), search_sub_classes=False)

nanite_pkgs = []
for ad in sms:
    tag = ad.get_tag_value("NaniteEnabled")
    if tag and str(tag).lower() in ("true", "1"):
        nanite_pkgs.append(str(ad.package_name))

opts = unreal.AssetRegistryDependencyOptions(
    include_soft_package_references=False, include_hard_package_references=True,
    include_searchable_names=False, include_soft_management_references=False,
    include_hard_management_references=False)

mat_to_meshes = {}
for p in nanite_pkgs:
    deps = ar.get_dependencies(p, opts)
    if not deps:
        continue
    for d in deps:
        ds = str(d)
        if ds.startswith("/Script") or ds.startswith("/Memory"):
            continue
        for ad in ar.get_assets_by_package_name(d):
            cls = str(ad.asset_class_path.asset_name)
            if cls in ("Material", "MaterialInstanceConstant"):
                mat_to_meshes.setdefault(ds, []).append(p)

unreal.log("AUDIT3: %d nanite meshes, %d candidate materials" % (len(nanite_pkgs), len(mat_to_meshes)))

masked = []
errors = 0
count = 0
for mp, meshes in mat_to_meshes.items():
    count += 1
    if count % 50 == 0:
        unreal.SystemLibrary.collect_garbage()
        unreal.log("AUDIT3: %d/%d materials checked" % (count, len(mat_to_meshes)))
    try:
        m = None
        for _ad in ar.get_assets_by_package_name(mp):
            m = _ad.get_asset()
            if m:
                break
        if m is None:
            errors += 1
            continue
        bm = None
        ocv = None
        if isinstance(m, unreal.MaterialInstanceConstant):
            bpo = m.get_editor_property("base_property_overrides")
            if bpo.get_editor_property("override_blend_mode"):
                bm = bpo.get_editor_property("blend_mode")
            else:
                base = m.get_base_material()
                bm = base.get_editor_property("blend_mode") if base else None
            if bpo.get_editor_property("override_opacity_mask_clip_value"):
                ocv = bpo.get_editor_property("opacity_mask_clip_value")
            elif isinstance(base := m.get_base_material(), unreal.Material):
                ocv = base.get_editor_property("opacity_mask_clip_value")
        elif isinstance(m, unreal.Material):
            bm = m.get_editor_property("blend_mode")
            ocv = m.get_editor_property("opacity_mask_clip_value")
        if bm == unreal.BlendMode.BLEND_MASKED:
            masked.append((mp, ocv, len(meshes), meshes[:5]))
    except Exception:
        errors += 1

unreal.SystemLibrary.collect_garbage()

lines = ["Nanite static meshes: %d" % len(nanite_pkgs),
         "Candidate materials (hard deps of nanite meshes): %d" % len(mat_to_meshes),
         "MASKED materials on nanite meshes: %d (load errors: %d)" % (len(masked), errors), ""]
for mp, ocv, n, sample in sorted(masked, key=lambda t: -t[2]):
    flag = ""
    try:
        if ocv is not None and float(ocv) < 0.333:
            flag = "  <-- clip < 0.333"
    except Exception:
        pass
    lines.append("%s  clip=%s  usedBy=%d nanite meshes%s" % (mp, ocv, n, flag))
    for s in sample:
        lines.append("    e.g. %s" % s)

with open(r"D:\Unreal_claude\_bridge\audit3_nanite_masked.txt", "w", encoding="utf-8") as f:
    f.write("\n".join(lines))
unreal.log("AUDIT3 DONE: %d masked-on-nanite materials -> _bridge/audit3_nanite_masked.txt" % len(masked))
