package com.nun5.recomp;

import android.content.ContentResolver;
import android.content.Context;
import android.database.Cursor;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.provider.OpenableColumns;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.Locale;

/**
 * On-device game preparation and recompilation: copies the ISO selected by
 * the user into Documents/NUN Recomp, reads its ISO9660 filesystem, extracts
 * the original boot ELF, writes the runtime metadata, extracts the PRG payloads and
 * runs the generic ARM64 recompiler to build the code cache on the device.
 * No game-derived code is shipped in the APK.
 */
final class GamePreparer {
    interface Listener {
        void onProgress(int percent, String phase, String detail);
        void onDone(File gameDir);
        void onError(String message);
    }

    private static final String TAG = "NunRecompPrep";
    private static final int BUFFER_SIZE = 4 * 1024 * 1024;

    private static final class UserError extends Exception {
        UserError(String message) { super(message); }
    }

    private static final class Reporter {
        private final Handler handler = new Handler(Looper.getMainLooper());
        private final Listener listener;
        private long lastPost;
        private int lastPercent = -100;

        Reporter(Listener listener) { this.listener = listener; }

        void progress(final int percent, final String phase, final String detail) {
            long now = SystemClock.uptimeMillis();
            if (percent >= 0 && percent == lastPercent && now - lastPost < 200) return;
            if (lastPost != 0 && now - lastPost < 45 && percent < 100) return;
            lastPost = now;
            lastPercent = percent;
            handler.post(() -> listener.onProgress(percent, phase, detail));
        }

        void done(final File dir) {
            handler.post(() -> listener.onDone(dir));
        }

        void error(final String message) {
            handler.post(() -> listener.onError(message));
        }
    }

    private GamePreparer() {}

    static void run(Context context, final Uri uri, final Listener listener) {
        final Context app = context.getApplicationContext();
        final Reporter reporter = new Reporter(listener);
        new Thread(new Runnable() {
            @Override public void run() {
                try {
                    prepare(app, uri, reporter);
                    reporter.done(GameStorage.getGameDir(app));
                } catch (UserError e) {
                    cleanup(app);
                    reporter.error(e.getMessage());
                } catch (Throwable t) {
                    Log.e(TAG, "prepare failed", t);
                    cleanup(app);
                    reporter.error("Falha ao preparar o jogo. Verifique o espaço livre e tente novamente.");
                }
            }
        }, "game-preparer").start();
    }

    private static void cleanup(Context app) {
        File dir = GameStorage.getGameDir(app);
        deleteQuietly(new File(dir, ".jogo.iso.tmp"));
        deleteQuietly(new File(dir, ".SLES_556.05.tmp"));
        deleteQuietly(new File(dir, ".recompiled.txt.tmp"));
    }

    private static void deleteQuietly(File f) {
        if (f != null && f.exists()) f.delete();
    }

    private static void prepare(Context app, Uri uri, Reporter reporter) throws Exception {
        if (!GameStorage.hasAccess(app)) {
            throw new UserError("Permita o acesso aos arquivos para preparar o jogo.");
        }
        if (!GameStorage.ensureGameDir(app)) {
            throw new UserError("Não foi possível criar a pasta Documents/NUN Recomp.");
        }
        final File dir = GameStorage.getGameDir(app);
        cleanup(app);

        ContentResolver cr = app.getContentResolver();
        String displayName = queryName(cr, uri);
        long total = querySize(cr, uri);
        reporter.progress(0, "Preparando...",
                displayName != null && !displayName.isEmpty() ? displayName : "imagem ISO");

        final File tmpIso = new File(dir, ".jogo.iso.tmp");
        final File tmpElf = new File(dir, ".SLES_556.05.tmp");
        final File tmpMarker = new File(dir, ".recompiled.txt.tmp");

        if (total > 0) {
            long needed = total + 48L * 1024 * 1024;
            long usable = dir.getUsableSpace();
            if (usable > 0 && usable < needed) {
                throw new UserError(String.format(Locale.US,
                        "Espaço livre insuficiente na pasta Documents/NUN Recomp (faltam cerca de %.1f GB).",
                        (needed - usable) / (1024.0 * 1024 * 1024)));
            }
        }

        // 1) Copy the selected ISO into the public, user-visible game folder.
        long copied = 0;
        InputStream in = null;
        try {
            in = cr.openInputStream(uri);
            if (in == null) throw new UserError("Não foi possível abrir a ISO selecionada.");
            try (FileOutputStream out = new FileOutputStream(tmpIso)) {
                byte[] buf = new byte[BUFFER_SIZE];
                int n;
                while ((n = in.read(buf)) > 0) {
                    out.write(buf, 0, n);
                    copied += n;
                    if (total > 0) {
                        int pct = (int) Math.min(70L, copied * 70L / total);
                        reporter.progress(pct, "Preparando imagem do jogo...",
                                formatBytes(copied) + " de " + formatBytes(total));
                    } else {
                        reporter.progress(-1, "Preparando imagem do jogo...", formatBytes(copied));
                    }
                }
                out.flush();
            }
        } catch (UserError e) {
            throw e;
        } catch (Throwable t) {
            Log.e(TAG, "copy failed", t);
            throw new UserError("Não foi possível copiar a ISO selecionada. Verifique o espaço livre.");
        } finally {
            if (in != null) try { in.close(); } catch (Throwable ignored) {}
        }
        if (copied <= 0) throw new UserError("A ISO selecionada está vazia ou não pôde ser lida.");
        if (total <= 0) total = copied;
        reporter.progress(72, "Lendo a estrutura da ISO...", "SYSTEM.CNF");

        // 2) Validate ISO9660 + SYSTEM.CNF, find the boot executable.
        final String bootPath;
        final Iso9660.Entry elfEntry;
        try (Iso9660 iso = new Iso9660(tmpIso)) {
            Iso9660.Entry sysEntry = iso.find("SYSTEM.CNF");
            if (sysEntry == null) throw new UserError("ISO inválida ou não reconhecida (SYSTEM.CNF ausente).");
            String cnf = new String(iso.readSmall(sysEntry, 4096), StandardCharsets.ISO_8859_1);
            bootPath = parseBootPath(cnf);
            if (bootPath == null || bootPath.isEmpty()) {
                throw new UserError("ISO inválida: BOOT2 não encontrado no SYSTEM.CNF.");
            }
            String name = bootPath;
            int slash = name.lastIndexOf('/');
            if (slash >= 0) name = name.substring(slash + 1);
            if (!name.equalsIgnoreCase(GameStorage.ELF_NAME)) {
                throw new UserError("ISO incompatível. Selecione a imagem de Naruto Shippuden: Ultimate Ninja 5 (SLES-55605).");
            }
            elfEntry = iso.find(bootPath);
            if (elfEntry == null) throw new UserError("O programa principal da ISO não foi encontrado.");
            if (elfEntry.size < 1024 || elfEntry.size > 64L * 1024 * 1024) {
                throw new UserError("Tamanho do programa principal inválido na ISO.");
            }
            reporter.progress(77, "Extraindo o programa principal...", GameStorage.ELF_NAME);
            try (FileOutputStream out = new FileOutputStream(tmpElf)) {
                iso.copy(elfEntry, out, new Iso9660.CopyListener() {
                    @Override public void onBytes(long done, long totalBytes) {
                        int pct = 77 + (int) Math.min(11L, done * 11L / Math.max(1L, totalBytes));
                        reporter.progress(pct, "Extraindo e preparando o jogo...",
                                formatBytes(done) + " de " + formatBytes(totalBytes));
                    }
                });
            }
        } catch (UserError e) {
            throw e;
        } catch (Throwable t) {
            Log.e(TAG, "iso parse failed", t);
            throw new UserError("Não foi possível ler a ISO. Selecione uma imagem ISO9660 válida do jogo.");
        }
        if (!isElf(tmpElf)) {
            throw new UserError("O programa principal extraído não é um executável PS2 válido.");
        }

        // 3) No game code is patched into the ELF: the original PAL executable
        //    from the user's ISO is kept byte-for-byte.
        reporter.progress(92, "Preparando arquivos do jogo...", "SLES-55605");

        // 4) Commit the prepared game image, invalidating the old marker first.
        reporter.progress(96, "Finalizando...", "Documents/NUN Recomp");
        File oldMarker = new File(dir, GameStorage.MARKER);
        deleteQuietly(oldMarker);
        replace(tmpIso, new File(dir, GameStorage.ISO_NAME));
        replace(tmpElf, new File(dir, GameStorage.ELF_NAME));

        // 5) Recompile the user's own ELF/payloads to ARM64 on this device and
        //    cache the result for the game process. A failure here is not
        //    fatal: the game process has the same on-device compiler as fallback.
        GameStorage.clearDerivedCaches(app);
        reporter.progress(-1, "Recompilando para ARM64...", "extraindo dados do jogo");
        boolean compiled = false;
        try {
            PayloadExtractor.ensurePayloads(app);
            reporter.progress(-1, "Recompilando para ARM64...", "gerando código nativo no aparelho");
            compiled = NativeRecompiler.precompile(app);
        } catch (Throwable t) {
            Log.e(TAG, "on-device recompile failed", t);
        }

        // 6) Write the completion marker last.
        try (FileOutputStream out = new FileOutputStream(tmpMarker)) {
            String marker = "id=SLES-55605\n"
                    + "title=Naruto Shippuden: Ultimate Ninja 5\n"
                    + "iso=" + GameStorage.ISO_NAME + "\n"
                    + "elf=" + GameStorage.ELF_NAME + "\n"
                    + "source=" + (displayName == null ? "" : displayName.replace('\n', ' ')) + "\n";
            out.write(marker.getBytes(StandardCharsets.UTF_8));
        }
        if (!tmpMarker.renameTo(new File(dir, GameStorage.MARKER))) {
            throw new IOException("falha ao gravar marcador");
        }
        reporter.progress(100, compiled ? "Jogo recompilado e pronto" : "Jogo preparado",
                compiled ? "Código ARM64 gerado no aparelho" : "Pronto para jogar");
    }

    private static boolean isElf(File file) {
        try (java.io.RandomAccessFile raf = new java.io.RandomAccessFile(file, "r")) {
            byte[] m = new byte[4];
            if (raf.length() < 52) return false;
            raf.readFully(m);
            return m[0] == 0x7F && m[1] == 'E' && m[2] == 'L' && m[3] == 'F';
        } catch (Throwable t) {
            return false;
        }
    }

    private static void replace(File tmp, File dst) throws IOException {
        if (dst.exists() && !dst.delete()) throw new IOException("não foi possível substituir " + dst.getName());
        if (!tmp.renameTo(dst)) throw new IOException("não foi possível mover " + dst.getName());
    }

    private static String parseBootPath(String cnf) {
        for (String raw : cnf.split("\\r?\\n")) {
            String line = raw.trim();
            int eq = line.indexOf('=');
            if (eq <= 0) continue;
            if (!line.substring(0, eq).trim().equalsIgnoreCase("BOOT2")) continue;
            String val = line.substring(eq + 1).trim();
            String lower = val.toLowerCase(Locale.US);
            if (lower.startsWith("cdrom0:")) val = val.substring(7);
            else if (lower.startsWith("cdrom:")) val = val.substring(6);
            while (val.startsWith("\\") || val.startsWith("/")) val = val.substring(1);
            val = val.replace('\\', '/');
            int semi = val.indexOf(';');
            if (semi >= 0) val = val.substring(0, semi);
            return val.trim();
        }
        return null;
    }

    private static String queryName(ContentResolver cr, Uri uri) {
        Cursor c = null;
        try {
            c = cr.query(uri, new String[]{OpenableColumns.DISPLAY_NAME}, null, null, null);
            if (c != null && c.moveToFirst()) {
                int i = c.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                if (i >= 0) return c.getString(i);
            }
        } catch (Throwable ignored) {
        } finally {
            if (c != null) c.close();
        }
        return "ISO";
    }

    private static long querySize(ContentResolver cr, Uri uri) {
        Cursor c = null;
        try {
            c = cr.query(uri, new String[]{OpenableColumns.SIZE}, null, null, null);
            if (c != null && c.moveToFirst()) {
                int i = c.getColumnIndex(OpenableColumns.SIZE);
                if (i >= 0 && !c.isNull(i)) return c.getLong(i);
            }
        } catch (Throwable ignored) {
        } finally {
            if (c != null) c.close();
        }
        return -1;
    }

    private static String formatBytes(long bytes) {
        if (bytes >= 1024L * 1024 * 1024) {
            return String.format(Locale.US, "%.2f GB", bytes / (1024.0 * 1024 * 1024));
        }
        if (bytes >= 1024L * 1024) {
            return String.format(Locale.US, "%.1f MB", bytes / (1024.0 * 1024));
        }
        return String.format(Locale.US, "%.0f KB", bytes / 1024.0);
    }
}
