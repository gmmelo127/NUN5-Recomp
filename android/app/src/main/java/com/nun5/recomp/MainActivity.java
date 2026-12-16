package com.nun5.recomp;

import android.content.Context;
import android.content.SharedPreferences;
import android.content.res.AssetManager;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.util.TypedValue;
import android.view.Choreographer;
import android.view.Gravity;
import android.view.Surface;
import android.view.View;
import android.view.ViewGroup;
import android.widget.RelativeLayout;
import android.widget.TextView;

import org.libsdl.app.SDLActivity;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;

/**
 * SDLActivity plus the Android frame-rate request.
 *
 * Android's adaptive refresh rate drops the panel to 10/24 Hz when an app
 * presents slowly; with a FIFO Vulkan swapchain each present then blocks for
 * that whole period, so the game stayed at ~10 fps. Ask SurfaceFlinger for a
 * fixed 60 Hz source as soon as the SDL surface exists.
 */
public class MainActivity extends SDLActivity {
    private TextView perfView;
    private TouchControlsView touchControls;
    private boolean perfEnabled = true;
    private PowerManager powerManager;
    private final Handler perfHandler = new Handler(Looper.getMainLooper());
    private final Runnable perfPoll = new Runnable() {
        @Override
        public void run() {
            if (perfView != null) {
                if (!perfEnabled) {
                    perfView.setVisibility(View.GONE);
                } else {
                    String text = null;
                    try {
                        text = nativePerf();
                    } catch (Throwable ignored) {
                    }
                    if (text == null || text.isEmpty()) {
                        perfView.setVisibility(View.GONE);
                    } else {
                        StringBuilder extra = new StringBuilder(text);
                        if (powerManager != null) {
                            if (powerManager.isPowerSaveMode())
                                extra.append("\nECONOMIA DE BATERIA");
                            int thermal = powerManager.getCurrentThermalStatus();
                            if (thermal >= PowerManager.THERMAL_STATUS_MODERATE)
                                extra.append("\nTERMICO ").append(thermal);
                        }
                        perfView.setText(extra);
                        perfView.setVisibility(View.VISIBLE);
                    }
                }
            }
            perfHandler.postDelayed(this, 300);
        }
    };

    /** Compact on-screen performance overlay; native side fills the text. */
    private static native String nativePerf();

    /** Virtual touch controls (buttons mask + 0..255 axes, 128 centered). */
    private static native void nativeVirtualPad(int buttons, int lx, int ly, int rx, int ry);

    void setVirtualPadState(int buttons, int lx, int ly, int rx, int ry) {
        try {
            nativeVirtualPad(buttons, lx, ly, rx, ry);
        } catch (Throwable ignored) {
        }
    }

    /** Called by TouchControlsView's FPS button; persists the preference. */
    void setPerfOverlayEnabled(boolean enabled) {
        perfEnabled = enabled;
        if (perfView != null) {
            if (!enabled) {
                perfView.setVisibility(View.GONE);
            } else if (perfView.getText() != null && perfView.getText().length() > 0) {
                perfView.setVisibility(View.VISIBLE);
            }
        }
    }

    /** Display vsync timestamps for the present pacer (CLOCK_MONOTONIC ns). */
    private static native void nativeVsync(long frameTimeNanos);

    private Choreographer vsyncChoreographer;
    private boolean vsyncRunning;
    private final Choreographer.FrameCallback vsyncCallback = new Choreographer.FrameCallback() {
        @Override
        public void doFrame(long frameTimeNanos) {
            nativeVsync(frameTimeNanos);
            if (vsyncRunning && vsyncChoreographer != null)
                vsyncChoreographer.postFrameCallback(this);
        }
    };

    private void startVsync() {
        if (vsyncRunning) return;
        if (vsyncChoreographer == null) vsyncChoreographer = Choreographer.getInstance();
        vsyncRunning = true;
        vsyncChoreographer.postFrameCallback(vsyncCallback);
    }

    private void stopVsync() {
        vsyncRunning = false;
        if (vsyncChoreographer != null) vsyncChoreographer.removeFrameCallback(vsyncCallback);
    }

    private void setupPerfOverlay() {
        if (mLayout == null) return;
        SharedPreferences prefs = getSharedPreferences("touch_overlay", MODE_PRIVATE);
        perfEnabled = prefs.getBoolean("perf_enabled", true);
        final float density = getResources().getDisplayMetrics().density;
        perfView = new TextView(this);
        perfView.setTypeface(Typeface.MONOSPACE);
        perfView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 10f);
        perfView.setTextColor(Color.WHITE);
        perfView.setShadowLayer(2f, 1f, 1f, Color.BLACK);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0x99000000);
        bg.setCornerRadius(6f * density);
        perfView.setBackground(bg);
        final int padX = Math.round(6f * density);
        final int padY = Math.round(3f * density);
        perfView.setPadding(padX, padY, padX, padY);
        perfView.setGravity(Gravity.START);
        perfView.setClickable(false);
        perfView.setFocusable(false);
        perfView.setFocusableInTouchMode(false);
        perfView.setVisibility(View.GONE);
        RelativeLayout.LayoutParams params = new RelativeLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        params.addRule(RelativeLayout.ALIGN_PARENT_TOP);
        params.addRule(RelativeLayout.ALIGN_PARENT_START);
        final int margin = Math.round(8f * density);
        params.setMargins(margin, margin, 0, 0);
        mLayout.addView(perfView, params);
    }

    /** Touch controls sit above the perf TextView and the SDL surface. */
    private void setupTouchControls() {
        if (mLayout == null) return;
        touchControls = new TouchControlsView(this);
        RelativeLayout.LayoutParams params = new RelativeLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT);
        mLayout.addView(touchControls, params);
    }

    /** Extract the ARMSX2 shader/font resources bundled in the APK into the
     *  app's private storage (the GSdx helper reads them from there). */
    private void ensureGsdxResources() {
        File root = new File(getFilesDir(), "armsx2/resources");
        File marker = new File(root, "shaders/vulkan/tfx.glsl");
        if (marker.exists()) return;
        copyAssetDir("armsx2/resources", root);
    }

    private void copyAssetDir(String assetPath, File dest) {
        AssetManager am = getAssets();
        try {
            String[] children = am.list(assetPath);
            if (children == null || children.length == 0) {
                File parent = dest.getParentFile();
                if (parent != null) parent.mkdirs();
                try (InputStream in = am.open(assetPath);
                     OutputStream out = new FileOutputStream(dest)) {
                    byte[] buf = new byte[16384];
                    int n;
                    while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
                }
                return;
            }
            dest.mkdirs();
            for (String c : children) copyAssetDir(assetPath + "/" + c, new File(dest, c));
        } catch (IOException ignored) {
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        // Path of the extracted native libraries. The GSdx helper
        // (libgsrunner.so) is launched from here by the native runtime.
        try {
            android.system.Os.setenv("PS2_NATIVE_LIB_DIR",
                    getApplicationInfo().nativeLibraryDir, false);
        } catch (Throwable ignored) {
        }
        powerManager = (PowerManager) getSystemService(Context.POWER_SERVICE);
        ensureGsdxResources();
        super.onCreate(savedInstanceState);
        setupPerfOverlay();
        setupTouchControls();
    }

    private void requestFrameRate() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return;
        if (mSurface == null) return;
        Surface surface = mSurface.getHolder().getSurface();
        if (surface == null || !surface.isValid()) return;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            surface.setFrameRate(60.0f,
                    Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                    Surface.CHANGE_FRAME_RATE_ALWAYS);
        } else {
            surface.setFrameRate(60.0f, Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE);
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        requestFrameRate();
        if (mSurface != null) mSurface.postDelayed(this::requestFrameRate, 500);
        perfHandler.removeCallbacks(perfPoll);
        perfHandler.post(perfPoll);
        startVsync();
    }

    @Override
    protected void onPause() {
        perfHandler.removeCallbacks(perfPoll);
        stopVsync();
        if (touchControls != null) touchControls.releaseInputs();
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        perfHandler.removeCallbacks(perfPoll);
        super.onDestroy();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) requestFrameRate();
    }
}
