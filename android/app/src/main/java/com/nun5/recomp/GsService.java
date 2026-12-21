package com.nun5.recomp;

import android.app.Service;
import android.content.Intent;
import android.os.Build;
import android.os.Binder;
import android.os.IBinder;
import android.view.Surface;

/**
 * GPL-3.0 GSdx backend host. Runs in its own Android process (:gs) so the
 * MIT runtime never links or loads the GPL library in its address space.
 * Receives the game SurfaceView Surface through a startService Intent and
 * exposes a private Unix socket for the runtime's IPC descriptors.
 */
public class GsService extends Service {
    static {
        System.loadLibrary("gsrunner_direct");
    }

    static final String ACTION_SET_SURFACE = "com.nun5.recomp.gs.SET_SURFACE";
    static final String ACTION_CLEAR_SURFACE = "com.nun5.recomp.gs.CLEAR_SURFACE";
    static final String EXTRA_SURFACE = "surface";
    static final String EXTRA_WIDTH = "width";
    static final String EXTRA_HEIGHT = "height";

    private static native void nativeInit(String socketPath, String logPath);
    private static native void nativeSetSurface(Surface surface, int width, int height);
    private static native void nativeShutdown();
    private final IBinder binder = new Binder();

    @Override
    public void onCreate() {
        super.onCreate();
        // Ensure the ARMSX2 data directories exist even if the service starts
        // before MainActivity finishes preparing them.
        new java.io.File(getFilesDir(), "armsx2_data/ARMSX2/inis").mkdirs();
        new java.io.File(getFilesDir(), "armsx2_data/ARMSX2/cache").mkdirs();
        String sock = getFilesDir().getAbsolutePath() + "/gs_backend.sock";
        String log = getFilesDir().getAbsolutePath() + "/gsrunner.log";
        nativeInit(sock, log);
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent != null) {
            final String action = intent.getAction();
            if (ACTION_CLEAR_SURFACE.equals(action)) {
                nativeSetSurface(null, 0, 0);
            } else if (ACTION_SET_SURFACE.equals(action)) {
                Surface surface = null;
                if (Build.VERSION.SDK_INT >= 33)
                    surface = intent.getParcelableExtra(EXTRA_SURFACE, Surface.class);
                else {
                    @SuppressWarnings("deprecation")
                    Surface s = intent.getParcelableExtra(EXTRA_SURFACE);
                    surface = s;
                }
                if (surface != null && surface.isValid())
                    nativeSetSurface(surface, intent.getIntExtra(EXTRA_WIDTH, 0), intent.getIntExtra(EXTRA_HEIGHT, 0));
            }
        }
        return START_STICKY;
    }

    @Override
    public void onDestroy() {
        nativeShutdown();
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return binder;
    }
}
