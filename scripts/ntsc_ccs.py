#!/usr/bin/env python3
"""Build the NTSC (30 fps) CCS animation overlay from the user's own ISOs.

Takes the PAL and Japanese ISO images, extracts DATA/DATA.CVM in place (without
copying the full ISOs), replaces only the animation CCS streams that contain
CCCC0601 frame blocks with the Japanese versions, and writes a small overlay
tree:

    <out>/DATA/DATA.CVM
    <out>/DATA/NTSC_CCS.FLAG

The original PAL CVM/localization/textures/menus and the PAL ISO are never
modified. The overlay is consumed by --disc-overlay / the Android runtime.
"""
import argparse
import hashlib
import os
import stat
import struct
import sys
import time
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import disc as iso_disc  # noqa: E402

SECTOR = 2048
CVM_ISO_START_OFFSET = 0x1800  # CVMH (0x800) + ZONE header+info (0x800) + data1 (0x800)
MARKER = b"\x01\x06\xcc\xcc"   # CCCC0601 little-endian block marker
PAL_PASSWORD = "cc2fuku"


def _primes(n=1024):
    out = []
    x = 16411
    while len(out) < n:
        ok = True
        d = 2
        while d * d <= x:
            if x % d == 0:
                ok = False
                break
            d += 1
        if ok:
            out.append(x)
        x += 1
    return out


PRIMES = _primes(1024)


def _calc_one(buf, start):
    val = start
    for by in buf:
        i = 128 + (by if by < 128 else by - 256)
        val = PRIMES[(PRIMES[i] * val) & 0x3FF]
    return val


def _calc_hash(seed):
    b = struct.pack(">I", (0x100001 * seed) & 0xFFFFFFFF)
    v2 = _calc_one(b, 21503)
    v3 = _calc_one(b, 24001)
    idx = _calc_one(b, 18973) % 9
    return idx, struct.pack(">HH", v2, v3)


_SCRAMBLES = [
    "^03 .0 37 .4 .1 26 .2 15",
    "^12 .7 .5 23 00 .6 .4 31",
    "^.1 27 .6 12 35 .3 00 .4",
    "+23 .6 .0 .2 04 11 .7 35",
    "+.7 30 02 16 .4 .3 .5 21",
    "+.2 23 .6 07 .0 11 .4 35",
    "+03 .7^12 .6 .1 25 .0+34",
    " .7^34 .3+21 .0 .2 15^06",
    " .3^10 .6+04^32 .7 .1+25",
]


def _local_key(key, h, idx):
    sc = _SCRAMBLES[idx]
    out = bytearray(8)
    p = 0
    typ = "^"
    for i in range(8):
        while sc[p] == " ":
            p += 1
        if sc[p] in "^+":
            typ = sc[p]
            p += 1
        o1, o2 = sc[p], sc[p + 1]
        p += 2
        v = key[ord(o2) - 48]
        if o1 != ".":
            hb = h[ord(o1) - 48]
            v = (v ^ hb) if typ == "^" else (v + hb) & 0xFF
        out[i] = v
    return bytes(out)


def calc_key(password):
    bs = password.encode()

    def calc_vals(buf):
        return _calc_one(buf, 18973), _calc_one(buf, 21503), _calc_one(buf, 24001)

    s = 0
    for k in range(len(bs)):
        s = (bs[k] * (bs[k] + s)) & 0xFFFFFFFF
        for i in range(k + 1, len(bs)):
            s = (s + bs[i]) & 0xFFFFFFFF
    tmp = struct.pack(">I", (0x100001 * s) & 0xFFFFFFFF)
    key = bytearray(8)
    for j in range(4):
        key[j * 2] = tmp[j]
        key[j * 2 + 1] = tmp[3 - j]
    for c in range(4):
        v1, _, _ = calc_vals(bytes(key[c * 2:c * 2 + 2]))
        key[c * 2:c * 2 + 2] = struct.pack(">H", v1)
    return bytes(key)


def crypt_sectors(data, start_sec, nsecs, key, secsize=SECTOR):
    """XOR stream cipher used by CRI ROFS; symmetric (decrypt == encrypt)."""
    buf = bytearray(data)
    key_len = len(key)
    for isec in range(start_sec, start_sec + nsecs):
        seed = key[5]
        base = (isec - start_sec) * secsize
        for off in range(0, secsize, key_len):
            idx, h = _calc_hash((isec * seed) & 0xFFFFFFFF)
            lk = _local_key(key, h, idx)
            seed = (idx + off) & 0xFFFFFFFF
            for i in range(key_len):
                buf[base + off + i] ^= lk[i]
                seed = (seed * lk[i]) & 0xFFFFFFFF
    return bytes(buf)


class Source:
    """Random-access view of DATA/DATA.CVM inside an ISO or extracted folder."""
    def __init__(self, path, label):
        self.label = label
        self.image = iso_disc.load(path)
        entry = self.image.find("DATA/DATA.CVM")
        if entry is None:
            raise RuntimeError(f"DATA/DATA.CVM not found in {label}: {path}")
        self.entry_path, layer, self.sector, self.size = entry
        self.layer_base = getattr(layer, "base", 0)
        if isinstance(self.image, iso_disc.FolderImage):
            self.file = open(entry[2], "rb")
            self.base = 0
        else:
            self.file = open(path, "rb")
            self.base = self.sector * SECTOR
        if self.size < 0x2000:
            raise RuntimeError(f"DATA/DATA.CVM too small in {label}")
        self.key = calc_key(PAL_PASSWORD)
        self.header = self.read(0, CVM_ISO_START_OFFSET)

    def read(self, off, n):
        self.file.seek(self.base + off)
        return self.file.read(n)

    def close(self):
        try:
            self.file.close()
        except Exception:
            pass
        try:
            if isinstance(self.image, iso_disc.Image):
                self.image.file.close()
        except Exception:
            pass

    def closeable(self):
        return self

    def seekable(self):
        return True

    def parse_cvm_header(self):
        h = self.header
        if h[:4] != b"CVMH":
            raise RuntimeError("not a CVMH/ROFS file")
        flags = struct.unpack_from(">I", h, 0x30)[0]
        self.encrypted = bool(flags & 0x10)
        self.iso_start_sector = struct.unpack_from(">I", h, 0x88)[0]
        self.iso_off = self.iso_start_sector * SECTOR
        if self.iso_off < CVM_ISO_START_OFFSET or self.iso_off > 0x4000:
            # Some variants keep the zone data at a different sector; the
            # header copy covers up to that point.
            self.header = self.read(0, self.iso_off)
        ze = struct.unpack_from(">Q", h, 0x830)[0]
        self.iso_len = ze
        self.total_sectors = self.iso_len // SECTOR
        return h


class CvmIso:
    """ISO9660 directory view over a CVM (directory sectors encrypted)."""
    def __init__(self, src):
        self.src = src
        self.key = src.key if src.encrypted else None
        self.sector_plain = {}
        self.pvd_plain = None
        self.files = []
        self.files_by_path = {}
        self.end_dir = 0
        self._parse()

    def _read_iso_sec(self, sec, decrypt):
        raw = self.src.read(self.src.iso_off + sec * SECTOR, SECTOR)
        if decrypt and self.key is not None and sec >= 16:
            return crypt_sectors(raw, sec, 1, self.key)
        return raw

    def _parse_dir(self, extent, size, prefix):
        secs = (size + SECTOR - 1) // SECTOR
        for si in range(secs):
            sec = extent + si
            plain = self.sector_plain.get(sec)
            if plain is None:
                plain = bytearray(self._read_iso_sec(sec, True))
                self.sector_plain[sec] = plain
            self.end_dir = max(self.end_dir, sec + 1)
            limit = min(SECTOR, size - si * SECTOR)
            off = 0
            while off < limit:
                ln = plain[off]
                if ln == 0:
                    break
                if ln < 34 or off + ln > SECTOR:
                    break
                rec = plain[off:off + ln]
                ext = struct.unpack_from("<I", rec, 2)[0]
                sz = struct.unpack_from("<I", rec, 10)[0]
                flags = rec[25]
                nlen = rec[32]
                name = rec[33:33 + nlen].decode("latin1")
                if not (nlen == 1 and name in ("\x00", "\x01")):
                    norm = (prefix + "/" + name).replace("\\", "/").upper()
                    if norm.endswith(";1"):
                        norm = norm[:-2]
                    if flags & 2:
                        self._parse_dir(ext, sz, norm)
                    else:
                        info = {"path": norm, "extent": ext, "size": sz,
                                "dir_sec": sec, "dir_off": off}
                        self.files.append(info)
                        self.files_by_path[norm] = info
                off += ln

    def _parse(self):
        pvd = self._read_iso_sec(16, True)
        if pvd[1:6] != b"CD001":
            raise RuntimeError("bad ROFS PVD (wrong password or not encrypted CVM?)")
        self.pvd_plain = bytearray(pvd)
        self.sector_plain[16] = self.pvd_plain
        root = pvd[156:190]
        root_ext = struct.unpack_from("<I", root, 2)[0]
        root_size = struct.unpack_from("<I", root, 10)[0]
        self._parse_dir(root_ext, root_size, "")

    def read_file(self, info, dst, limit=None, chunk=1 << 20):
        """Stream a file to dst (file-like) and return bytes written."""
        left = info["size"] if limit is None else min(info["size"], limit)
        off = self.src.iso_off + info["extent"] * SECTOR
        done = 0
        while left > 0:
            n = min(chunk, left)
            b = self.src.read(off, n)
            if len(b) != n:
                raise IOError("unexpected end of CVM")
            dst.write(b)
            off += n
            left -= n
            done += n
        return done

    def _gzip_chunks(self, info, chunk=1 << 20):
        """Yield decompressed bytes of a CVM file's gzip stream."""
        dec = zlib.decompressobj(16 + zlib.MAX_WBITS)
        off = self.src.iso_off + info["extent"] * SECTOR
        left = info["size"]
        while left > 0 and not dec.eof:
            n = min(chunk, left)
            b = self.src.read(off, n)
            if not b:
                break
            off += len(b)
            left -= len(b)
            try:
                out = dec.decompress(b)
            except zlib.error:
                return
            if out:
                yield out
        if not dec.eof:
            try:
                out = dec.flush()
            except zlib.error:
                out = b""
            if out:
                yield out

    def contains_marker(self, info, marker=MARKER, chunk=1 << 20):
        """Decompress the gzip stream and look for the frame-block marker."""
        tail = b""
        for out in self._gzip_chunks(info, chunk):
            if marker in tail + out:
                return True
            tail = (tail + out)[-(len(marker) - 1):] if len(marker) > 1 else b""
        return False

    def decompressed_digest(self, info, chunk=1 << 20):
        """Return (uncompressed_size, sha256) of the CVM file's gzip stream."""
        digest = hashlib.sha256()
        total = 0
        for out in self._gzip_chunks(info, chunk):
            digest.update(out)
            total += len(out)
        return total, digest.digest()

    def same_compressed(self, other_iso, my_info, other_info, chunk=1 << 20):
        if my_info["size"] != other_info["size"]:
            return False
        aoff = self.src.iso_off + my_info["extent"] * SECTOR
        boff = other_iso.src.iso_off + other_info["extent"] * SECTOR
        left = my_info["size"]
        while left > 0:
            n = min(chunk, left)
            if self.src.read(aoff, n) != other_iso.src.read(boff, n):
                return False
            aoff += n
            boff += n
            left -= n
        return True


def update_dir_record(buf, off, extent, size):
    struct.pack_into("<I", buf, off + 2, extent)
    struct.pack_into(">I", buf, off + 6, extent)
    struct.pack_into("<I", buf, off + 10, size)
    struct.pack_into(">I", buf, off + 14, size)


def build_overlay(pal_path, jp_path, out_dir, log=print, progress=None):
    t0 = time.time()
    pal = Source(pal_path, "PAL ISO")
    jp = Source(jp_path, "Japanese ISO")
    log(f"[ntsc-ccs] PAL DATA.CVM: {pal.size} bytes; JP DATA.CVM: {jp.size} bytes")
    pal.parse_cvm_header()
    jp.parse_cvm_header()
    if pal.iso_start_sector != 3 or jp.iso_start_sector != 3:
        log(f"[ntsc-ccs] note: ISO start sectors PAL={pal.iso_start_sector} JP={jp.iso_start_sector}")
    if not pal.encrypted or not jp.encrypted:
        log("[ntsc-ccs] warning: expected encrypted ROFS directory")
    pal_iso = CvmIso(pal)
    jp_iso = CvmIso(jp)
    log(f"[ntsc-ccs] streams: PAL {len(pal_iso.files)}, JP {len(jp_iso.files)}")

    replacements = {}
    checked = 0
    for jf in jp_iso.files:
        pf = pal_iso.files_by_path.get(jf["path"])
        if pf is None:
            continue
        checked += 1
        if jp_iso.contains_marker(jf):
            same = False
            if jp_iso.same_compressed(pal_iso, jf, pf):
                same = True
            elif pf["size"] == jf["size"]:
                # Different gzip metadata/compression can wrap identical
                # animation payloads (e.g. PPT2290_ST00): skip those too.
                same = (jp_iso.decompressed_digest(jf) == pal_iso.decompressed_digest(pf))
            if not same:
                replacements[pf["path"]] = jf
        if progress and checked % 64 == 0:
            progress(checked, len(jp_iso.files), len(replacements))
    if progress:
        progress(len(jp_iso.files), len(jp_iso.files), len(replacements))
    log(f"[ntsc-ccs] found {len(replacements)} animation streams with CCCC0601 blocks")
    if not replacements:
        raise RuntimeError("no CCS animation streams found in the Japanese ISO")

    out_dir = Path(out_dir)
    data_dir = out_dir / "DATA"
    data_dir.mkdir(parents=True, exist_ok=True)
    tmp_path = data_dir / "DATA.CVM.tmp"
    out_cvm = data_dir / "DATA.CVM"
    final_marker = data_dir / "NTSC_CCS.FLAG"

    # Re-layout the ISO file data sequentially after the directory area. Every
    # directory record is updated; the directory entries themselves and the
    # encryption of the directory sectors are preserved.
    next_sector = max(pal_iso.end_dir, 16)
    plan = []
    for pf in pal_iso.files:
        path = pf["path"]
        repl = replacements.get(path)
        if repl is not None:
            ext, sz, src_iso, src_info = repl["extent"], repl["size"], jp_iso, repl
        else:
            ext, sz, src_iso, src_info = pf["extent"], pf["size"], pal_iso, pf
        new_ext = next_sector
        sectors = (sz + SECTOR - 1) // SECTOR
        update_dir_record(pal_iso.sector_plain[pf["dir_sec"]], pf["dir_off"], new_ext, sz)
        plan.append((src_iso, src_info, new_ext, sz, sectors))
        next_sector += sectors
    total_sectors = next_sector
    log(f"[ntsc-ccs] new ISO: {total_sectors} sectors ({total_sectors * SECTOR} bytes), data start {pal_iso.end_dir}")

    # Update volume space size in the PVD (both-endian fields at offsets 80/84).
    pvd = pal_iso.sector_plain[16]
    struct.pack_into("<I", pvd, 80, total_sectors)
    struct.pack_into(">I", pvd, 84, total_sectors)
    # Update header chunks.
    header = bytearray(pal.header[:pal.iso_off])
    iso_len = total_sectors * SECTOR
    file_size = iso_len + pal.iso_off
    struct.pack_into(">Q", header, 0x1C, file_size)
    # ZONE chunk header length = sizeof(ZoneInfo=0x7f4) + dataloc1(0x800) + iso_len
    struct.pack_into(">Q", header, 0x804, 0x7F4 + 0x800 + iso_len)
    struct.pack_into(">Q", header, 0x830, iso_len)
    # Preserve encrypted-TOC flag and all other header fields.
    try:
        with open(tmp_path, "wb") as out:
            out.write(header)
            # ISO sectors 0..end_dir-1: copy raw, replacing modified metadata
            # sectors with their re-encrypted image.
            for sec in range(pal_iso.end_dir):
                if sec in pal_iso.sector_plain:
                    raw = bytes(pal_iso.sector_plain[sec])
                    if pal.key is not None and sec >= 16:
                        raw = crypt_sectors(raw, sec, 1, pal.key)
                    out.write(raw)
                else:
                    out.write(pal.read(pal.iso_off + sec * SECTOR, SECTOR))
            # File data sectors.
            done_bytes = 0
            total_bytes = sum(p[3] for p in plan)
            for idx, (src_iso, info, ext, sz, sectors) in enumerate(plan):
                # sanity: allocation is sequential in plan order
                if src_iso is pal_iso and info is not None and info.get("replaced", False):
                    pass
                left = sz
                off = src_iso.src.iso_off + info["extent"] * SECTOR
                while left > 0:
                    n = min(1 << 20, left)
                    b = src_iso.src.read(off, n)
                    if len(b) != n:
                        raise IOError("unexpected end of source CVM")
                    out.write(b)
                    off += n
                    left -= n
                    done_bytes += n
                pad = sectors * SECTOR - sz
                if pad:
                    out.write(b"\0" * pad)
                if progress and idx % 128 == 0:
                    progress(idx, len(plan), len(replacements))
            out.flush()
            os.fsync(out.fileno())
        os.replace(tmp_path, out_cvm)
        try:
            Path(final_marker).write_text(
                "NTSC CCS animation overlay generated locally from the user's PAL + Japanese ISOs\n"
                f"replaced_streams={len(replacements)}\n", encoding="utf-8")
        except Exception:
            pass
    finally:
        pal_iso.src.close()
        jp_iso.src.close()
    log(f"[ntsc-ccs] wrote {out_cvm} ({out_cvm.stat().st_size} bytes) in {time.time() - t0:.1f}s")
    return out_cvm


def main():
    ap = argparse.ArgumentParser(description="Build the 30 fps CCS animation overlay from PAL + Japanese ISOs")
    ap.add_argument("--pal", required=True, help="PAL ISO image (or extracted folder containing DATA/DATA.CVM)")
    ap.add_argument("--jp", required=True, help="Japanese ISO image (Narutimate Accel 2)")
    ap.add_argument("--out", required=True, help="overlay output directory (DATA/DATA.CVM + DATA/NTSC_CCS.FLAG)")
    args = ap.parse_args()

    def log(s):
        print(s, flush=True)

    def prog(a, b, c):
        if b:
            print(f"[ntsc-ccs] {a}/{b} ({c} matches)", flush=True)

    try:
        build_overlay(args.pal, args.jp, args.out, log, prog)
    except Exception as e:
        print(f"[ntsc-ccs] error: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
