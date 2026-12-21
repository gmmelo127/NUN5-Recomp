package com.nun5.recomp;

import android.content.Context;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * Extracts the code payload files from the user's own ISO into the accessible
 * Documents/NUN Recomp/recomp/payloads folder. They are game data (not shipped
 * in the APK); the ARM64 recompiler uses them on device to compile the
 * code-window overlays.
 * The extraction scans the disc's PRG folder generically (.BIN files), so the
 * app does not hard-code a game's payload names.
 */
final class PayloadExtractor {
    private static final String TAG = "NunRecompPayload";
    private static final String PAYLOAD_DIR = "PRG";

    private PayloadExtractor() {}

    static void ensurePayloads(Context context) {
        File outDir = GameStorage.getRecompPayloadDir(context);
        File isoFile = new File(GameStorage.getGameDir(context), GameStorage.ISO_NAME);
        if (!isoFile.isFile()) return;
        try {
            if (!outDir.isDirectory() && !outDir.mkdirs()) return;
            // The completion marker includes the source ISO identity; replacing
            // or modifying the ISO re-extracts payloads, while edits to the
            // extracted BINs themselves are kept until the ISO changes.
            final String stamp = isoFile.length() + ":" + isoFile.lastModified();
            File done = new File(outDir, ".complete");
            if (done.isFile() && stamp.equals(readSmall(done))) return;
            for (File stale : outDir.listFiles() == null ? new File[0] : outDir.listFiles())
                if (stale.isFile()) stale.delete();
            try (Iso9660 iso = new Iso9660(isoFile)) {
                List<String> ok = new ArrayList<>();
                for (Iso9660.Entry entry : iso.listDirectory(PAYLOAD_DIR)) {
                    if (entry.directory || entry.size <= 0 || entry.size > 64L * 1024 * 1024) continue;
                    if (!entry.name.toLowerCase(Locale.US).endsWith(".bin")) continue;
                    File tmp = new File(outDir, "." + entry.name + ".tmp");
                    File dst = new File(outDir, entry.name);
                    try (FileOutputStream out = new FileOutputStream(tmp)) {
                        iso.copy(entry, out, null);
                    }
                    if (dst.exists()) dst.delete();
                    if (!tmp.renameTo(dst)) tmp.delete();
                    else ok.add(entry.name);
                }
                try (FileOutputStream marker = new FileOutputStream(done)) {
                    marker.write((stamp + "\n").getBytes(java.nio.charset.StandardCharsets.US_ASCII));
                }
                Log.i(TAG, "payloads extracted: " + ok);
            }
        } catch (Throwable t) {
            Log.w(TAG, "payload extraction failed", t);
        }
    }

    private static String readSmall(File f) {
        try (java.io.FileInputStream in = new java.io.FileInputStream(f)) {
            byte[] b = new byte[128];
            int n = in.read(b);
            if (n <= 0) return "";
            return new String(b, 0, n, java.nio.charset.StandardCharsets.US_ASCII).trim();
        } catch (Throwable t) {
            return "";
        }
    }
}
