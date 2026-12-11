#!/usr/bin/env python3
"""Convert a CCS script (CCSF) to a compilable C/C++ data representation.

The .ccs is compiled game data, not C source.  The file has:
  0x00  magic/version (0xCCCC0001, 13)
  0x08  "CCSF" + 4-char name
  0x44  asset count, table at 0x6C, 0x20-byte records (2 flag bytes + path)
  0x30  symbol count, table after the asset table, 0x20-byte records
        (name + 16-bit symbol id at +0x1E)
  then  raw bytecode/data.

This tool emits:
  <name>.ccs.h   asset/symbol tables and code array declarations
  <name>.ccs.cpp definitions + a small dump() function
  <name>.ccs.txt annotated listing (header, assets, symbols, code hex)

It preserves the original bytes exactly, so a rebuild can reproduce the script.
"""
import argparse
import struct
from pathlib import Path

REC = 0x20


def cstr(blob, start, limit):
    end = blob.find(b"\x00", start, limit)
    if end < 0:
        end = limit
    return blob[start:end].decode("latin1", "replace")


def parse(path):
    blob = path.read_bytes()
    if len(blob) < 0x100:
        raise SystemExit("%s: too short" % path)
    magic, version = struct.unpack_from("<II", blob, 0)
    name = blob[0x0C:0x10].decode("latin1", "replace")
    nassets = struct.unpack_from("<I", blob, 0x44)[0]
    nsyms = struct.unpack_from("<I", blob, 0x30)[0]
    assets = []
    p = 0x6C
    for _ in range(nassets):
        if p + REC > len(blob):
            break
        flags = struct.unpack_from("<H", blob, p)[0]
        text = cstr(blob, p + 2, p + REC)
        assets.append((flags, text))
        p += REC
    symbols = []
    # The table has nsyms 0x20-byte records; some tail records are padding or
    # binary, so only identifiers are exposed, but the code starts at the exact
    # end of the table (not at the last valid name).
    for _ in range(nsyms):
        if p + REC > len(blob):
            break
        text = cstr(blob, p, p + REC)
        if text and all(32 <= ord(ch) < 127 for ch in text):
            prefixes = ("OBJ_", "CMP_", "MDL_", "MAT_", "TEX_", "CLT_", "ANM_",
                        "CAM_", "SE_", "BGM_", "MSG_", "HIT_", "PAC_")
            if text.startswith(prefixes):
                sid = struct.unpack_from("<H", blob, p + REC - 2)[0]
                symbols.append((sid, text))
        p += REC
    code_off = p
    code = blob[code_off:]
    return magic, version, name, assets, symbols, code, code_off


def cpp_quote(s):
    out = []
    for ch in s:
        if ch in '\\"':
            out.append("\\" + ch)
        elif 32 <= ord(ch) < 127:
            out.append(ch)
        else:
            out.append("\\x%02X" % ord(ch))
    return '"' + "".join(out) + '"'


def emit(path, outdir):
    magic, version, name, assets, symbols, code, code_off = parse(path)
    stem = path.stem
    base = outdir / stem
    outdir.mkdir(parents=True, exist_ok=True)

    with open(base.with_suffix(".ccs.h"), "w") as f:
        f.write("#pragma once\n#include <cstdint>\n\n")
        f.write("namespace ccs_%s {\n" % stem)
        f.write("inline constexpr std::uint32_t kMagic = 0x%08Xu;\n" % magic)
        f.write("inline constexpr std::uint32_t kVersion = %u;\n" % version)
        f.write("inline constexpr const char *kName = %s;\n" % cpp_quote(name))
        f.write("inline constexpr std::uint32_t kCodeOffset = 0x%Xu;\n\n" % code_off)
        f.write("struct Asset { std::uint16_t flags; const char *path; };\n")
        f.write("inline constexpr Asset kAssets[] = {\n")
        for flags, text in assets:
            f.write("    {0x%04X, %s},\n" % (flags, cpp_quote(text)))
        f.write("};\n\n")
        f.write("struct Symbol { std::uint16_t id; const char *name; };\n")
        f.write("inline constexpr Symbol kSymbols[] = {\n")
        for sid, text in symbols:
            f.write("    {0x%04X, %s},\n" % (sid, cpp_quote(text)))
        f.write("};\n\n")
        f.write("extern const std::uint8_t kCode[];\n")
        f.write("extern const std::uint32_t kCodeSize;\n")
        f.write("void dump();\n")
        f.write("} // namespace ccs_%s\n" % stem)

    with open(base.with_suffix(".ccs.cpp"), "w") as f:
        f.write('#include "%s.ccs.h"\n#include <cstdio>\n\n' % stem)
        f.write("namespace ccs_%s {\n" % stem)
        f.write("const std::uint8_t kCode[] = {\n")
        for i in range(0, len(code), 16):
            f.write("    " + ",".join("0x%02X" % b for b in code[i:i + 16]) + ",\n")
        f.write("};\n")
        f.write("const std::uint32_t kCodeSize = %uu;\n\n" % len(code))
        f.write("void dump() {\n")
        f.write('    std::printf("CCSF%s v%u: %zu assets, %zu symbols, %u code bytes\\n",\n'
                '                kName, kVersion, sizeof(kAssets) / sizeof(kAssets[0]),\n'
                '                sizeof(kSymbols) / sizeof(kSymbols[0]), kCodeSize);\n')
        f.write("    for (const auto &a : kAssets) std::printf(\"  asset %04X %s\\n\", a.flags, a.path);\n")
        f.write("    for (const auto &s : kSymbols) std::printf(\"  sym   %04X %s\\n\", s.id, s.name);\n")
        f.write("}\n} // namespace ccs_%s\n" % stem)

    with open(base.with_suffix(".ccs.txt"), "w") as f:
        f.write("CCSF %s  magic 0x%08X version %u  code offset 0x%X  code %u bytes\n\n" %
                (name, magic, version, code_off, len(code)))
        f.write("[assets: %d]\n" % len(assets))
        for i, (flags, text) in enumerate(assets):
            f.write("  %3d  %04X  %s\n" % (i, flags, text))
        f.write("\n[symbols: %d]\n" % len(symbols))
        for sid, text in symbols:
            f.write("  %04X  %s\n" % (sid, text))
        f.write("\n[code: %d bytes at 0x%X]\n" % (len(code), code_off))
        for i in range(0, len(code), 16):
            chunk = code[i:i + 16]
            asc = "".join(chr(b) if 32 <= b < 127 else "." for b in chunk)
            f.write("%08X  %-47s  %s\n" % (code_off + i, " ".join("%02X" % b for b in chunk), asc))
    print("%-18s %6d assets %6d symbols %8d code -> %s.ccs.{h,cpp,txt}" %
          (path.name, len(assets), len(symbols), len(code), base))


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("input", help=".ccs file or a folder with .ccs files")
    ap.add_argument("output")
    args = ap.parse_args()
    src = Path(args.input)
    out = Path(args.output)
    files = sorted(src.glob("*.ccs")) if src.is_dir() else [src]
    for path in files:
        emit(path, out)


if __name__ == "__main__":
    main()
