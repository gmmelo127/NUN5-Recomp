package com.nun5.recomp;

import java.io.Closeable;
import java.io.EOFException;
import java.io.File;
import java.io.FileOutputStream;
import java.io.FilterInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.BufferedOutputStream;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.Locale;
import java.util.Map;
import java.util.zip.GZIPInputStream;

/**
 * Builds the NTSC (30 fps) CCS animation overlay locally on device from the
 * user's own PAL and Japanese Naruto Shippuden: Ultimate Ninja 5 / Accel 2 ISOs.
 *
 * Only CCS animation streams containing CCCC0601 frame blocks are replaced by
 * their Japanese versions. The PAL localization, menus, textures and the outer
 * ISO are preserved; the result is written as
 * Documents/NUN Recomp/ntsc_data/DATA/DATA.CVM (+ NTSC_CCS.FLAG).
 *
 * Pure Java (no Android imports) so it can also be tested on a desktop JVM.
 */
final class NtscCcsPatcher {
    static final int SECTOR = 2048;
    static final long REQUIRED_FREE_BYTES = 1700L * 1024L * 1024L; // ~1.7 GB
    private static final byte[] MARKER = {0x01, 0x06, (byte) 0xCC, (byte) 0xCC};
    private static final String PAL_PASSWORD = "cc2fuku";

    interface Progress {
        void onProgress(int percent, String detail);
    }

    static final class Source implements Closeable {
        final FileChannel channel;
        final long size;
        final Closeable extra;

        Source(FileChannel channel, long size, Closeable extra) {
            this.channel = channel;
            this.size = size;
            this.extra = extra;
        }

        void read(long pos, byte[] dst, int off, int len) throws IOException {
            if (len == 0) return;
            if (pos < 0 || len < 0 || pos + len > size)
                throw new EOFException("fim inesperado da imagem");
            ByteBuffer bb = ByteBuffer.wrap(dst, off, len);
            long p = pos;
            while (bb.hasRemaining()) {
                int n = channel.read(bb, p);
                if (n < 0) throw new EOFException("fim inesperado da imagem");
                if (n > 0) p += n;
            }
        }

        byte[] readBytes(long pos, int len) throws IOException {
            byte[] b = new byte[len];
            read(pos, b, 0, len);
            return b;
        }

        @Override public void close() throws IOException {
            try { channel.close(); } catch (Throwable ignored) {}
            if (extra != null) try { extra.close(); } catch (Throwable ignored) {}
        }
    }

    static Source openFile(File file) throws IOException {
        RandomAccessFile raf = new RandomAccessFile(file, "r");
        try {
            FileChannel ch = raf.getChannel();
            return new Source(ch, ch.size(), raf);
        } catch (Throwable t) {
            try { raf.close(); } catch (Throwable ignored) {}
            throw t instanceof IOException ? (IOException) t : new IOException(t);
        }
    }

    // ------------------------------------------------------------------
    // CRI ROFS/XOR directory stream cipher
    // ------------------------------------------------------------------
    private static final int[] PRIMES = generatePrimes(1024);
    private static final String[] SCRAMBLES = {
            "^03 .0 37 .4 .1 26 .2 15",
            "^12 .7 .5 23 00 .6 .4 31",
            "^.1 27 .6 12 35 .3 00 .4",
            "+23 .6 .0 .2 04 11 .7 35",
            "+.7 30 02 16 .4 .3 .5 21",
            "+.2 23 .6 07 .0 11 .4 35",
            "+03 .7^12 .6 .1 25 .0+34",
            " .7^34 .3+21 .0 .2 15^06",
            " .3^10 .6+04^32 .7 .1+25",
    };

    private static int[] generatePrimes(int count) {
        int[] out = new int[count];
        int n = 0;
        for (int x = 16411; n < count; ++x) {
            boolean prime = true;
            for (int d = 2; d * d <= x; ++d) {
                if (x % d == 0) { prime = false; break; }
            }
            if (prime) out[n++] = x;
        }
        return out;
    }

    private static int calcOne(byte[] buf, int off, int len, int start) {
        int val = start;
        for (int i = 0; i < len; ++i) {
            int idx = 128 + (int) buf[off + i]; // signed byte -> 0..255
            val = PRIMES[(int) (((long) PRIMES[idx] * (long) val) & 0x3FFL)];
        }
        return val;
    }

    private static final class HashResult {
        final int index;
        final byte[] hash;
        HashResult(int index, byte[] hash) { this.index = index; this.hash = hash; }
    }

    private static HashResult calcHash(long seed) {
        long v = (0x100001L * (seed & 0xFFFFFFFFL)) & 0xFFFFFFFFL;
        byte[] b = {
                (byte) (v >>> 24), (byte) (v >>> 16), (byte) (v >>> 8), (byte) v
        };
        int idx = calcOne(b, 0, 4, 18973) % 9;
        int v2 = calcOne(b, 0, 4, 21503);
        int v3 = calcOne(b, 0, 4, 24001);
        byte[] h = {(byte) (v2 >>> 8), (byte) v2, (byte) (v3 >>> 8), (byte) v3};
        return new HashResult(idx, h);
    }

    private static byte[] calcKey(String password) {
        byte[] bs = password.getBytes(StandardCharsets.US_ASCII);
        long s = 0;
        for (int k = 0; k < bs.length; ++k) {
            long bk = bs[k] & 0xFFL;
            s = (bk * (bk + s)) & 0xFFFFFFFFL;
            for (int i = k + 1; i < bs.length; ++i)
                s = (s + (bs[i] & 0xFFL)) & 0xFFFFFFFFL;
        }
        long tv = (0x100001L * s) & 0xFFFFFFFFL;
        byte[] tmp = {(byte) (tv >>> 24), (byte) (tv >>> 16), (byte) (tv >>> 8), (byte) tv};
        byte[] key = new byte[8];
        for (int j = 0; j < 4; ++j) {
            key[j * 2] = tmp[j];
            key[j * 2 + 1] = tmp[3 - j];
        }
        for (int c = 0; c < 4; ++c) {
            int v1 = calcOne(key, c * 2, 2, 18973);
            key[c * 2] = (byte) (v1 >>> 8);
            key[c * 2 + 1] = (byte) v1;
        }
        return key;
    }

    private static byte[] localKey(byte[] key, byte[] hash, int idx) {
        String sc = SCRAMBLES[idx];
        byte[] out = new byte[8];
        int p = 0;
        char type = '^';
        for (int i = 0; i < 8; ++i) {
            while (sc.charAt(p) == ' ') ++p;
            char c = sc.charAt(p);
            if (c == '^' || c == '+') { type = c; ++p; }
            char o1 = sc.charAt(p++);
            int o2 = sc.charAt(p++) - '0';
            int v = key[o2] & 0xFF;
            if (o1 != '.') {
                int hb = hash[o1 - '0'] & 0xFF;
                v = (type == '^') ? (v ^ hb) : ((v + hb) & 0xFF);
            }
            out[i] = (byte) v;
        }
        return out;
    }

    private static byte[] cryptSectors(byte[] data, int startSec, int nSecs, byte[] key, int secSize) {
        byte[] out = data.clone();
        final int keyLen = key.length; // 8
        for (int isec = startSec; isec < startSec + nSecs; ++isec) {
            long seed = key[5] & 0xFFL;
            int base = (isec - startSec) * secSize;
            for (int off = 0; off < secSize; off += keyLen) {
                HashResult hi = calcHash(((long) isec * seed) & 0xFFFFFFFFL);
                byte[] lk = localKey(key, hi.hash, hi.index);
                seed = (hi.index + (long) off) & 0xFFFFFFFFL;
                for (int i = 0; i < keyLen; ++i) {
                    out[base + off + i] ^= lk[i];
                    seed = (seed * (lk[i] & 0xFFL)) & 0xFFFFFFFFL;
                }
            }
        }
        return out;
    }

    // ------------------------------------------------------------------
    // Outer ISO9660 lookup (DATA/DATA.CVM)
    // ------------------------------------------------------------------
    private static final class IsoEntry {
        final String name;
        final int lba;
        final long size;
        final boolean dir;
        IsoEntry(String name, int lba, long size, boolean dir) {
            this.name = name; this.lba = lba; this.size = size; this.dir = dir;
        }
    }

    private static final class OuterIso {
        final Source src;
        final int rootLba;
        final long rootSize;

        OuterIso(Source src) throws IOException {
            this.src = src;
            byte[] pvd = src.readBytes(16L * SECTOR, SECTOR);
            if (!(pvd[0] == 1 && pvd[1] == 'C' && pvd[2] == 'D' && pvd[3] == '0'
                    && pvd[4] == '0' && pvd[5] == '1'))
                throw new IOException("imagem ISO9660 inválida");
            rootLba = (int) le32(pvd, 158);
            rootSize = le32(pvd, 166);
            if (rootLba <= 0 || rootSize <= 0) throw new IOException("diretório raiz ISO inválido");
        }

        IsoEntry find(String path) throws IOException {
            String[] parts = path.split("/");
            int lba = rootLba;
            long size = rootSize;
            for (int i = 0; i < parts.length; ++i) {
                if (parts[i].isEmpty()) continue;
                IsoEntry match = null;
                for (IsoEntry e : readDir(lba, size)) {
                    if (e.name.equalsIgnoreCase(parts[i])) { match = e; break; }
                }
                if (match == null) return null;
                if (i == parts.length - 1) return match;
                if (!match.dir) return null;
                lba = match.lba;
                size = match.size;
            }
            return null;
        }

        private ArrayList<IsoEntry> readDir(int lba, long size) throws IOException {
            ArrayList<IsoEntry> out = new ArrayList<>();
            if (size <= 0 || size > (16L << 20)) return out;
            byte[] data = src.readBytes((long) lba * SECTOR, (int) size);
            int off = 0;
            while (off < data.length) {
                int len = data[off] & 0xFF;
                if (len == 0) {
                    off = ((off / SECTOR) + 1) * SECTOR;
                    continue;
                }
                if (len < 34 || off + len > data.length) break;
                int extent = (int) le32(data, off + 2);
                long dsize = le32(data, off + 10);
                int flags = data[off + 25] & 0xFF;
                int nameLen = data[off + 32] & 0xFF;
                if (nameLen > 0 && off + 33 + nameLen <= data.length) {
                    String name = new String(data, off + 33, nameLen, StandardCharsets.US_ASCII);
                    int ctrl = data[off + 33] & 0xFF;
                    if (!(nameLen == 1 && (ctrl == 0 || ctrl == 1))) {
                        int semi = name.indexOf(';');
                        if (semi >= 0) name = name.substring(0, semi);
                        if (name.endsWith(".")) name = name.substring(0, name.length() - 1);
                        if (!name.isEmpty())
                            out.add(new IsoEntry(name, extent, dsize, (flags & 0x02) != 0));
                    }
                }
                off += len;
            }
            return out;
        }
    }

    // ------------------------------------------------------------------
    // CVM (ROFS) container + internal encrypted ISO9660 directory
    // ------------------------------------------------------------------
    private static final class CvmFile {
        final String path;
        final int extent;
        final long size;
        final int dirSec;
        final int dirOff;
        CvmFile(String path, int extent, long size, int dirSec, int dirOff) {
            this.path = path; this.extent = extent; this.size = size;
            this.dirSec = dirSec; this.dirOff = dirOff;
        }
    }

    private static final class CvmContainer {
        final Source iso;
        final long cvmOff;
        final long cvmSize;
        final boolean encrypted;
        final int isoStartSector;
        final long isoOff;
        final long dataBase;
        final long isoLen;
        final byte[] key;
        byte[] header;

        CvmContainer(Source iso, long cvmOff, long cvmSize) throws IOException {
            this.iso = iso;
            this.cvmOff = cvmOff;
            this.cvmSize = cvmSize;
            if (cvmSize < 0x2000) throw new IOException("DATA.CVM pequeno demais");
            byte[] head = iso.readBytes(cvmOff, 0x900);
            if (!(head[0] == 'C' && head[1] == 'V' && head[2] == 'M' && head[3] == 'H'))
                throw new IOException("DATA.CVM não é um arquivo CVMH/ROFS");
            int flags = (int) be32(head, 0x30);
            encrypted = (flags & 0x10) != 0;
            isoStartSector = (int) be32(head, 0x88);
            isoOff = (long) isoStartSector * SECTOR;
            dataBase = cvmOff + isoOff;
            if (isoOff < 0x800 || isoOff > (16L << 20) || isoOff > cvmSize)
                throw new IOException("início da ISO interna inválido no DATA.CVM");
            header = iso.readBytes(cvmOff, (int) isoOff);
            isoLen = be64(head, 0x830);
            if (isoLen <= 0 || isoOff + isoLen > cvmSize + 4096L)
                throw new IOException("tamanho da ISO interna inválido no DATA.CVM");
            key = calcKey(PAL_PASSWORD);
        }

        byte[] readIsoSector(int sec, boolean decrypt) throws IOException {
            byte[] raw = iso.readBytes(dataBase + (long) sec * SECTOR, SECTOR);
            if (decrypt && encrypted && sec >= 16) return cryptSectors(raw, sec, 1, key, SECTOR);
            return raw;
        }
    }

    private static final class DigestInfo {
        final long length;
        final byte[] sha;
        DigestInfo(long length, byte[] sha) { this.length = length; this.sha = sha; }
        boolean same(DigestInfo o) {
            return o != null && length == o.length && Arrays.equals(sha, o.sha);
        }
    }

    private static final class CvmIso {
        final CvmContainer c;
        final HashMap<Integer, byte[]> sectorPlain = new HashMap<>();
        final ArrayList<CvmFile> files = new ArrayList<>();
        final HashMap<String, CvmFile> byPath = new HashMap<>();
        int endDir = 0;

        CvmIso(CvmContainer c) throws IOException {
            this.c = c;
            parse();
        }

        private void parse() throws IOException {
            byte[] pvd = c.readIsoSector(16, true);
            if (!(pvd[1] == 'C' && pvd[2] == 'D' && pvd[3] == '0' && pvd[4] == '0' && pvd[5] == '1'))
                throw new IOException("PVD ROFS inválido (senha errada ou CVM não criptografado?)");
            sectorPlain.put(16, pvd);
            long rootExt = le32(pvd, 158);
            long rootSize = le32(pvd, 166);
            parseDir((int) rootExt, rootSize, "");
        }

        private void parseDir(int extent, long size, String prefix) throws IOException {
            int secs = (int) ((size + SECTOR - 1) / SECTOR);
            for (int si = 0; si < secs; ++si) {
                int sec = extent + si;
                byte[] plain = sectorPlain.get(sec);
                if (plain == null) {
                    plain = c.readIsoSector(sec, true);
                    sectorPlain.put(sec, plain);
                }
                endDir = Math.max(endDir, sec + 1);
                int limit = (int) Math.min(SECTOR, size - (long) si * SECTOR);
                int off = 0;
                while (off < limit) {
                    int ln = plain[off] & 0xFF;
                    if (ln == 0) break;
                    if (ln < 34 || off + ln > SECTOR) break;
                    int ext = (int) le32(plain, off + 2);
                    long sz = le32(plain, off + 10);
                    int flags = plain[off + 25] & 0xFF;
                    int nlen = plain[off + 32] & 0xFF;
                    if (nlen > 0 && off + 33 + nlen <= SECTOR) {
                        String name = new String(plain, off + 33, nlen, StandardCharsets.ISO_8859_1);
                        if (!(nlen == 1 && (name.charAt(0) == 0 || name.charAt(0) == 1))) {
                            String norm = (prefix.isEmpty() ? name : prefix + "/" + name)
                                    .replace('\\', '/').toUpperCase(Locale.ROOT);
                            if (norm.endsWith(";1")) norm = norm.substring(0, norm.length() - 2);
                            if ((flags & 2) != 0) {
                                parseDir(ext, sz, norm);
                            } else {
                                CvmFile f = new CvmFile(norm, ext, sz, sec, off);
                                files.add(f);
                                byPath.put(norm, f);
                            }
                        }
                    }
                    off += ln;
                }
            }
        }

        private boolean looksGzip(CvmFile f) throws IOException {
            if (f.size < 10) return false;
            byte[] b = c.iso.readBytes(c.dataBase + (long) f.extent * SECTOR, 3);
            return b[0] == 0x1f && b[1] == (byte) 0x8b && b[2] == 0x08;
        }

        boolean containsMarker(CvmFile f) {
            try {
                if (!looksGzip(f)) return false;
                try (InputStream raw = new RegionInputStream(c.iso,
                        c.dataBase + (long) f.extent * SECTOR, f.size);
                     GZIPInputStream gz = new GZIPInputStream(raw, 1 << 16)) {
                    byte[] buf = new byte[1 << 16];
                    int b0 = -1, b1 = -1, b2 = -1;
                    int n;
                    while ((n = gz.read(buf)) > 0) {
                        for (int i = 0; i < n; ++i) {
                            int v = buf[i] & 0xFF;
                            if (b0 == 0x01 && b1 == 0x06 && b2 == 0xCC && v == 0xCC) return true;
                            b0 = b1; b1 = b2; b2 = v;
                        }
                    }
                }
            } catch (IOException ignored) {
            }
            return false;
        }

        DigestInfo decompressedDigest(CvmFile f) {
            try {
                if (!looksGzip(f)) return null;
                MessageDigest md = MessageDigest.getInstance("SHA-256");
                long total = 0;
                try (InputStream raw = new RegionInputStream(c.iso,
                        c.dataBase + (long) f.extent * SECTOR, f.size);
                     GZIPInputStream gz = new GZIPInputStream(raw, 1 << 16)) {
                    byte[] buf = new byte[1 << 16];
                    int n;
                    while ((n = gz.read(buf)) > 0) {
                        md.update(buf, 0, n);
                        total += n;
                    }
                }
                return new DigestInfo(total, md.digest());
            } catch (Exception ignored) {
                return null;
            }
        }

        boolean sameCompressed(CvmFile a, CvmIso other, CvmFile b) throws IOException {
            if (a.size != b.size) return false;
            long pa = c.dataBase + (long) a.extent * SECTOR;
            long pb = other.c.dataBase + (long) b.extent * SECTOR;
            long left = a.size;
            byte[] ba = new byte[1 << 20], bb = new byte[1 << 20];
            while (left > 0) {
                int n = (int) Math.min(ba.length, left);
                c.iso.read(pa, ba, 0, n);
                other.c.iso.read(pb, bb, 0, n);
                for (int i = 0; i < n; ++i)
                    if (ba[i] != bb[i]) return false;
                pa += n; pb += n; left -= n;
            }
            return true;
        }
    }

    private static final class RegionInputStream extends InputStream {
        private final Source src;
        private long pos;
        private long left;

        RegionInputStream(Source src, long pos, long length) {
            this.src = src;
            this.pos = pos;
            this.left = length;
        }

        @Override public int read() throws IOException {
            if (left <= 0) return -1;
            byte[] b = new byte[1];
            src.read(pos, b, 0, 1);
            pos++; left--;
            return b[0] & 0xFF;
        }

        @Override public int read(byte[] b, int off, int len) throws IOException {
            if (len == 0) return 0;
            if (left <= 0) return -1;
            int n = (int) Math.min(len, left);
            src.read(pos, b, off, n);
            pos += n; left -= n;
            return n;
        }
    }

    // ------------------------------------------------------------------
    // Rebuild the CVM with sequential file layout
    // ------------------------------------------------------------------
    private static final class PlanItem {
        final CvmIso iso;
        final CvmFile file;
        final int sectors;
        PlanItem(CvmIso iso, CvmFile file, int sectors) {
            this.iso = iso; this.file = file; this.sectors = sectors;
        }
    }

    static void build(Source palSource, Source jpSource, File outDir, Progress progress)
            throws Exception {
        long t0 = System.nanoTime();
        IsoEntry palEntry = new OuterIso(palSource).find("DATA/DATA.CVM");
        if (palEntry == null) throw new IOException("DATA/DATA.CVM não encontrado na ISO PAL.");
        IsoEntry jpEntry = new OuterIso(jpSource).find("DATA/DATA.CVM");
        if (jpEntry == null) throw new IOException("DATA/DATA.CVM não encontrado na ISO japonesa.");
        log(progress, 0, "Lendo estruturas das ISOs...");
        CvmContainer palCvm = new CvmContainer(palSource, (long) palEntry.lba * SECTOR, palEntry.size);
        CvmContainer jpCvm = new CvmContainer(jpSource, (long) jpEntry.lba * SECTOR, jpEntry.size);
        CvmIso palIso = new CvmIso(palCvm);
        CvmIso jpIso = new CvmIso(jpCvm);

        HashMap<String, CvmFile> replacements = new HashMap<>();
        int checked = 0;
        int shared = 0;
        int totalJp = jpIso.files.size();
        for (CvmFile jf : jpIso.files) {
            CvmFile pf = palIso.byPath.get(jf.path);
            if (pf == null) continue;
            shared++;
            checked++;
            if (jpIso.containsMarker(jf)) {
                boolean same = jpIso.sameCompressed(jf, palIso, pf);
                if (!same && pf.size == jf.size) {
                    // Equal decompressed payload with different gzip metadata
                    // (e.g. /SCENE/PPT2290_ST00.CCS): nothing to replace.
                    DigestInfo a = jpIso.decompressedDigest(jf);
                    DigestInfo b = palIso.decompressedDigest(pf);
                    same = a != null && a.same(b);
                }
                if (!same) replacements.put(pf.path, jf);
            }
            if ((checked & 31) == 0) {
                int pct = totalJp == 0 ? 5 : (int) Math.min(24L, 1L + checked * 24L / totalJp);
                log(progress, pct, "Analisando animações CCS... " + checked + "/" + totalJp
                        + " (" + replacements.size() + " encontradas)");
            }
        }
        log(progress, 25, "Streams CCS a substituir: " + replacements.size());
        if (replacements.isEmpty())
            throw new IOException("Nenhum stream CCS compatível encontrado na ISO japonesa.");

        int nextSector = Math.max(palIso.endDir, 16);
        ArrayList<PlanItem> plan = new ArrayList<>();
        long totalBytes = 0;
        for (CvmFile pf : palIso.files) {
            CvmFile repl = replacements.get(pf.path);
            CvmIso srcIso = repl != null ? jpIso : palIso;
            CvmFile srcFile = repl != null ? repl : pf;
            int newExtent = nextSector;
            int sectors = (int) ((srcFile.size + SECTOR - 1) / SECTOR);
            byte[] dirPlain = palIso.sectorPlain.get(pf.dirSec);
            if (dirPlain == null) throw new IOException("setor de diretório ausente");
            updateDirRecord(dirPlain, pf.dirOff, newExtent, srcFile.size);
            plan.add(new PlanItem(srcIso, srcFile, sectors));
            nextSector += sectors;
            totalBytes += srcFile.size;
        }
        int totalSectors = nextSector;
        long isoLen = (long) totalSectors * SECTOR;

        byte[] pvd = palIso.sectorPlain.get(16);
        writeLE32(pvd, 80, totalSectors);
        writeBE32(pvd, 84, totalSectors);

        byte[] header = palCvm.header.clone();
        writeBE64(header, 0x1C, isoLen + palCvm.isoOff);
        writeBE64(header, 0x804, 0x7F4L + 0x800L + isoLen);
        writeBE64(header, 0x830, isoLen);

        File dataDir = new File(outDir, "DATA");
        if (!dataDir.isDirectory() && !dataDir.mkdirs())
            throw new IOException("Não foi possível criar " + dataDir);
        File tmp = new File(dataDir, "DATA.CVM.tmp");
        File outCvm = new File(dataDir, "DATA.CVM");
        File marker = new File(dataDir, "NTSC_CCS.FLAG");

        try {
            try (FileOutputStream fos = new FileOutputStream(tmp);
                 BufferedOutputStream out = new BufferedOutputStream(fos, 1 << 20)) {
                out.write(header);
                for (int sec = 0; sec < palIso.endDir; ++sec) {
                    byte[] plain = palIso.sectorPlain.get(sec);
                    if (plain != null) {
                        byte[] raw = (palCvm.encrypted && sec >= 16)
                                ? cryptSectors(plain, sec, 1, palCvm.key, SECTOR) : plain;
                        out.write(raw);
                    } else {
                        byte[] raw = palSource.readBytes(palCvm.dataBase
                                + (long) sec * SECTOR, SECTOR);
                        out.write(raw);
                    }
                }
                byte[] buf = new byte[1 << 20];
                byte[] zeros = new byte[SECTOR];
                long doneBytes = 0;
                long lastProgress = 0;
                for (int i = 0; i < plan.size(); ++i) {
                    PlanItem item = plan.get(i);
                    long pos = item.iso.c.dataBase + (long) item.file.extent * SECTOR;
                    long left = item.file.size;
                    while (left > 0) {
                        int n = (int) Math.min(buf.length, left);
                        item.iso.c.iso.read(pos, buf, 0, n);
                        out.write(buf, 0, n);
                        pos += n; left -= n; doneBytes += n;
                    }
                    int pad = (int) ((long) item.sectors * SECTOR - item.file.size);
                    if (pad > 0) out.write(zeros, 0, pad);
                    long now = System.nanoTime();
                    if (i == plan.size() - 1 || now - lastProgress > 250_000_000L) {
                        lastProgress = now;
                        int pct = 26 + (int) Math.min(73L, totalBytes == 0 ? 73L
                                : doneBytes * 73L / totalBytes);
                        log(progress, pct, "Gravando DATA.CVM... "
                                + (doneBytes >> 20) + " / " + (totalBytes >> 20) + " MB");
                    }
                }
                out.flush();
                fos.getFD().sync();
            }
            try {
                Files.move(tmp.toPath(), outCvm.toPath(), StandardCopyOption.REPLACE_EXISTING,
                        StandardCopyOption.ATOMIC_MOVE);
            } catch (Exception e) {
                Files.move(tmp.toPath(), outCvm.toPath(), StandardCopyOption.REPLACE_EXISTING);
            }
            String text = "NTSC CCS animation overlay generated locally from the user's PAL + Japanese ISOs\n"
                    + "replaced_streams=" + replacements.size() + "\n";
            try (FileOutputStream mf = new FileOutputStream(marker)) {
                mf.write(text.getBytes(StandardCharsets.UTF_8));
            }
            double secs = (System.nanoTime() - t0) / 1_000_000_000.0;
            log(progress, 100, "Concluído: " + replacements.size() + " streams em "
                    + String.format(Locale.US, "%.1f", secs) + "s");
        } catch (Throwable t) {
            try { if (tmp.exists()) tmp.delete(); } catch (Throwable ignored) {}
            throw t;
        }
    }

    private static void log(Progress p, int pct, String detail) {
        if (p != null) p.onProgress(pct, detail);
    }

    private static void updateDirRecord(byte[] buf, int off, int extent, long size) {
        writeLE32(buf, off + 2, extent);
        writeBE32(buf, off + 6, extent);
        writeLE32(buf, off + 10, (int) size);
        writeBE32(buf, off + 14, (int) size);
    }

    private static long le32(byte[] b, int off) {
        return (b[off] & 0xFFL) | ((b[off + 1] & 0xFFL) << 8)
                | ((b[off + 2] & 0xFFL) << 16) | ((b[off + 3] & 0xFFL) << 24);
    }

    private static long be32(byte[] b, int off) {
        return ((long) (b[off] & 0xFF) << 24) | ((b[off + 1] & 0xFFL) << 16)
                | ((b[off + 2] & 0xFFL) << 8) | (b[off + 3] & 0xFFL);
    }

    private static long be64(byte[] b, int off) {
        long v = 0;
        for (int i = 0; i < 8; ++i) v = (v << 8) | (b[off + i] & 0xFFL);
        return v;
    }

    private static void writeLE32(byte[] b, int off, int v) {
        b[off] = (byte) v;
        b[off + 1] = (byte) (v >>> 8);
        b[off + 2] = (byte) (v >>> 16);
        b[off + 3] = (byte) (v >>> 24);
    }

    private static void writeBE32(byte[] b, int off, int v) {
        b[off] = (byte) (v >>> 24);
        b[off + 1] = (byte) (v >>> 16);
        b[off + 2] = (byte) (v >>> 8);
        b[off + 3] = (byte) v;
    }

    private static void writeBE64(byte[] b, int off, long v) {
        for (int i = 7; i >= 0; --i) {
            b[off + i] = (byte) v;
            v >>>= 8;
        }
    }
}
