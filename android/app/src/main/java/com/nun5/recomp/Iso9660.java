package com.nun5.recomp;

import java.io.Closeable;
import java.io.File;
import java.io.IOException;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/** Minimal read-only ISO9660 reader used to extract the boot ELF from a user-provided ISO. */
final class Iso9660 implements Closeable {
    static final int SECTOR = 2048;

    static final class Entry {
        final String name;
        final int lba;
        final long size;
        final boolean directory;
        Entry(String name, int lba, long size, boolean directory) {
            this.name = name; this.lba = lba; this.size = size; this.directory = directory;
        }
    }

    interface CopyListener {
        void onBytes(long done, long total);
    }

    private final RandomAccessFile raf;
    private final int rootLba;
    private final long rootSize;

    Iso9660(File file) throws IOException {
        raf = new RandomAccessFile(file, "r");
        if (raf.length() < 17L * SECTOR) {
            raf.close();
            throw new IOException("imagem ISO pequena demais");
        }
        byte[] pvd = readSector(16);
        if (!(pvd[0] == 1 && pvd[1] == 'C' && pvd[2] == 'D' && pvd[3] == '0'
                && pvd[4] == '0' && pvd[5] == '1')) {
            raf.close();
            throw new IOException("imagem ISO9660 inválida");
        }
        byte[] root = new byte[34];
        System.arraycopy(pvd, 156, root, 0, 34);
        rootLba = (int) (le32(root, 2) & 0xFFFFFFFFL);
        rootSize = le32(root, 10) & 0xFFFFFFFFL;
        if (rootLba <= 0 || rootSize <= 0) {
            raf.close();
            throw new IOException("diretório raiz ISO inválido");
        }
    }

    Entry find(String path) throws IOException {
        String clean = path.replace('\\', '/');
        while (clean.startsWith("/")) clean = clean.substring(1);
        String[] parts = clean.split("/");
        List<String> segments = new ArrayList<>();
        for (String p : parts) if (!p.isEmpty()) segments.add(p);
        return findIn(rootLba, rootSize, segments, 0);
    }

    List<Entry> listDirectory(String path) throws IOException {
        String clean = path.replace('\\', '/');
        while (clean.startsWith("/")) clean = clean.substring(1);
        List<String> segments = new ArrayList<>();
        for (String p : clean.split("/")) if (!p.isEmpty()) segments.add(p);
        if (segments.isEmpty()) return readDirectory(rootLba, rootSize);
        Entry dir = findIn(rootLba, rootSize, segments, 0);
        if (dir == null || !dir.directory) return new ArrayList<>();
        return readDirectory(dir.lba, dir.size);
    }

    byte[] readSmall(Entry entry, int max) throws IOException {
        int len = (int) Math.min(entry.size, max);
        byte[] data = new byte[len];
        raf.seek(entry.lba * (long) SECTOR);
        raf.readFully(data);
        return data;
    }

    void copy(Entry entry, OutputStream out, CopyListener listener) throws IOException {
        raf.seek(entry.lba * (long) SECTOR);
        byte[] buf = new byte[1 << 20];
        long left = entry.size;
        long done = 0;
        while (left > 0) {
            int want = (int) Math.min(buf.length, left);
            int n = raf.read(buf, 0, want);
            if (n <= 0) throw new IOException("fim inesperado da ISO");
            out.write(buf, 0, n);
            left -= n;
            done += n;
            if (listener != null) listener.onBytes(done, entry.size);
        }
    }

    private Entry findIn(int lba, long size, List<String> segments, int index) throws IOException {
        if (index >= segments.size()) return new Entry("", lba, size, true);
        List<Entry> entries = readDirectory(lba, size);
        String wanted = segments.get(index);
        for (Entry e : entries) {
            if (!e.name.equalsIgnoreCase(wanted)) continue;
            if (index == segments.size() - 1) return e;
            if (!e.directory) return null;
            return findIn(e.lba, e.size, segments, index + 1);
        }
        return null;
    }

    private List<Entry> readDirectory(int lba, long size) throws IOException {
        List<Entry> out = new ArrayList<>();
        if (size <= 0 || size > (16L << 20)) return out;
        byte[] data = new byte[(int) size];
        raf.seek(lba * (long) SECTOR);
        int read = 0;
        while (read < data.length) {
            int n = raf.read(data, read, data.length - read);
            if (n <= 0) break;
            read += n;
        }
        int offset = 0;
        while (offset < read) {
            int len = data[offset] & 0xFF;
            if (len == 0) {
                offset = ((offset / SECTOR) + 1) * SECTOR;
                continue;
            }
            if (len < 34 || offset + len > read) break;
            int extent = data[offset + 2] & 0xFF
                    | (data[offset + 3] & 0xFF) << 8
                    | (data[offset + 4] & 0xFF) << 16
                    | (data[offset + 5] & 0xFF) << 24;
            long dsize = le32(data, offset + 10) & 0xFFFFFFFFL;
            int flags = data[offset + 25] & 0xFF;
            int nameLen = data[offset + 32] & 0xFF;
            if (offset + 33 + nameLen <= read && nameLen > 0) {
                String name = new String(data, offset + 33, nameLen, StandardCharsets.US_ASCII);
                int ctrl = data[offset + 33] & 0xFF;
                if (nameLen != 1 || (ctrl != 0 && ctrl != 1)) {
                    int semi = name.indexOf(';');
                    if (semi >= 0) name = name.substring(0, semi);
                    if (name.endsWith(".")) name = name.substring(0, name.length() - 1);
                    if (!name.isEmpty()) {
                        out.add(new Entry(name, extent, dsize, (flags & 0x02) != 0));
                    }
                }
            }
            offset += len;
        }
        return out;
    }

    private byte[] readSector(int sector) throws IOException {
        byte[] data = new byte[SECTOR];
        raf.seek(sector * (long) SECTOR);
        raf.readFully(data);
        return data;
    }

    private static long le32(byte[] b, int off) {
        return (b[off] & 0xFFL) | ((b[off + 1] & 0xFFL) << 8)
                | ((b[off + 2] & 0xFFL) << 16) | ((b[off + 3] & 0xFFL) << 24);
    }

    @Override
    public void close() throws IOException {
        raf.close();
    }
}
