# §6.7 prep: inventory of SoundWave assets — package disk size, duration, format tags. Registry-only, no loads.
import unreal
import os

OUT = r"D:\Unreal_claude\_perf_baselines\2026-07-16\audio_inventory.txt"

ar = unreal.AssetRegistryHelpers.get_asset_registry()
ar.search_all_assets(True)

waves = ar.get_assets_by_class(unreal.TopLevelAssetPath("/Script/Engine", "SoundWave"), search_sub_classes=True)

rows = []
total_bytes = 0
for ad in waves:
    pkg = str(ad.package_name)
    if not pkg.startswith("/Game"):
        continue
    fn = None
    try:
        fn = unreal.PackageTools.package_name_to_filename(pkg, ".uasset") if hasattr(unreal, "PackageTools") else None
    except Exception:
        fn = None
    if not fn:
        rel = pkg.replace("/Game/", "")
        fn = os.path.join(r"D:\Unreal_claude\wairld_5.8\Content", rel + ".uasset")
    size = os.path.getsize(fn) if os.path.isfile(fn) else 0
    total_bytes += size
    dur = ad.get_tag_value("Duration")
    ch = ad.get_tag_value("NumChannels")
    sr = ad.get_tag_value("SampleRate")
    rows.append((size, pkg, str(dur), str(ch), str(sr)))

rows.sort(reverse=True)
with open(OUT, "w", encoding="utf-8") as f:
    f.write("SoundWave assets in /Game: %d, total on-disk: %.1f MB\n\n" % (len(rows), total_bytes / 1048576.0))
    f.write("%10s  %-90s %8s %3s %7s\n" % ("KB", "package", "dur(s)", "ch", "rate"))
    for size, pkg, dur, ch, sr in rows[:200]:
        f.write("%10.0f  %-90s %8s %3s %7s\n" % (size / 1024.0, pkg, dur, ch, sr))
    f.write("\n(top 200 shown)\n")

unreal.log("AUDIOINV DONE: %d waves, %.1f MB -> %s" % (len(rows), total_bytes / 1048576.0, OUT))
