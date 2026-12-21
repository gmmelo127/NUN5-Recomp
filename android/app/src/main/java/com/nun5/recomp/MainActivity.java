package com.nun5.recomp;

import android.app.AlertDialog;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.ServiceConnection;
import android.content.SharedPreferences;
import android.content.res.AssetManager;
import android.database.Cursor;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.hardware.input.InputManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.PowerManager;
import android.os.SystemClock;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.provider.OpenableColumns;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.PixelCopy;
import android.view.Choreographer;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.RelativeLayout;
import android.widget.Toast;

import org.libsdl.app.SDLActivity;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * Game Activity (processo :game). O backend GPL GSdx roda no processo :gs e
 * apresenta direto na SurfaceView; o runtime MIT não carrega a lib GPL.
 */
public class MainActivity extends SDLActivity implements MenuHost {
    private PerfOverlayView perfView;
    private TouchControlsView touchControls;
    private RecompMenuView recompMenu;
    private SurfaceHolder.Callback gsSurfaceCallback;
    private ServiceConnection gsConnection;
    private boolean gsBound = false;
    private Surface lastSentSurface;
    private int lastSentSurfaceW = 0, lastSentSurfaceH = 0;
    private boolean gsSurfaceCleared = false;
    private volatile boolean nativeReady = false;
    private volatile boolean settingsApplied = false;
    private PowerManager powerManager;
    private Vibrator vibrator;
    private static final int REQ_PICK_JP_ISO = 4415;
    private static final long GAME_HANG_MS = 8000L;
    private static final Pattern PERF_FPS = Pattern.compile("FPS ([0-9.]+) / ([0-9.]+)");
    private static final Pattern PERF_FRAME = Pattern.compile("Frame ([0-9.]+) ms");
    private final Handler perfHandler = new Handler(Looper.getMainLooper());
    private UiHangGuard uiHangGuard;
    private InputManager inputManager;
    private GamepadManager gamepadManager;
    private GamepadUiInput uiInput;
    private boolean gamepadConnected = false;
    private final InputManager.InputDeviceListener inputDeviceListener =
            new InputManager.InputDeviceListener() {
                @Override public void onInputDeviceAdded(int deviceId) { updateGamepadState(); }
                @Override public void onInputDeviceRemoved(int deviceId) { updateGamepadState(); }
                @Override public void onInputDeviceChanged(int deviceId) { updateGamepadState(); }
            };
    private volatile long lastPerfChangeMs = 0L;
    private volatile boolean gameHangReported = false;
    private volatile boolean appResumed = false;
    private String lastPerfRaw = "";
    private DiagnosticsLogger.PendingFailure pendingFailure;
    private boolean sessionEnded = false;
    private static boolean processSessionStarted = false;
    static volatile boolean gameActivityAlive = false;
    private final Runnable resumeGameRunnable = new Runnable() {
        @Override public void run() {
            if (!appResumed) return;
            try { nativeSetAppPaused(false); } catch (Throwable ignored) {}
        }
    };

    private final Runnable perfPoll = new Runnable() {
        @Override public void run() {
            try {
                final long now = SystemClock.uptimeMillis();
                String raw = null;
                String overlay = null;
                try { raw = nativePerfText(); } catch (Throwable ignored) {}
                try { overlay = nativePerf(); } catch (Throwable ignored) {}
                final boolean menuOpen = recompMenu != null && recompMenu.isOpen();
                if (appResumed && DiagnosticsLogger.hasPendingFailureMarker(getApplicationContext())) {
                    showPendingFailureIfNeeded();
                }
                int target = targetFps();
                if (raw != null && !raw.isEmpty()) {
                    if (!nativeReady) {
                        nativeReady = true;
                        lastPerfChangeMs = now;
                        if (!settingsApplied) {
                            settingsApplied = true;
                            applyMenuSettings();
                        }
                        target = targetFps();
                    }
                    if (!menuOpen && appResumed) {
                        if (!raw.equals(lastPerfRaw)) {
                            lastPerfRaw = raw;
                            lastPerfChangeMs = now;
                            double renderFps = 0.0, logicFps = 0.0, frameMs = 0.0;
                            Matcher mf = PERF_FPS.matcher(raw);
                            if (mf.find()) {
                                try {
                                    renderFps = Double.parseDouble(mf.group(1));
                                    logicFps = Double.parseDouble(mf.group(2));
                                } catch (Throwable ignored) {}
                            }
                            Matcher mfr = PERF_FRAME.matcher(raw);
                            if (mfr.find()) {
                                try { frameMs = Double.parseDouble(mfr.group(1)); } catch (Throwable ignored) {}
                            }
                            if (renderFps > 0.0) {
                                DiagnosticsLogger.recordFpsSample(getApplicationContext(), raw,
                                        renderFps, logicFps, frameMs, target);
                            }
                            if (gameHangReported) {
                                gameHangReported = false;
                                DiagnosticsLogger.recoverHang(getApplicationContext(),
                                        "Jogo travou: sem atualização de quadros",
                                        "Jogo voltou a renderizar");
                            }
                        }
                        if (lastPerfChangeMs == 0L) lastPerfChangeMs = now;
                        if (now - lastPerfChangeMs > GAME_HANG_MS && !gameHangReported) {
                            gameHangReported = true;
                            String summary = DiagnosticsLogger.lastPerformanceSummary();
                            DiagnosticsLogger.reportHang(getApplicationContext(),
                                    "Jogo travou: sem atualização de quadros",
                                    "há " + ((now - lastPerfChangeMs) / 1000L) + " s"
                                            + (summary.isEmpty() ? "" : " | " + summary));
                            showPendingFailureIfNeeded();
                        }
                    } else {
                        lastPerfChangeMs = now;
                        if (gameHangReported) {
                            gameHangReported = false;
                            DiagnosticsLogger.recoverHang(getApplicationContext(),
                                    "Jogo travou: sem atualização de quadros",
                                    "Jogo pausado/menu aberto");
                        }
                    }
                    if (perfView != null) {
                        StringBuilder extra = new StringBuilder();
                        if (powerManager != null) {
                            if (powerManager.isPowerSaveMode())
                                extra.append("Economia de bateria");
                            int thermal = powerManager.getCurrentThermalStatus();
                            if (thermal >= PowerManager.THERMAL_STATUS_MODERATE) {
                                if (extra.length() > 0) extra.append(" · ");
                                extra.append("Térmico ").append(thermal);
                            }
                        }
                        perfView.setData(overlay, extra.toString(), target);
                    }
                } else {
                    if (menuOpen || !appResumed) lastPerfChangeMs = now;
                    if (perfView != null) perfView.setData(null, null, target);
                }
            } catch (Throwable ignored) {}
            perfHandler.postDelayed(this, 300);
        }
    };

    private int targetFps() {
        try {
            SharedPreferences p = getSharedPreferences(RecompMenuView.PREFS, 0);
            if (p.getBoolean("retime", false)) return 60;
            int fps = p.getInt("fps", 30);
            return fps > 0 ? fps : 30;
        } catch (Throwable ignored) {
            return 30;
        }
    }

    private static native String nativePerf();
    private static native String nativePerfText();
    private static native void nativeVirtualPad(int buttons, int lx, int ly, int rx, int ry);
    static native void nativeSetMenuPaused(boolean paused);
    private static native void nativeSetAppPaused(boolean paused);
    static native void nativeApplyVideo(int upscale, int filter, int aniso);
    static native void nativeApplyAspect(String mode);
    static native void nativeApplyFpsMode(boolean retime60);
    static native int nativeMaxUpscale();
    static native void nativeSetScreenSize(int width, int height);
    static native void nativeSaveState();
    static native void nativeLoadState();
    private static native void nativeSaveStateTo(String path);
    private static native void nativeLoadStateFrom(String path);
    static native void nativeExitGame();
    private static native void nativeApplyFps(int fps);
    private static native void nativeSetVolume(int percent);
    private static native void nativeVsync(long frameTimeNanos);

    void setVirtualPadState(int buttons, int lx, int ly, int rx, int ry) {
        try { nativeVirtualPad(buttons, lx, ly, rx, ry); } catch (Throwable ignored) {}
    }

    private Choreographer vsyncChoreographer;
    private boolean vsyncRunning;
    private final Choreographer.FrameCallback vsyncCallback = new Choreographer.FrameCallback() {
        @Override public void doFrame(long frameTimeNanos) {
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
        perfView = new PerfOverlayView(this);
        RelativeLayout.LayoutParams params = new RelativeLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        params.addRule(RelativeLayout.ALIGN_PARENT_TOP);
        params.addRule(RelativeLayout.CENTER_HORIZONTAL);
        mLayout.addView(perfView, params);
    }

    private void setupTouchControls() {
        if (mLayout == null) return;
        touchControls = new TouchControlsView(this);
        RelativeLayout.LayoutParams params = new RelativeLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT);
        mLayout.addView(touchControls, params);
    }

    private void setupRecompMenu() {
        if (mLayout == null) return;
        recompMenu = new RecompMenuView(this, this);
        mLayout.addView(recompMenu, new RelativeLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
    }

    private void setupGsService() {
        try {
            Intent serviceIntent = new Intent(this, GsService.class);
            startService(serviceIntent);
            if (gsConnection == null) {
                gsConnection = new ServiceConnection() {
                    @Override public void onServiceConnected(ComponentName name, IBinder service) {
                        gsBound = true;
                        if (mSurface != null) sendSurfaceToGs(mSurface.getHolder());
                    }
                    @Override public void onServiceDisconnected(ComponentName name) { gsBound = false; }
                };
                bindService(serviceIntent, gsConnection, Context.BIND_AUTO_CREATE);
            }
        } catch (Throwable ignored) {}
        if (mSurface == null) return;
        gsSurfaceCallback = new SurfaceHolder.Callback() {
            @Override public void surfaceCreated(SurfaceHolder holder) {
                sendSurfaceToGs(holder);
                if (appResumed) scheduleResumeGame();
            }
            @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
                sendSurfaceToGs(holder);
                if (appResumed) scheduleResumeGame();
            }
            @Override public void surfaceDestroyed(SurfaceHolder holder) {
                try { nativeSetAppPaused(true); } catch (Throwable ignored) {}
                clearGsSurface();
            }
        };
        mSurface.getHolder().addCallback(gsSurfaceCallback);
    }

    private void sendSurfaceToGs(SurfaceHolder holder) {
        try {
            Surface surface = holder != null ? holder.getSurface() : null;
            if (surface == null || !surface.isValid()) return;
            int w = holder.getSurfaceFrame().width();
            int h = holder.getSurfaceFrame().height();
            if (w <= 0) w = mSurface != null ? mSurface.getWidth() : 0;
            if (h <= 0) h = mSurface != null ? mSurface.getHeight() : 0;
            // Deduplicate resume/surface callbacks for the same drawable: each
            // set_surface can recreate the GS Vulkan swapchain, and repeated
            // recreations on Adreno abort/hang.
            if (!gsSurfaceCleared && surface == lastSentSurface
                    && w == lastSentSurfaceW && h == lastSentSurfaceH) return;
            lastSentSurface = surface;
            lastSentSurfaceW = w;
            lastSentSurfaceH = h;
            gsSurfaceCleared = false;
            Intent i = new Intent(this, GsService.class);
            i.setAction(GsService.ACTION_SET_SURFACE);
            i.putExtra(GsService.EXTRA_SURFACE, surface);
            i.putExtra(GsService.EXTRA_WIDTH, w);
            i.putExtra(GsService.EXTRA_HEIGHT, h);
            startService(i);
        } catch (Throwable ignored) {}
    }

    private void clearGsSurface() {
        if (gsSurfaceCleared) return;
        gsSurfaceCleared = true;
        lastSentSurface = null;
        lastSentSurfaceW = lastSentSurfaceH = 0;
        try {
            Intent i = new Intent(this, GsService.class);
            i.setAction(GsService.ACTION_CLEAR_SURFACE);
            startService(i);
        } catch (Throwable ignored) {}
    }

    private boolean handleUiGamepadAction(int action) {
        if (recompMenu != null && recompMenu.isOpen())
            return recompMenu.handleGamepadAction(action);
        if (action == GamepadUiInput.ACTION_MENU) {
            openRecompMenu();
            if (recompMenu != null) recompMenu.focusForGamepad();
            return true;
        }
        return false;
    }

    public void openRecompMenu() {
        if (recompMenu == null) return;
        if (touchControls != null) touchControls.releaseInputs();
        if (gamepadManager != null) gamepadManager.clearAll();
        try { nativeSetMenuPaused(true); } catch (Throwable ignored) {}
        recompMenu.open();
    }

    // ---- MenuHost ----
    @Override public boolean isInGame() { return true; }
    @Override public int maxScreenUpscaleForMenu() {
        try { return nativeMaxUpscale(); } catch (Throwable ignored) { return 0; }
    }
    @Override public void saveState() {
        closeRecompMenu();
        File dir = GameStorage.getStatesDir(this);
        if (!dir.isDirectory()) dir.mkdirs();
        saveStateToFile(new File(dir, "naruto.ps2"), "Estado rápido salvo");
    }
    @Override public void loadState() {
        File f = new File(GameStorage.getStatesDir(this), "naruto.ps2");
        loadStateFromFile(f);
    }
    @Override public void openSaveStates() {
        SaveStatesDialog.show(this, true, new SaveStatesDialog.Listener() {
            @Override public void onSaveNew() { saveNewStateSlot(); }
            @Override public void onLoad(File stateFile) { loadStateFromFile(stateFile); }
        });
    }

    private void saveNewStateSlot() {
        closeRecompMenu();
        File dir = GameStorage.getStatesDir(this);
        if (!dir.isDirectory()) dir.mkdirs();
        String stamp = new SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(new Date());
        File f = new File(dir, "estado_" + stamp + ".ps2");
        int n = 1;
        while (f.exists()) f = new File(dir, "estado_" + stamp + "_" + (n++) + ".ps2");
        saveStateToFile(f, "Estado salvo: " + f.getName());
    }

    private void saveStateToFile(File stateFile, String toast) {
        try {
            File parent = stateFile.getParentFile();
            if (parent != null && !parent.isDirectory()) parent.mkdirs();
            nativeSaveStateTo(stateFile.getAbsolutePath());
            captureStateThumbnail(stateFile);
            if (toast != null) Toast.makeText(this, toast, Toast.LENGTH_SHORT).show();
            DiagnosticsLogger.appendEvent(this, "STATE", "Save state -> " + stateFile.getName());
        } catch (Throwable t) {
            Toast.makeText(this, "Não foi possível salvar o estado.", Toast.LENGTH_SHORT).show();
        }
    }

    private void loadStateFromFile(File stateFile) {
        if (stateFile == null || !stateFile.isFile()) {
            Toast.makeText(this, "Estado não encontrado.", Toast.LENGTH_SHORT).show();
            return;
        }
        closeRecompMenu();
        try {
            nativeLoadStateFrom(stateFile.getAbsolutePath());
            Toast.makeText(this, "Carregando estado...", Toast.LENGTH_SHORT).show();
            DiagnosticsLogger.appendEvent(this, "STATE", "Load state <- " + stateFile.getName());
        } catch (Throwable t) {
            Toast.makeText(this, "Não foi possível carregar o estado.", Toast.LENGTH_SHORT).show();
        }
    }

    private void captureStateThumbnail(final File stateFile) {
        final File thumbFile = GameStorage.getStateThumbnailFile(this, stateFile);
        final File dir = thumbFile.getParentFile();
        if (dir != null && !dir.isDirectory()) dir.mkdirs();
        if (mSurface != null && mSurface.getWidth() > 0 && mSurface.getHeight() > 0) {
            try {
                final Bitmap full = Bitmap.createBitmap(mSurface.getWidth(), mSurface.getHeight(),
                        Bitmap.Config.ARGB_8888);
                PixelCopy.request(mSurface, full, result -> {
                    if (result == PixelCopy.SUCCESS) {
                        saveThumbnailFromBitmap(full, thumbFile);
                    } else {
                        try { full.recycle(); } catch (Throwable ignored) {}
                        saveFallbackThumbnail(thumbFile);
                    }
                }, new Handler(Looper.getMainLooper()));
                return;
            } catch (Throwable ignored) {}
        }
        saveFallbackThumbnail(thumbFile);
    }

    private void saveThumbnailFromBitmap(Bitmap src, File thumbFile) {
        if (src == null) return;
        final Bitmap out = Bitmap.createBitmap(240, 135, Bitmap.Config.ARGB_8888);
        Canvas c = new Canvas(out);
        Paint p = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
        int sw = src.getWidth(), sh = src.getHeight();
        float srcAspect = sw / (float) Math.max(1, sh);
        float dstAspect = 240f / 135f;
        Rect sr;
        if (srcAspect > dstAspect) {
            int cw = Math.round(sh * dstAspect);
            int x = Math.max(0, (sw - cw) / 2);
            sr = new Rect(x, 0, Math.min(sw, x + cw), sh);
        } else {
            int ch = Math.round(sw / dstAspect);
            int y = Math.max(0, (sh - ch) / 2);
            sr = new Rect(0, y, sw, Math.min(sh, y + ch));
        }
        c.drawBitmap(src, sr, new Rect(0, 0, 240, 135), p);
        try { src.recycle(); } catch (Throwable ignored) {}
        new Thread(() -> {
            FileOutputStream fos = null;
            try {
                File tmp = new File(thumbFile.getParentFile(), thumbFile.getName() + ".tmp");
                fos = new FileOutputStream(tmp);
                out.compress(Bitmap.CompressFormat.JPEG, 82, fos);
                fos.flush();
                try { fos.getFD().sync(); } catch (Throwable ignored) {}
                fos.close();
                fos = null;
                if (tmp.renameTo(thumbFile)) {
                    // ok
                } else {
                    try (FileOutputStream direct = new FileOutputStream(thumbFile)) {
                        out.compress(Bitmap.CompressFormat.JPEG, 82, direct);
                    }
                    tmp.delete();
                }
            } catch (Throwable ignored) {
            } finally {
                if (fos != null) try { fos.close(); } catch (Throwable ignored) {}
                try { out.recycle(); } catch (Throwable ignored) {}
            }
        }, "state-thumb").start();
    }

    private void saveFallbackThumbnail(final File thumbFile) {
        try {
            Bitmap bmp = Bitmap.createBitmap(240, 135, Bitmap.Config.ARGB_8888);
            Canvas c = new Canvas(bmp);
            Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
            p.setShader(new LinearGradient(0, 0, 240, 135, 0xFF263144, 0xFF10141C, Shader.TileMode.CLAMP));
            c.drawRect(0, 0, 240, 135, p);
            p.setShader(null);
            p.setColor(0xCCFFFFFF);
            p.setTextSize(22f);
            p.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
            p.setTextAlign(Paint.Align.CENTER);
            Paint.FontMetrics fm = p.getFontMetrics();
            c.drawText("NUN Recomp", 120f, 60f - (fm.ascent + fm.descent) * 0.5f, p);
            p.setTextSize(14f);
            c.drawText("State salvo", 120f, 92f - (fm.ascent + fm.descent) * 0.5f, p);
            new Thread(() -> {
                try (FileOutputStream fos = new FileOutputStream(thumbFile)) {
                    bmp.compress(Bitmap.CompressFormat.JPEG, 82, fos);
                } catch (Throwable ignored) {}
                try { bmp.recycle(); } catch (Throwable ignored) {}
            }, "state-thumb-fallback").start();
        } catch (Throwable ignored) {}
    }

    private void updateGamepadState() {
        boolean connected = false;
        try {
            if (inputManager == null) inputManager = (InputManager) getSystemService(Context.INPUT_SERVICE);
            if (inputManager != null) {
                for (int id : inputManager.getInputDeviceIds()) {
                    InputDevice dev = inputManager.getInputDevice(id);
                    if (dev == null || dev.isVirtual()) continue;
                    int sources = dev.getSources();
                    if ((sources & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                            || (sources & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK) {
                        connected = true;
                        break;
                    }
                }
            }
        } catch (Throwable ignored) {}
        if (connected != gamepadConnected) {
            gamepadConnected = connected;
            if (connected) {
                try {
                    SharedPreferences p = getSharedPreferences(RecompMenuView.PREFS, 0);
                    if (p.getBoolean("touch_controls", false)) {
                        // A newly connected controller hides the on-screen pad by
                        // default; the player can re-enable it in Recomp Settings.
                        p.edit().putBoolean("touch_controls", false).apply();
                        GameSettingsIni.writeFromPrefs(getApplicationContext(), p);
                    }
                } catch (Throwable ignored) {}
            }
            DiagnosticsLogger.appendEvent(this, "INPUT",
                    connected ? "Controle USB/Bluetooth conectado" : "Controle USB/Bluetooth desconectado");
        }
        if (touchControls != null) touchControls.setGamepadConnected(connected);
        if (gamepadManager != null) gamepadManager.refreshDevices();
        if (recompMenu != null && recompMenu.isOpen()) recompMenu.redrawAfterExternalChange();
    }
    @Override public void toggleTouchEditing() {
        if (touchControls != null) touchControls.toggleEditing();
    }
    @Override public boolean isTouchEditing() {
        return touchControls != null && touchControls.isEditing();
    }
    @Override public void selectGamepad(int player) {
        GamepadSettingsDialog.showDeviceChooser(this, this, player,
                () -> { if (recompMenu != null) recompMenu.redrawAfterExternalChange(); });
    }
    @Override public void remapGamepad(int player) {
        GamepadSettingsDialog.showRemapDialog(this, this, player,
                () -> { if (recompMenu != null) recompMenu.redrawAfterExternalChange(); });
    }
    @Override public void closeRecompMenu() {
        if (recompMenu != null) recompMenu.close();
        try { nativeSetMenuPaused(false); } catch (Throwable ignored) {}
        if (gamepadManager != null) gamepadManager.reloadSettings();
        if (uiInput != null) uiInput.reset();
        if (touchControls != null) {
            SharedPreferences p = getSharedPreferences(RecompMenuView.PREFS, 0);
            touchControls.setAlpha(p.getFloat("touch_alpha", 1.0f));
            touchControls.refreshSettings();
        }
    }

    /** TouchControlsView calls this on a button press (master vibration pref). */
    void vibrateFor(String key) {
        try {
            SharedPreferences p = getSharedPreferences(RecompMenuView.PREFS, MODE_PRIVATE);
            if (!p.getBoolean("vibration", true)) return;
            if (vibrator == null) vibrator = (Vibrator) getSystemService(Context.VIBRATOR_SERVICE);
            if (vibrator != null && vibrator.hasVibrator()) {
                vibrator.vibrate(VibrationEffect.createOneShot(22, 150));
            }
        } catch (Throwable ignored) {}
    }
    @Override public void applyMenuSettings() {
        SharedPreferences p = getSharedPreferences(RecompMenuView.PREFS, MODE_PRIVATE);
        // game_settings.ini in Documents/NUN Recomp is the source of truth.
        GameSettingsIni.applyToPrefs(this, p);
        if (gamepadManager != null) gamepadManager.reloadSettings();
        int upscale = p.getInt("upscale", 0);
        int filter = p.getInt("filter", 1);
        int aniso = p.getInt("aniso", 0);
        boolean retime = p.getBoolean("retime", false);
        String aspect = p.getString("aspect", "Auto");
        try {
            nativeApplyVideo(upscale, filter, aniso);
            nativeApplyAspect(aspect);
            nativeApplyFpsMode(retime);
            nativeApplyFps(Math.max(1, Math.min(240, p.getInt("fps", 30))));
            nativeSetVolume(Math.max(0, Math.min(100, p.getInt("volume", 100))));
        } catch (Throwable ignored) {}
        if (touchControls != null) {
            touchControls.setAlpha(p.getFloat("touch_alpha", 1.0f));
            touchControls.refreshSettings();
        }
        if (perfView != null) perfView.setMode(p.getInt("perf_mode", PerfOverlayView.MODE_FULL));
        boolean keepOn = p.getBoolean("keep_screen_on", true);
        if (keepOn) getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        else getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
    }
    @Override public void clearDeviceCache() {
        long freed = CacheUtils.clearAppCache(this);
        Toast.makeText(this, String.format(java.util.Locale.US, "Cache limpo (%.1f MB)", freed / (1024.0 * 1024.0)),
                Toast.LENGTH_SHORT).show();
    }
    private void endSession(String how) {
        if (sessionEnded) return;
        sessionEnded = true;
        processSessionStarted = false;
        DiagnosticsLogger.endGameSession(getApplicationContext(), how);
    }

    private void showPendingFailureIfNeeded() {
        if (isFinishing()) return;
        DiagnosticsLogger.PendingFailure f = pendingFailure;
        pendingFailure = null;
        if (f == null) f = DiagnosticsLogger.takeFailureMarker(getApplicationContext());
        if (f == null) return;
        try {
            StringBuilder msg = new StringBuilder();
            msg.append(f.reason == null ? "Falha desconhecida." : f.reason);
            if (f.tail != null && !f.tail.isEmpty()) {
                msg.append("\n\nÚltimos eventos registrados:\n").append(f.tail);
            }
            msg.append("\n\nLog completo: Documents/NUN Recomp/recomp/")
                    .append(DiagnosticsLogger.LOG_NAME);
            new AlertDialog.Builder(this)
                    .setTitle("Falha anterior no jogo")
                    .setMessage(msg.toString())
                    .setPositiveButton("OK", null)
                    .show();
        } catch (Throwable ignored) {}
    }

    private void scheduleResumeGame() {
        perfHandler.removeCallbacks(resumeGameRunnable);
        perfHandler.postDelayed(resumeGameRunnable, 180L);
    }

    @Override public void closeGame() {
        try { nativeSetMenuPaused(false); } catch (Throwable ignored) {}
        gameActivityAlive = false;
        endSession("Fechar jogo");
        shutdownGsService();
        finish();
        try { nativeExitGame(); } catch (Throwable ignored) {}
    }
    @Override public void addIso() {}
    @Override public void addJapaneseIso() {
        if (!GameStorage.isGameReady(this)) {
            Toast.makeText(this, "Adicione a ISO do jogo primeiro.", Toast.LENGTH_LONG).show();
            return;
        }
        closeRecompMenu();
        try {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
            i.addCategory(Intent.CATEGORY_OPENABLE);
            i.setType("*/*");
            i.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, false);
            startActivityForResult(i, REQ_PICK_JP_ISO);
        } catch (Throwable t) {
            Toast.makeText(this, "Não foi possível abrir o seletor de arquivos.", Toast.LENGTH_SHORT).show();
        }
    }
    @Override public boolean hasNtscOverlay() { return GameStorage.hasNtscOverlay(this); }
    @Override public boolean hasGame() { return true; }
    @Override public void deleteGame() {
        new AlertDialog.Builder(this)
                .setTitle("Apagar jogo")
                .setMessage("Remover a ISO e os arquivos preparados do jogo? O jogo será fechado e voltará à lista. Saves, save states e memory card serão mantidos.")
                .setNegativeButton("Cancelar", null)
                .setPositiveButton("Apagar", (d, w) -> {
                    try {
                        new File(GameStorage.getGameDir(MainActivity.this), ".delete_game_requested").createNewFile();
                    } catch (Throwable ignored) {
                    }
                    closeGame();
                })
                .show();
    }
    @Override public void importPs2Save() {
        closeRecompMenu();
        try {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
            i.addCategory(Intent.CATEGORY_OPENABLE);
            i.setType("*/*");
            i.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
            startActivityForResult(i, REQ_IMPORT_PS2_SAVE);
        } catch (Throwable t) {
            Toast.makeText(this, "Não foi possível abrir o seletor de arquivos", Toast.LENGTH_SHORT).show();
        }
    }

    private static final int REQ_IMPORT_PS2_SAVE = 4412;

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQ_PICK_JP_ISO && resultCode == RESULT_OK && data != null) {
            Uri uri = data.getData();
            if (uri != null) NtscCcsRunner.confirmAndRun(this, uri, null);
            return;
        }
        if (requestCode != REQ_IMPORT_PS2_SAVE || resultCode != RESULT_OK || data == null) return;
        final java.util.ArrayList<Uri> uris = new java.util.ArrayList<>();
        if (data.getClipData() != null) {
            for (int i = 0; i < data.getClipData().getItemCount(); ++i)
                uris.add(data.getClipData().getItemAt(i).getUri());
        } else if (data.getData() != null) uris.add(data.getData());
        if (uris.isEmpty()) return;
        Toast.makeText(this, "Importando save...", Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            int cards = 0, states = 0, rejected = 0;
            File dir = GameStorage.getGameDir(this);
            if (dir != null) dir.mkdirs();
            File statesDir = new File(dir, "states");
            statesDir.mkdirs();
            for (Uri uri : uris) {
                String name = "save";
                long size = -1;
                Cursor c = null;
                try {
                    c = getContentResolver().query(uri, new String[]{OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE}, null, null, null);
                    if (c != null && c.moveToFirst()) {
                        int ni = c.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                        int si = c.getColumnIndex(OpenableColumns.SIZE);
                        if (ni >= 0) name = c.getString(ni);
                        if (si >= 0 && !c.isNull(si)) size = c.getLong(si);
                    }
                } catch (Throwable ignored) {
                } finally { if (c != null) c.close(); }
                if (name == null || name.isEmpty()) name = "save";
                name = new File(name).getName();
                String lower = name.toLowerCase();
                File tmp = new File(dir, ".ps2save.import");
                boolean copied = false;
                try (InputStream in = getContentResolver().openInputStream(uri);
                     FileOutputStream out = new FileOutputStream(tmp)) {
                    if (in == null) throw new IOException("stream");
                    byte[] buf = new byte[1 << 20];
                    int n;
                    long total = 0;
                    while ((n = in.read(buf)) > 0) { out.write(buf, 0, n); total += n; }
                    out.getFD().sync();
                    if (size < 0) size = total;
                    copied = true;
                } catch (Throwable ignored) {
                    tmp.delete();
                }
                if (!copied) { ++rejected; continue; }
                // Standard PS2 Memory Card ~8 MB; project save state ~20+ MB (.ps2).
                if (size >= 4L * 1024 * 1024 && size <= 16L * 1024 * 1024 && !lower.endsWith(".p2s")) {
                    File dst = new File(dir, "memcard.ps2");
                    if (dst.exists()) dst.delete();
                    if (tmp.renameTo(dst)) ++cards; else { tmp.delete(); ++rejected; }
                } else if (size >= 20L * 1024 * 1024 && (lower.endsWith(".ps2") || name.isEmpty())) {
                    File dst = new File(statesDir, "naruto.ps2");
                    if (dst.exists()) dst.delete();
                    if (tmp.renameTo(dst)) ++states; else { tmp.delete(); ++rejected; }
                } else {
                    tmp.delete();
                    ++rejected;
                }
            }
            final int fc = cards, fs = states, fr = rejected;
            runOnUiThread(() -> {
                String msg;
                if (fc > 0 && fs > 0) msg = "Memory Card e save state importados";
                else if (fc > 0) msg = "Memory Card importado. Feche e abra o jogo para usar.";
                else if (fs > 0) msg = "Save state importado. Use Carregar estado no menu.";
                else msg = "Arquivo incompatível. Use Memory Card PS2 (8 MB) ou save state do projeto.";
                if (fr > 0 && (fc + fs) > 0) msg += " (" + fr + " ignorado(s))";
                Toast.makeText(this, msg, Toast.LENGTH_LONG).show();
            });
        }).start();
    }

    private void ensureGsdxResources() {
        // GSdx stores its settings/data under XDG_CONFIG_HOME/ARMSX2 and expects
        // both the data root and its "inis" subdirectory to already exist. On a
        // fresh install the parent may not exist yet; the ARMSX2 startup fails
        // with ENOENT and the runtime silently falls back to the software GS
        // (very low FPS and no GPU usage). Create the full tree up front.
        File dataRoot = new File(getFilesDir(), "armsx2_data/ARMSX2");
        new File(dataRoot, "inis").mkdirs();
        new File(getFilesDir(), "armsx2_data/ARMSX2/cache").mkdirs();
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
        } catch (IOException ignored) {}
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        gameActivityAlive = true;
        DiagnosticsLogger.installCrashGuard(this, "jogo");
        if (!processSessionStarted) {
            pendingFailure = DiagnosticsLogger.takePendingFailure(this);
            DiagnosticsLogger.beginGameSession(this);
            processSessionStarted = true;
            sessionEnded = false;
        }
        uiHangGuard = new UiHangGuard(this, "jogo");
        try {
            android.system.Os.setenv("PS2_NATIVE_LIB_DIR",
                    getApplicationInfo().nativeLibraryDir, false);
        } catch (Throwable ignored) {
        }
        try {
            android.system.Os.setenv("PS2_PUBLIC_DATA_DIR",
                    GameStorage.getGameDir(this).getAbsolutePath(), false);
        } catch (Throwable ignored) {}
        powerManager = (PowerManager) getSystemService(Context.POWER_SERVICE);
        vibrator = (Vibrator) getSystemService(Context.VIBRATOR_SERVICE);
        ensureGsdxResources();
        // PRG payloads are extracted from the user's ISO on demand; the
        // on-device ARM64 recompiler consumes them (never packaged in the APK).
        PayloadExtractor.ensurePayloads(this);
        super.onCreate(savedInstanceState);
        pushPhysicalScreenSize();
        setupPerfOverlay();
        setupTouchControls();
        setupRecompMenu();
        setupGsService();
        try {
            inputManager = (InputManager) getSystemService(Context.INPUT_SERVICE);
            if (inputManager != null)
                inputManager.registerInputDeviceListener(inputDeviceListener,
                        new Handler(Looper.getMainLooper()));
        } catch (Throwable ignored) {}
        try { gamepadManager = new GamepadManager(this); } catch (Throwable ignored) {}
        uiInput = new GamepadUiInput(this::handleUiGamepadAction);
        updateGamepadState();
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
    }

    private void pushPhysicalScreenSize() {
        try {
            int w, h;
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                android.graphics.Rect b = getWindowManager().getMaximumWindowMetrics().getBounds();
                w = Math.max(1, b.width());
                h = Math.max(1, b.height());
            } else {
                android.util.DisplayMetrics dm = new android.util.DisplayMetrics();
                getWindowManager().getDefaultDisplay().getRealMetrics(dm);
                w = Math.max(1, dm.widthPixels);
                h = Math.max(1, dm.heightPixels);
            }
            nativeSetScreenSize(Math.max(w, h), Math.min(w, h));
        } catch (Throwable ignored) {
        }
    }

    private void requestFrameRate() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return;
        if (mSurface == null) return;
        Surface surface = mSurface.getHolder().getSurface();
        if (surface == null || !surface.isValid()) return;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            surface.setFrameRate(60.0f, Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                    Surface.CHANGE_FRAME_RATE_ALWAYS);
        } else {
            surface.setFrameRate(60.0f, Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE);
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        appResumed = true;
        try {
            SharedPreferences gp = getSharedPreferences(RecompMenuView.PREFS, 0);
            GameSettingsIni.applyToPrefs(this, gp);
            if (gamepadManager != null) gamepadManager.reloadSettings();
        } catch (Throwable ignored) {}
        lastPerfChangeMs = SystemClock.uptimeMillis();
        lastPerfRaw = "";
        if (uiHangGuard != null) uiHangGuard.start();
        showPendingFailureIfNeeded();
        updateGamepadState();
        pushPhysicalScreenSize();
        requestFrameRate();
        if (mSurface != null) mSurface.postDelayed(this::requestFrameRate, 500);
        perfHandler.removeCallbacks(perfPoll);
        perfHandler.post(perfPoll);
        startVsync();
        if (mSurface != null) sendSurfaceToGs(mSurface.getHolder());
        scheduleResumeGame();
        if (nativeReady && !settingsApplied) {
            settingsApplied = true;
            applyMenuSettings();
        }
    }

    @Override
    protected void onPause() {
        appResumed = false;
        if (isFinishing()) gameActivityAlive = false;
        if (gamepadManager != null) gamepadManager.clearAll();
        if (uiInput != null) uiInput.reset();
        perfHandler.removeCallbacks(resumeGameRunnable);
        try { nativeSetAppPaused(true); } catch (Throwable ignored) {}
        if (uiHangGuard != null) uiHangGuard.stop();
        if (recompMenu != null && recompMenu.isOpen()) closeRecompMenu();
        perfHandler.removeCallbacks(perfPoll);
        stopVsync();
        if (touchControls != null) touchControls.releaseInputs();
        clearGsSurface();
        super.onPause();
    }

    private void shutdownGsService() {
        if (gsBound && gsConnection != null) {
            try { unbindService(gsConnection); } catch (Throwable ignored) {}
            gsBound = false;
        }
        try { stopService(new Intent(this, GsService.class)); } catch (Throwable ignored) {}
    }

    @Override
    protected void onDestroy() {
        gameActivityAlive = false;
        if (gamepadManager != null) { try { gamepadManager.shutdown(); } catch (Throwable ignored) {} }
        perfHandler.removeCallbacks(perfPoll);
        perfHandler.removeCallbacks(resumeGameRunnable);
        if (uiHangGuard != null) uiHangGuard.destroy();
        try {
            if (inputManager != null) inputManager.unregisterInputDeviceListener(inputDeviceListener);
        } catch (Throwable ignored) {}
        if (isFinishing()) endSession("Activity encerrada");
        shutdownGsService();
        super.onDestroy();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) requestFrameRate();
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == GamepadSettingsDialog.REQ_BLUETOOTH_PERMISSIONS)
            GamepadSettingsDialog.onRequestPermissionsResult(requestCode, permissions, grantResults);
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        boolean gp = GamepadManager.isGamepadEvent(event);
        boolean menuOpen = recompMenu != null && recompMenu.isOpen();
        if (menuOpen) {
            if (uiInput != null) uiInput.handleKeyEvent(event, true);
            return true;
        }
        if (gp) {
            // Watches Select+Start even in gameplay; single game buttons fall through.
            if (uiInput != null && uiInput.handleKeyEvent(event, false)) return true;
            if (event.getKeyCode() == KeyEvent.KEYCODE_BACK) return super.dispatchKeyEvent(event);
            if (gamepadManager != null) gamepadManager.handleKeyEvent(event);
            return true;
        }
        if (uiInput != null && uiInput.handleKeyEvent(event, false)) return true;
        return super.dispatchKeyEvent(event);
    }

    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent event) {
        boolean menuOpen = recompMenu != null && recompMenu.isOpen();
        if (menuOpen) {
            if (GamepadManager.isGamepadMotion(event)) {
                if (uiInput != null) uiInput.handleGenericMotion(event, true);
                return true;
            }
            return super.dispatchGenericMotionEvent(event);
        }
        if (GamepadManager.isGamepadMotion(event)) {
            if (gamepadManager != null) gamepadManager.handleMotionEvent(event);
            return true;
        }
        return super.dispatchGenericMotionEvent(event);
    }
}
