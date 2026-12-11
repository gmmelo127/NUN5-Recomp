#!/usr/bin/env python3
"""Build asset/symbol manifests from extracted .ccs scripts.

  python3 scripts/manifest_assets.py scripts/ manifests/
"""
import argparse
import re
from collections import Counter
from pathlib import Path

ASSET = re.compile(rb'\\[A-Za-z0-9_@$%\-\.\\/]+\.(?:max|bmp|tm2|gim|ccs|bin|dat|anm|tex|img|dds|png|pss|irx|img)', re.I)
SYMBOL = re.compile(rb'(?:TEX|ANM|OBJ|CMP|MDL|MAT|CLT|CAM|HIT|PAC|SE|BGM|MSG)_[A-Za-z0-9_]+')


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("scripts")
    ap.add_argument("output")
    args = ap.parse_args()
    out = Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    assets = set()
    symbols = set()
    per = {}
    ext = Counter()
    for path in sorted(Path(args.scripts).glob("*.ccs")):
        blob = path.read_bytes()
        a = sorted({m.group(0).decode("latin1") for m in ASSET.finditer(blob)})
        s = sorted({m.group(0).decode("latin1") for m in SYMBOL.finditer(blob)})
        per[path.name] = (a, s)
        assets.update(a)
        symbols.update(s)
        for item in a:
            ext[item.rsplit(".", 1)[-1].lower()] += 1
    (out / "all-assets.txt").write_text("\n".join(sorted(assets)) + "\n")
    (out / "all-symbols.txt").write_text("\n".join(sorted(symbols)) + "\n")
    (out / "extensions.txt").write_text("\n".join("%s %d" % kv for kv in ext.most_common()) + "\n")
    by = out / "by-script"
    by.mkdir(exist_ok=True)
    for name, (a, s) in per.items():
        (by / (name + ".txt")).write_text(
            "# assets\n" + "\n".join(a) + "\n\n# symbols\n" + "\n".join(s) + "\n"
        )
    print("%d scripts, %d unique assets, %d symbols" % (len(per), len(assets), len(symbols)))
    print(ext.most_common())


if __name__ == "__main__":
    main()
