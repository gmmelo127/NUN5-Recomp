package com.nun5.recomp;

import android.Manifest;
import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.provider.Settings;
import android.widget.Toast;

import java.io.File;

/**
 * Public, user-visible game data location: Documents/NUN Recomp. Works on all
 * supported Android versions (minSdk 29): legacy storage + runtime permission
 * on Android 10, and All Files Access on Android 11+.
 */
final class GameStorage {
    static final String FOLDER_NAME = "NUN Recomp";
    static final String MARKER = "recompiled.txt";
    static final String ISO_NAME = "jogo.iso";
    static final String ELF_NAME = "SLES_556.05";
    static final String PATCHES_NAME = "patches.txt";
    static final String RECOMP_DIR = "recomp";
    static final String A64_CACHE_DIR = "a64cache";
    static final String VU_AOT_DIR = "vuaot";
    static final String PAYLOADS_DIR = "payloads";
    static final String NTSC_DIR = "ntsc_data";
    static final String NTSC_CVM = "DATA.CVM";
    static final String NTSC_MARKER = "NTSC_CCS.FLAG";
    static final String STATES_DIR = "states";
    static final String THUMBS_DIR = "thumbnails";
    static final int A64_CACHE_VERSION = 3;
    static final int REQ_STORAGE_PERMISSION = 5511;

    private GameStorage() {}

    static File getGameDir(Context ctx) {
        File docs = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOCUMENTS);
        return new File(docs, FOLDER_NAME);
    }

    static boolean hasAccess(Context ctx) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            return Environment.isExternalStorageManager();
        }
        return ctx.checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE)
                == PackageManager.PERMISSION_GRANTED;
    }

    static File getRecompDir(Context ctx) {
        return new File(getGameDir(ctx), RECOMP_DIR);
    }

    static File getRecompCacheDir(Context ctx) {
        return new File(getRecompDir(ctx), A64_CACHE_DIR);
    }

    static File getRecompVuDir(Context ctx) {
        return new File(getRecompDir(ctx), VU_AOT_DIR);
    }

    static File getRecompPayloadDir(Context ctx) {
        return new File(getRecompDir(ctx), PAYLOADS_DIR);
    }

    /** Optional NTSC CCS animation overlay: Documents/NUN Recomp/ntsc_data. */
    static File getNtscDir(Context ctx) {
        return new File(getGameDir(ctx), NTSC_DIR);
    }

    static File getStatesDir(Context ctx) {
        return new File(getGameDir(ctx), STATES_DIR);
    }

    static File getStateThumbDir(Context ctx) {
        return new File(getStatesDir(ctx), THUMBS_DIR);
    }

    static File getStateThumbnailFile(Context ctx, File stateFile) {
        String name = stateFile.getName();
        int dot = name.toLowerCase(java.util.Locale.ROOT).lastIndexOf(".ps2");
        if (dot > 0) name = name.substring(0, dot);
        return new File(getStateThumbDir(ctx), name + ".jpg");
    }

    static void deleteStateFile(Context ctx, File stateFile) {
        if (stateFile == null) return;
        try { stateFile.delete(); } catch (Throwable ignored) {}
        try { getStateThumbnailFile(ctx, stateFile).delete(); } catch (Throwable ignored) {}
    }

    static boolean hasNtscOverlay(Context ctx) {
        if (!hasAccess(ctx)) return false;
        File data = new File(getNtscDir(ctx), "DATA");
        File cvm = new File(data, NTSC_CVM);
        File flag = new File(data, NTSC_MARKER);
        return flag.isFile() && cvm.isFile() && cvm.length() > 1024;
    }

    static boolean ensureGameDir(Context ctx) {
        if (!hasAccess(ctx)) return false;
        File dir = getGameDir(ctx);
        if (!dir.exists()) dir.mkdirs();
        if (!dir.isDirectory()) return false;
        // Generated data lives in Documents/NUN Recomp/recomp so the player
        // can inspect/back up the recompiled cache and modify the extracted
        // game payloads. Keep a short pointer file in the folder.
        File recomp = getRecompDir(ctx);
        if (!recomp.isDirectory()) recomp.mkdirs();
        File readme = new File(recomp, "README.txt");
        if (recomp.isDirectory()) {
            try (java.io.FileOutputStream out = new java.io.FileOutputStream(readme)) {
                String text = "Dados gerados no aparelho a partir da ISO/ELF do usuario:\n" +
                        "a64cache/  cache ARM64 recompilado (EE + overlays)\n" +
                        "vuaot/     microprogramas VU extraidos do ELF\n" +
                        "payloads/  arquivos PRG/*.BIN extraidos da ISO para o recompilador\n" +
                        "ntsc_data/ (opcional) overlay DATA/DATA.CVM com animacoes CCS da ISO japonesa\n" +
                        "Alteracoes no SLES_556.05, na ISO ou nos payloads invalidam o cache\n" +
                        "automaticamente na proxima abertura. Para forcar a recompilacao pelo\n" +
                        "launcher, apague os arquivos de a64cache/.\n";
                out.write(text.getBytes(java.nio.charset.StandardCharsets.UTF_8));
            } catch (Throwable ignored) {}
        }
        return true;
    }

    static void requestAccess(Activity activity) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            try {
                Intent i = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                        Uri.parse("package:" + activity.getPackageName()));
                activity.startActivity(i);
            } catch (Throwable t) {
                try {
                    activity.startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
                } catch (Throwable ignored) {
                    Toast.makeText(activity, "Não foi possível abrir a tela de permissão de arquivos.",
                            Toast.LENGTH_LONG).show();
                }
            }
        } else {
            activity.requestPermissions(new String[]{
                    Manifest.permission.READ_EXTERNAL_STORAGE,
                    Manifest.permission.WRITE_EXTERNAL_STORAGE}, REQ_STORAGE_PERMISSION);
        }
    }

    /** True once the on-device recompiler has produced a current ARM64 cache image. */
    static boolean hasCodeCache(Context ctx) {
        File cacheDir = getRecompCacheDir(ctx);
        File[] files = cacheDir.listFiles();
        if (files == null) return false;
        for (File f : files) {
            String name = f.getName();
            if (!f.isFile() || f.length() < 12 || !name.startsWith("a64_") || !name.endsWith(".bin"))
                continue;
            try (java.io.RandomAccessFile raf = new java.io.RandomAccessFile(f, "r")) {
                byte[] hdr = new byte[12];
                raf.readFully(hdr);
                if (hdr[0] == 'N' && hdr[1] == 'U' && hdr[2] == 'N' && hdr[3] == 'R' &&
                        hdr[4] == 'A' && hdr[5] == '6' && hdr[6] == '4' && hdr[7] == 'C') {
                    int ver = (hdr[8] & 0xFF) | ((hdr[9] & 0xFF) << 8) |
                            ((hdr[10] & 0xFF) << 16) | ((hdr[11] & 0xFF) << 24);
                    if (ver == A64_CACHE_VERSION) return true;
                }
            } catch (Throwable ignored) {}
        }
        return false;
    }

    static void deleteRecursive(File f) {
        if (f == null || !f.exists()) return;
        if (f.isDirectory()) {
            File[] children = f.listFiles();
            if (children != null) for (File c : children) deleteRecursive(c);
        }
        try { f.delete(); } catch (Throwable ignored) {}
    }

    /** Remove generated caches (public accessible recomp data and legacy private ones). */
    static void clearDerivedCaches(Context ctx) {
        if (ctx == null) return;
        deleteRecursive(getRecompDir(ctx));
        // Legacy locations from builds before recomp/ was made public.
        deleteRecursive(new File(ctx.getFilesDir(), A64_CACHE_DIR));
        deleteRecursive(new File(new File(ctx.getFilesDir(), "prg"), "PRG"));
        deleteRecursive(new File(ctx.getFilesDir(), "vuaot"));
    }

    static boolean deleteGameData(Context ctx) {
        if (!hasAccess(ctx)) return false;
        File dir = getGameDir(ctx);
        if (!dir.isDirectory()) return false;
        clearDerivedCaches(ctx);
        boolean ok = true;
        // Remove the marker first so the launcher immediately treats the game
        // as removed even if a large ISO takes a moment to unlink.
        deleteRecursive(getNtscDir(ctx));
        String[] names = {MARKER, ISO_NAME, ELF_NAME, PATCHES_NAME,
                ".jogo.iso.tmp", ".SLES_556.05.tmp", ".patches.txt.tmp",
                ".recompiled.txt.tmp", ".delete_game_requested"};
        for (String name : names) {
            File f = new File(dir, name);
            if (f.exists() && !f.delete()) ok = false;
        }
        return ok;
    }

    /**
     * True while the :game process (MainActivity/SDL runtime) is alive. Used
     * across processes so the launcher never consumes the active session or
     * failure marker of a running game when it resumes on top of it.
     */
    static boolean isGameProcessRunning(Context ctx) {
        if (ctx == null) return false;
        try {
            android.app.ActivityManager am = (android.app.ActivityManager)
                    ctx.getSystemService(Context.ACTIVITY_SERVICE);
            if (am != null) {
                java.util.List<android.app.ActivityManager.RunningAppProcessInfo> procs =
                        am.getRunningAppProcesses();
                if (procs != null) {
                    String gameProc = ctx.getPackageName() + ":game";
                    for (android.app.ActivityManager.RunningAppProcessInfo p : procs) {
                        if (p != null && gameProc.equals(p.processName)) return true;
                    }
                }
            }
        } catch (Throwable ignored) {}
        // Fallback: pid recorded in sessao_ativa still present in /proc.
        try {
            File session = new File(getRecompDir(ctx), "sessao_ativa");
            if (session.isFile()) {
                for (String line : java.nio.file.Files.readAllLines(session.toPath())) {
                    line = line.trim();
                    if (line.startsWith("pid=")) {
                        long pid = Long.parseLong(line.substring(4).trim());
                        if (pid > 0 && new File("/proc/" + pid).exists()) return true;
                    }
                }
            }
        } catch (Throwable ignored) {}
        return false;
    }

    static boolean isGameReady(Context ctx) {
        if (!hasAccess(ctx)) return false;
        File dir = getGameDir(ctx);
        if (!dir.isDirectory()) return false;
        File marker = new File(dir, MARKER);
        File elf = new File(dir, ELF_NAME);
        File iso = new File(dir, ISO_NAME);
        return marker.isFile() && elf.isFile() && elf.length() > 1024
                && iso.isFile() && iso.length() > 0;
    }
}
