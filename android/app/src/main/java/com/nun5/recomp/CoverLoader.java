package com.nun5.recomp;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.os.Handler;
import android.os.Looper;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;

/**
 * Loads the game cover without bundling it in the APK (the cover artwork is not
 * redistributed with the app). It may be fetched from the official store image
 * URL at runtime, or provided locally by the user as files/cover.jpg. The
 * downloaded copy is kept in the cache directory and removed by Clear cache.
 */
final class CoverLoader {
    static final String COVER_URL =
            "https://m.media-amazon.com/images/M/MV5BMThjNmYyOGEtMzA1My00MzNmLTg3NjQtMTlmOTQwN2VjOGJhXkEyXkFqcGc@._V1_.jpg";
    private static final String CACHE_NAME = "game_cover.jpg";

    interface Callback {
        void onCover(Bitmap bitmap);
    }

    private CoverLoader() {}

    static void load(Context context, Callback callback) {
        final Context app = context.getApplicationContext();
        new Thread(() -> {
            Bitmap result = null;
            try {
                File override = new File(GameStorage.getGameDir(app), "cover.jpg");
                if (override.isFile()) result = decode(override);
                File cached = new File(app.getCacheDir(), CACHE_NAME);
                if (result == null && cached.isFile()) result = decode(cached);
                if (result == null) result = download(app, cached);
            } catch (Throwable ignored) {
            }
            final Bitmap bitmap = result;
            if (bitmap != null) {
                new Handler(Looper.getMainLooper()).post(() -> callback.onCover(bitmap));
            }
        }, "cover-loader").start();
    }

    private static Bitmap decode(File file) {
        BitmapFactory.Options bounds = new BitmapFactory.Options();
        bounds.inJustDecodeBounds = true;
        BitmapFactory.decodeFile(file.getAbsolutePath(), bounds);
        if (bounds.outWidth <= 0 || bounds.outHeight <= 0) return null;
        int sample = 1;
        while (bounds.outWidth / sample > 2000 || bounds.outHeight / sample > 2000) sample *= 2;
        BitmapFactory.Options opts = new BitmapFactory.Options();
        opts.inSampleSize = sample;
        opts.inPreferredConfig = Bitmap.Config.ARGB_8888;
        return BitmapFactory.decodeFile(file.getAbsolutePath(), opts);
    }

    private static Bitmap download(Context app, File cached) {
        HttpURLConnection conn = null;
        try {
            URL url = new URL(COVER_URL);
            conn = (HttpURLConnection) url.openConnection();
            conn.setConnectTimeout(15000);
            conn.setReadTimeout(20000);
            conn.setInstanceFollowRedirects(true);
            conn.setRequestProperty("User-Agent", "Mozilla/5.0 (Android) NUNRecomp");
            conn.setRequestProperty("Accept", "image/*,*/*;q=0.8");
            if (conn.getResponseCode() != 200) return null;
            File tmp = new File(app.getCacheDir(), CACHE_NAME + ".tmp");
            try (InputStream in = conn.getInputStream();
                 OutputStream out = new FileOutputStream(tmp)) {
                byte[] buf = new byte[16384];
                int n;
                while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            }
            Bitmap bmp = decode(tmp);
            if (bmp == null) {
                tmp.delete();
                return null;
            }
            if (cached.exists()) cached.delete();
            if (!tmp.renameTo(cached)) tmp.delete();
            return bmp;
        } catch (Throwable ignored) {
            return null;
        } finally {
            if (conn != null) conn.disconnect();
        }
    }
}
