#!/usr/bin/env python3
"""Extract the Master Mode pause/Start menu scripts and their asset manifest.

The pause menu is drawn by the CCS scripts in DATA/DATA.CVM:

  advgauge  main Start/pause radial menu (map, status, item, diary...)
  advmap    map screen
  advstatus status screen
  advitem   item screen
  continue  continue/load screen
  maptip    map tips
  home      Master Mode home/hub

The actual models/textures are referenced by path inside the scripts
(\\adv\\tex\\advgauge.bmp, \\adv\\max\\advstart.max, ...).  This tool extracts
the scripts and writes the path/symbol manifests; run the texture dump command
printed at the end to capture the UI atlases from the game's VRAM.

  python3 scripts/extract_pause.py DATA/DATA.CVM out/pause
  python3 scripts/extract_pause.py DATA/DATA.CVM out/all --all-scripts
"""
import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import cvm  # noqa: E402

PAUSE = ["advgauge", "advmap", "advstatus", "advitem", "continue", "maptip", "home"]
ASSET_RE = re.compile(rb'\\[A-Za-z0-9_@$%\-\.\\/]+\.(?:max|bmp|tm2|gim|ccs|bin|dat|anm|tex|img|dds|png)', re.I)
SYMBOL_RE = re.compile(rb'(?:TEX|ANM|SE|BGM|MSG)_[A-Za-z0-9_]+')


def stem(name):
    base = name.rsplit(".", 1)[0]
    for suffix in ("_f", "_g", "_i", "_s"):
        if base.endswith(suffix):
            return base[:-2], suffix
    return base, ""


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("cvm")
    ap.add_argument("output")
    ap.add_argument("--all-scripts", action="store_true", help="extract all CCS scripts, not only the pause set")
    args = ap.parse_args()

    data = Path(args.cvm).read_bytes()
    streams = list(cvm.streams(data))
    out = Path(args.output)
    scripts = out / "scripts"
    manifests = out / "manifests"
    scripts.mkdir(parents=True, exist_ok=True)
    manifests.mkdir(parents=True, exist_ok=True)

    wanted = set()
    for name in args.all_scripts and [n for _, n in streams] or [n for _, n in streams]:
        base, _ = stem(name)
        if args.all_scripts or base in PAUSE:
            wanted.add(name)

    all_assets = set()
    all_symbols = set()
    count = 0
    for off, name in streams:
        if name not in wanted:
            continue
        base, loc = stem(name)
        out_name = base + (loc or "") + ".ccs"
        target = scripts / out_name
        size = cvm.decompress_at(data, off, target)
        blob = target.read_bytes()
        assets = sorted({m.group(0).decode("latin1") for m in ASSET_RE.finditer(blob)})
        symbols = sorted({m.group(0).decode("latin1") for m in SYMBOL_RE.finditer(blob)})
        (manifests / (out_name + ".txt")).write_text(
            "# assets\n" + "\n".join(assets) + "\n\n# symbols\n" + "\n".join(symbols) + "\n"
        )
        all_assets.update(assets)
        all_symbols.update(symbols)
        print("%-22s %8d bytes  %3d assets  %3d symbols" % (name, size, len(assets), len(symbols)))
        count += 1

    (manifests / "all-assets.txt").write_text("\n".join(sorted(all_assets)) + "\n")
    (manifests / "all-symbols.txt").write_text("\n".join(sorted(all_symbols)) + "\n")
    (out / "README.txt").write_text(
        "Pause menu extraction\n"
        "=====================\n"
        "scripts/   CCS scripts (advgauge is the main Start/pause radial menu)\n"
        "manifests/ asset paths and TEX_/ANM_ symbols referenced by each script\n\n"
        "To capture the UI atlases from the game's VRAM, load a state with the pause open and run:\n"
        "  PS2_SETTINGS=... PS2_GS=off PS2_DUMP_TEX_ALL=%s/textures ps2run ELF --disc ISO --load-state pause.ps2 --frames ...\n\n"
        "To capture the composed screen:\n"
        "  PS2_PRESENT_DUMP=%s/reference/pause.ppm PS2_PRESENT_DUMP_FRAME=3410-3418 ps2run ...\n"
        "The game reads DATA.CVM as a whole; replacing a .ccs requires repacking the CVM.\n"
        % (out, out)
    )
    print("%d script(s) -> %s" % (count, out))
    print("assets: %d  symbols: %d" % (len(all_assets), len(all_symbols)))


if __name__ == "__main__":
    main()
