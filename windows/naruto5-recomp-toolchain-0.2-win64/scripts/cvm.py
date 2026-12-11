#!/usr/bin/env python3
"""List and extract the gzip-compressed files inside a CyberConnect2 CVM/ROFS.

The game stores its scripts and UI assets in DATA/DATA.CVM.  Each file is a
gzip stream whose header carries the original name (for example home.tmp); the
decompressed bytes start with a CCSF magic (CCSFhome).  This tool is for
inspection and for preparing a modded asset folder; it does not rebuild the CVM.

  cvm.py list DATA.CVM
  cvm.py extract DATA.CVM out/ [home continue mapsel1 ...]
"""
import argparse
import os
import re
import signal
import zlib
from pathlib import Path

if hasattr(signal, "SIGPIPE"):
    signal.signal(signal.SIGPIPE, signal.SIG_DFL)

MAGIC = b"\x1f\x8b\x08"
CHUNK = 1 << 20


def header_name(data, off):
    if data[off:off + 3] != MAGIC:
        return None
    flags = data[off + 3]
    p = off + 10
    try:
        if flags & 4:
            xlen = data[p] | (data[p + 1] << 8)
            p += 2 + xlen
        if flags & 8:
            end = data.index(0, p)
            return data[p:end].decode("latin1")
    except (IndexError, ValueError):
        return None
    return ""


def streams(data):
    pos = 0
    while True:
        pos = data.find(MAGIC, pos)
        if pos < 0:
            return
        name = header_name(data, pos)
        if name is not None:
            yield pos, name
        pos += 3


def decompress_at(data, off, out_path):
    dec = zlib.decompressobj(16 + zlib.MAX_WBITS)
    pos = off
    size = 0
    with open(out_path, "wb") as out:
        while pos < len(data) and not dec.eof:
            chunk = data[pos:pos + CHUNK]
            block = dec.decompress(chunk)
            if block:
                out.write(block)
                size += len(block)
            consumed = len(chunk) - len(dec.unused_data)
            pos += consumed
            if consumed <= 0:
                break
    return size


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("command", choices=["list", "extract"])
    parser.add_argument("cvm")
    parser.add_argument("destination", nargs="?")
    parser.add_argument("names", nargs="*", help="stems or names to extract (default: all)")
    parser.add_argument("--tmp", action="store_true", help="keep the .tmp name instead of .ccs")
    args = parser.parse_args()

    data = Path(args.cvm).read_bytes()
    entries = list(streams(data))
    if args.command == "list":
        for off, name in entries:
            print("%08x  %s" % (off, name))
        print("%d streams" % len(entries))
        return 0

    if not args.destination:
        parser.error("extract needs a destination folder")
    wanted = {n.lower().removesuffix(".ccs").removesuffix(".tmp") for n in args.names}
    os.makedirs(args.destination, exist_ok=True)
    count = 0
    for off, name in entries:
        stem = name.lower().removesuffix(".tmp")
        if wanted and stem not in wanted:
            continue
        out_name = name if args.tmp else (name[:-4] + ".ccs" if name.endswith(".tmp") else name)
        out_name = os.path.basename(out_name)
        if not out_name or not re.fullmatch(r"[A-Za-z0-9_.-]+", out_name):
            continue
        out_path = os.path.join(args.destination, out_name)
        if os.path.exists(out_path):
            continue
        size = decompress_at(data, off, out_path)
        print("%-24s %8d bytes -> %s" % (name, size, out_path))
        count += 1
    print("%d file(s) extracted to %s" % (count, args.destination))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
