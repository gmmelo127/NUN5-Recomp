package com.nun5.recomp;

import android.content.Context;

import java.io.File;

/** Safe cache cleanup: removes only temporary cache directories. */
final class CacheUtils {
    private CacheUtils() {}

    static long clearAppCache(Context ctx) {
        long freed = 0;
        freed += clearDir(ctx.getCacheDir());
        freed += clearDir(ctx.getExternalCacheDir());
        File code = ctx.getCodeCacheDir();
        if (code != null && !code.equals(ctx.getCacheDir())) freed += clearDirChildren(code);
        return freed;
    }

    private static long clearDir(File dir) {
        if (dir == null || !dir.exists()) return 0;
        long bytes = 0;
        File[] children = dir.listFiles();
        if (children != null) {
            for (File f : children) bytes += deleteRecursive(f);
        }
        return bytes;
    }

    private static long clearDirChildren(File dir) {
        if (dir == null) return 0;
        long bytes = 0;
        File[] children = dir.listFiles();
        if (children != null) {
            for (File f : children) bytes += deleteRecursive(f);
        }
        return bytes;
    }

    private static long deleteRecursive(File f) {
        if (f == null) return 0;
        long bytes = 0;
        if (f.isDirectory()) {
            File[] children = f.listFiles();
            if (children != null) for (File c : children) bytes += deleteRecursive(c);
            f.delete();
        } else {
            bytes = f.length();
            f.delete();
        }
        return bytes;
    }
}
