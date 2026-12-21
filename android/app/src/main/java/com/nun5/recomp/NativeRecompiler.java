package com.nun5.recomp;

import android.content.Context;

import java.io.File;

/**
 * Bridge to the generic ARM64 recompiler inside libmain.so.
 *
 * The same native library used by the game process is loaded here (launcher
 * / preparation process) to translate the user's own SLES_556.05 and PRG
 * payloads on the device and persist the compiled image under
 * files/a64cache. No game-derived code is packaged in the APK.
 */
final class NativeRecompiler {
    private static boolean loaded = false;

    private NativeRecompiler() {}

    private static synchronized boolean ensureLoaded() {
        if (loaded) return true;
        try {
            System.loadLibrary("SDL2");
            System.loadLibrary("main");
            loaded = true;
        } catch (Throwable t) {
            return false;
        }
        return true;
    }

    /** Runs the on-device recompiler and writes the cache for the game process. */
    static boolean precompile(Context ctx) {
        if (ctx == null || !ensureLoaded()) return false;
        try {
            File publicDir = GameStorage.getGameDir(ctx);
            File internalDir = ctx.getFilesDir();
            if (!internalDir.isDirectory() && !internalDir.mkdirs()) return false;
            return nativePrecompile(publicDir.getAbsolutePath(), internalDir.getAbsolutePath());
        } catch (Throwable t) {
            return false;
        }
    }

    private static native boolean nativePrecompile(String publicDir, String internalDir);
}
