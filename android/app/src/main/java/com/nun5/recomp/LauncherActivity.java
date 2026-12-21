package com.nun5.recomp;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.PowerManager;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

/** App entry point: shows the game library (or an empty add-ISO state) without launching the emulator. */
public class LauncherActivity extends Activity implements MenuHost, GameListView.Listener {
    private static final int REQ_IMPORT_SAVE = 4412;
    private static final int REQ_PICK_ISO = 4413;
    private static final int REQ_PICK_JP_ISO = 4414;

    private GameListView gameView;
    private RecompMenuView settingsView;
    private RecompileProgressView progressView;
    private boolean recompiling = false;
    private boolean storagePrompted = false;
    private boolean pendingPickAfterPermission = false;
    private boolean coverLoaded = false;
    private boolean coverLoading = false;
    private boolean deletionRunning = false;
    private boolean autoCompileTried = false;
    private PowerManager.WakeLock compileWakeLock;
    private UiHangGuard uiHangGuard;
    private FrameLayout rootContainer;
    private View welcomeOverlay;
    private Button welcomeStartButton;
    private GamepadUiInput uiInput;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        DiagnosticsLogger.installCrashGuard(this, "launcher");
        uiHangGuard = new UiHangGuard(this, "launcher");
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        FrameLayout root = new FrameLayout(this);
        gameView = new GameListView(this, this);
        gameView.setGameReady(GameStorage.isGameReady(this));
        root.addView(gameView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        settingsView = new RecompMenuView(this, this);
        root.addView(settingsView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        progressView = new RecompileProgressView(this, () -> {
            if (progressView != null) progressView.hide();
            applyKeepScreenOnFlag();
        });
        root.addView(progressView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        rootContainer = root;
        setContentView(root);
        uiInput = new GamepadUiInput(this::handleUiGamepadAction);
        if (GameStorage.isGameReady(this)) loadCoverIfNeeded();
    }

    private float dp(float v) {
        return v * getResources().getDisplayMetrics().density;
    }

    private TextView welcomeText(String text, float sp, int color, boolean bold, float bottomGap) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextSize(sp);
        tv.setTextColor(color);
        tv.setTypeface(Typeface.create("sans-serif", bold ? Typeface.BOLD : Typeface.NORMAL));
        tv.setLineSpacing(dp(3f), 1f);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = Math.round(dp(bottomGap));
        tv.setLayoutParams(lp);
        return tv;
    }

    private void showWelcomeScreen() {
        if (welcomeOverlay != null || rootContainer == null) return;
        final SharedPreferences prefs = getSharedPreferences(RecompMenuView.PREFS, MODE_PRIVATE);
        FrameLayout overlay = new FrameLayout(this);
        overlay.setBackgroundColor(0xF50B0E15);
        overlay.setClickable(true);

        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);
        LinearLayout column = new LinearLayout(this);
        column.setOrientation(LinearLayout.VERTICAL);
        column.setGravity(Gravity.CENTER_HORIZONTAL);
        int pad = Math.round(dp(24f));
        column.setPadding(pad, Math.round(dp(30f)), pad, Math.round(dp(30f)));

        TextView badge = welcomeText("NUN RECOMP", 14f, 0xFFFFB45E, true, 8f);
        badge.setGravity(Gravity.CENTER);
        column.addView(badge);

        TextView title = welcomeText("Bem-vindo ao NUN Recomp", 26f, 0xFFFFFFFF, true, 8f);
        title.setGravity(Gravity.CENTER);
        column.addView(title);

        TextView sub = welcomeText("Naruto Shippuden: Ultimate Ninja 5 no seu Android", 15f, 0xFFFFC078, false, 22f);
        sub.setGravity(Gravity.CENTER);
        column.addView(sub);

        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable cardBg = new GradientDrawable();
        cardBg.setCornerRadius(dp(20f));
        cardBg.setColor(0xEE1B202C);
        cardBg.setStroke(Math.round(dp(1.2f)), 0x40FFFFFF);
        card.setBackground(cardBg);
        int cpad = Math.round(dp(18f));
        card.setPadding(cpad, cpad, cpad, cpad);

        String[] lines = {
                "• Projeto feito de fã para fã, sem fins lucrativos e sem vínculo com os detentores dos direitos de Naruto.",
                "• Nenhum dado do jogo vem no aplicativo: você usa a sua própria ISO de Naruto Shippuden: Ultimate Ninja 5 (SLES-55605).",
                "• O app precisa de acesso aos arquivos para ler a ISO em Documents/NUN Recomp e salvar saves, estados e diagnósticos.",
                "• Na primeira execução o Android vai pedir a permissão de armazenamento. Na tela do sistema, habilite o acesso para o NUN Recomp.",
                "• O projeto usa IA como apoio no desenvolvimento. Não sou desenvolvedor, apenas um apaixonado por tecnologia aprendendo. — gmmelo"
        };
        for (String line : lines) {
            card.addView(welcomeText(line, 14.5f, 0xE6FFFFFF, false, 12f));
        }
        column.addView(card, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));

        Button start = new Button(this);
        welcomeStartButton = start;
        start.setText("COMEÇAR");
        start.setAllCaps(false);
        start.setTextSize(17f);
        start.setTextColor(0xFF201006);
        start.setTypeface(Typeface.create("sans-serif-black", Typeface.BOLD));
        GradientDrawable btnBg = new GradientDrawable(
                GradientDrawable.Orientation.TL_BR,
                new int[]{0xFFFFB45E, 0xFFD97A22});
        btnBg.setCornerRadius(dp(16f));
        start.setBackground(btnBg);
        start.setPadding(Math.round(dp(20f)), Math.round(dp(12f)),
                Math.round(dp(20f)), Math.round(dp(12f)));
        LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        blp.topMargin = Math.round(dp(22f));
        start.setLayoutParams(blp);
        start.setOnClickListener(v -> {
            prefs.edit().putBoolean("welcome_seen", true).apply();
            if (rootContainer != null && welcomeOverlay != null) {
                rootContainer.removeView(welcomeOverlay);
            }
            welcomeOverlay = null;
            hideSystemBars();
            showPermissionRationale();
        });
        column.addView(start);

        scroll.addView(column, new ScrollView.LayoutParams(
                ScrollView.LayoutParams.MATCH_PARENT, ScrollView.LayoutParams.WRAP_CONTENT));
        overlay.addView(scroll, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        welcomeOverlay = overlay;
        rootContainer.addView(overlay, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        overlay.bringToFront();
    }

    private void showPermissionRationale() {
        storagePrompted = true;
        if (GameStorage.hasAccess(this)) {
            if (GameStorage.ensureGameDir(this)) refreshGameState();
            return;
        }
        new AlertDialog.Builder(this)
                .setTitle("Permissão de armazenamento")
                .setMessage("O NUN Recomp precisa acessar os arquivos do aparelho para ler a ISO do jogo em Documents/NUN Recomp e salvar save states, memory card e diagnósticos.\n\nNa próxima tela do Android, conceda a permissão de arquivos/armazenamento para o NUN Recomp.")
                .setNegativeButton("Agora não", null)
                .setPositiveButton("Permitir", (d, w) -> {
                    storagePrompted = true;
                    GameStorage.requestAccess(this);
                })
                .show();
    }

    private void hideSystemBars() {
        if (getWindow().getDecorView() == null) return;
        if (Build.VERSION.SDK_INT >= 30) {
            if (getWindow().getInsetsController() == null) return;
            getWindow().setDecorFitsSystemWindows(false);
            getWindow().getInsetsController().hide(
                    android.view.WindowInsets.Type.statusBars() | android.view.WindowInsets.Type.navigationBars());
            getWindow().getInsetsController().setSystemBarsBehavior(
                    android.view.WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        } else {
            getWindow().getDecorView().setSystemUiVisibility(
                    android.view.View.SYSTEM_UI_FLAG_FULLSCREEN |
                    android.view.View.SYSTEM_UI_FLAG_HIDE_NAVIGATION |
                    android.view.View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY |
                    android.view.View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN |
                    android.view.View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION |
                    android.view.View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
        }
    }

    private void applyKeepScreenOnFlag() {
        SharedPreferences p = getSharedPreferences(RecompMenuView.PREFS, MODE_PRIVATE);
        boolean keep = recompiling || p.getBoolean("keep_screen_on", true);
        if (keep) getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        else getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
    }

    private void refreshGameState() {
        boolean ready = GameStorage.isGameReady(this);
        if (gameView != null) {
            gameView.setGameReady(ready);
            if (ready) {
                loadCoverIfNeeded();
            } else {
                coverLoaded = false;
                gameView.setCover(null);
            }
        }
    }

    private void loadCoverIfNeeded() {
        if (coverLoaded || coverLoading || gameView == null) return;
        if (!GameStorage.isGameReady(this)) return;
        coverLoading = true;
        CoverLoader.load(this, bitmap -> {
            coverLoading = false;
            if (bitmap != null && gameView != null) {
                coverLoaded = true;
                gameView.setCover(bitmap);
            }
        });
    }

    @Override
    protected void onResume() {
        super.onResume();
        hideSystemBars();
        if (uiHangGuard != null) uiHangGuard.start();
        // Obeys Documents/NUN Recomp/game_settings.ini (including tela ligada).
        GameSettingsIni.applyToPrefs(this, getSharedPreferences(RecompMenuView.PREFS, MODE_PRIVATE));
        if (gameView != null) gameView.showCloudsAgain();
        showPendingFailureIfNeeded();
        boolean welcomed = getSharedPreferences(RecompMenuView.PREFS, MODE_PRIVATE)
                .getBoolean("welcome_seen", false);
        if (!welcomed) {
            showWelcomeScreen();
            refreshGameState();
            applyKeepScreenOnFlag();
            return;
        }
        boolean access = GameStorage.hasAccess(this);
        if (access) {
            GameStorage.ensureGameDir(this);
        } else if (!storagePrompted) {
            storagePrompted = true;
            showPermissionRationale();
        }
        if (access && !deletionRunning) {
            java.io.File request = new java.io.File(GameStorage.getGameDir(this), ".delete_game_requested");
            if (request.exists()) {
                request.delete();
                performDeleteGame(true);
            }
        }
        refreshGameState();
        applyKeepScreenOnFlag();
        if (access && pendingPickAfterPermission && !recompiling) {
            pendingPickAfterPermission = false;
            openIsoPicker();
        } else if (access && pendingPickAfterPermission == false && !recompiling && !autoCompileTried
                && GameStorage.isGameReady(this) && !GameStorage.hasCodeCache(this)) {
            autoCompileTried = true;
            startNativeCompile();
        }
    }

    @Override
    protected void onPause() {
        if (uiHangGuard != null) uiHangGuard.stop();
        if (uiInput != null) uiInput.reset();
        super.onPause();
    }

    private void showPendingFailureIfNeeded() {
        // While the :game process is still alive the game owns the session;
        // do not consume/reset its session or failure marker from the launcher
        // (they live in another process, so check the OS process list).
        if (GameStorage.isGameProcessRunning(this)) return;
        DiagnosticsLogger.PendingFailure f = DiagnosticsLogger.takePendingFailure(this);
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

    private boolean handleUiGamepadAction(int action) {
        if (welcomeOverlay != null) {
            if (action == GamepadUiInput.ACTION_CONFIRM) {
                if (welcomeStartButton != null) welcomeStartButton.performClick();
                return true;
            }
            return action == GamepadUiInput.ACTION_BACK
                    || action == GamepadUiInput.ACTION_UP || action == GamepadUiInput.ACTION_DOWN
                    || action == GamepadUiInput.ACTION_LEFT || action == GamepadUiInput.ACTION_RIGHT;
        }
        if (settingsView != null && settingsView.isOpen())
            return settingsView.handleGamepadAction(action);
        if (action == GamepadUiInput.ACTION_MENU) {
            if (settingsView != null) {
                settingsView.open();
                settingsView.focusForGamepad();
            }
            return true;
        }
        if (gameView != null) return gameView.handleGamepadAction(action);
        return false;
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        boolean gp = GamepadManager.isGamepadEvent(event);
        if (uiInput != null && uiInput.handleKeyEvent(event, true)) return true;
        if (gp) return true;
        return super.dispatchKeyEvent(event);
    }

    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent event) {
        if (GamepadManager.isGamepadMotion(event)) {
            if (uiInput != null) uiInput.handleGenericMotion(event, true);
            return true;
        }
        return super.dispatchGenericMotionEvent(event);
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) hideSystemBars();
    }

    @Override
    public void onPlayGame() {
        if (!GameStorage.isGameReady(this)) {
            refreshGameState();
            Toast.makeText(this, "Dados do jogo não encontrados neste aparelho.",
                    Toast.LENGTH_LONG).show();
            return;
        }
        startActivity(new Intent(this, MainActivity.class));
    }

    @Override
    public void onOpenGameSettings() {
        if (settingsView != null) settingsView.open();
    }

    @Override
    public void onAddIso() {
        if (recompiling) return;
        if (!GameStorage.hasAccess(this)) {
            pendingPickAfterPermission = true;
            storagePrompted = true;
            GameStorage.requestAccess(this);
            return;
        }
        if (!GameStorage.ensureGameDir(this)) {
            Toast.makeText(this, "Não foi possível criar a pasta Documents/NUN Recomp.",
                    Toast.LENGTH_LONG).show();
            return;
        }
        openIsoPicker();
    }

    @Override public void addIso() { onAddIso(); }
    @Override public void addJapaneseIso() {
        if (recompiling) return;
        if (!GameStorage.hasAccess(this)) {
            storagePrompted = true;
            GameStorage.requestAccess(this);
            return;
        }
        if (!GameStorage.isGameReady(this)) {
            Toast.makeText(this, "Adicione a ISO do jogo primeiro.", Toast.LENGTH_LONG).show();
            return;
        }
        if (!GameStorage.ensureGameDir(this)) {
            Toast.makeText(this, "Não foi possível acessar Documents/NUN Recomp.", Toast.LENGTH_LONG).show();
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
            Toast.makeText(this, "Não foi possível abrir o seletor de arquivos.", Toast.LENGTH_LONG).show();
        }
    }
    @Override public boolean hasNtscOverlay() { return GameStorage.hasNtscOverlay(this); }
    @Override public boolean hasGame() { return GameStorage.isGameReady(this); }
    @Override public void deleteGame() {
        if (recompiling || deletionRunning) return;
        if (!GameStorage.isGameReady(this)) return;
        new AlertDialog.Builder(this)
                .setTitle("Apagar jogo")
                .setMessage("Remover a ISO e os arquivos preparados do jogo? Saves, save states e memory card serão mantidos.")
                .setNegativeButton("Cancelar", null)
                .setPositiveButton("Apagar", (d, w) -> {
                    closeRecompMenu();
                    performDeleteGame(true);
                })
                .show();
    }

    private void performDeleteGame(boolean announce) {
        if (deletionRunning) return;
        deletionRunning = true;
        new Thread(() -> {
            boolean ok = GameStorage.deleteGameData(getApplicationContext());
            runOnUiThread(() -> {
                deletionRunning = false;
                coverLoaded = false;
                if (gameView != null) gameView.setCover(null);
                refreshGameState();
                if (announce) {
                    Toast.makeText(LauncherActivity.this,
                            ok ? "Jogo apagado e removido da lista" : "Parte dos arquivos do jogo não pôde ser apagada",
                            Toast.LENGTH_LONG).show();
                }
            });
        }, "delete-game").start();
    }

    private void openIsoPicker() {
        if (recompiling) return;
        try {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
            i.addCategory(Intent.CATEGORY_OPENABLE);
            i.setType("*/*");
            i.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, false);
            startActivityForResult(i, REQ_PICK_ISO);
        } catch (Throwable t) {
            Toast.makeText(this, "Não foi possível abrir o seletor de arquivos.",
                    Toast.LENGTH_LONG).show();
        }
    }

    private void acquireCompileWakeLock() {
        try {
            if (compileWakeLock == null) {
                PowerManager pm = (PowerManager) getSystemService(POWER_SERVICE);
                compileWakeLock = pm.newWakeLock(
                        PowerManager.SCREEN_BRIGHT_WAKE_LOCK | PowerManager.ACQUIRE_CAUSES_WAKEUP,
                        "NUNRecomp:prepare");
                compileWakeLock.setReferenceCounted(false);
            }
            if (!compileWakeLock.isHeld()) compileWakeLock.acquire(30L * 60L * 1000L);
        } catch (Throwable ignored) {
        }
    }

    private void releaseCompileWakeLock() {
        try {
            if (compileWakeLock != null && compileWakeLock.isHeld()) compileWakeLock.release();
        } catch (Throwable ignored) {
        }
    }

    private void startRecompile(Uri uri) {
        if (recompiling || uri == null) return;
        if (!GameStorage.hasAccess(this) || !GameStorage.ensureGameDir(this)) {
            pendingPickAfterPermission = true;
            storagePrompted = true;
            GameStorage.requestAccess(this);
            return;
        }
        if (settingsView != null && settingsView.isOpen()) settingsView.close();
        recompiling = true;
        applyKeepScreenOnFlag();
        acquireCompileWakeLock();
        if (progressView != null) {
            progressView.show();
            progressView.setProgress(0, "Preparando...", "");
        }
        GamePreparer.run(this, uri, new GamePreparer.Listener() {
            @Override public void onProgress(int percent, String phase, String detail) {
                if (progressView != null) progressView.setProgress(percent, phase, detail);
            }
            @Override public void onDone(java.io.File gameDir) {
                recompiling = false;
                releaseCompileWakeLock();
                if (progressView != null) progressView.hide();
                coverLoaded = false;
                applyKeepScreenOnFlag();
                refreshGameState();
                Toast.makeText(LauncherActivity.this,
                        "Jogo preparado em Documents/NUN Recomp", Toast.LENGTH_LONG).show();
            }
            @Override public void onError(String message) {
                recompiling = false;
                releaseCompileWakeLock();
                applyKeepScreenOnFlag();
                if (progressView != null) progressView.setError(message);
            }
        });
    }

    /** Recompiles an already prepared game on this device when the A64 cache is missing. */
    private void startNativeCompile() {
        if (recompiling) return;
        recompiling = true;
        applyKeepScreenOnFlag();
        acquireCompileWakeLock();
        if (progressView != null) {
            progressView.show();
            progressView.setProgress(-1, "Recompilando para ARM64...", "extraindo dados do jogo");
        }
        new Thread(() -> {
            boolean ok = false;
            try {
                final android.content.Context app = getApplicationContext();
                PayloadExtractor.ensurePayloads(app);
                runOnUiThread(() -> {
                    if (progressView != null && progressView.isShowing())
                        progressView.setProgress(-1, "Recompilando para ARM64...", "gerando código nativo no aparelho");
                });
                ok = NativeRecompiler.precompile(app);
            } catch (Throwable ignored) {
                ok = false;
            }
            final boolean compiled = ok;
            runOnUiThread(() -> {
                recompiling = false;
                releaseCompileWakeLock();
                applyKeepScreenOnFlag();
                if (progressView != null) {
                    if (compiled) progressView.hide();
                    else progressView.setError("Não foi possível recompilar no aparelho. O jogo tentará recompilar ao abrir.");
                }
                if (compiled) {
                    Toast.makeText(LauncherActivity.this, "Recompilação ARM64 concluída no aparelho",
                            Toast.LENGTH_SHORT).show();
                }
            });
        }, "native-recompile").start();
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQ_IMPORT_SAVE && resultCode == RESULT_OK) {
            Ps2SaveImporter.importResult(this, data);
        } else if (requestCode == REQ_PICK_ISO && resultCode == RESULT_OK && data != null) {
            Uri uri = data.getData();
            if (uri != null) startRecompile(uri);
        } else if (requestCode == REQ_PICK_JP_ISO && resultCode == RESULT_OK && data != null) {
            Uri uri = data.getData();
            if (uri != null) NtscCcsRunner.confirmAndRun(this, uri, this::refreshGameState);
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == GamepadSettingsDialog.REQ_BLUETOOTH_PERMISSIONS) {
            GamepadSettingsDialog.onRequestPermissionsResult(requestCode, permissions, grantResults);
            return;
        }
        if (requestCode != GameStorage.REQ_STORAGE_PERMISSION) return;
        boolean granted = grantResults != null && grantResults.length > 0
                && grantResults[0] == android.content.pm.PackageManager.PERMISSION_GRANTED;
        if (granted) {
            GameStorage.ensureGameDir(this);
            refreshGameState();
            if (pendingPickAfterPermission && !recompiling) {
                pendingPickAfterPermission = false;
                openIsoPicker();
            }
        } else {
            pendingPickAfterPermission = false;
            Toast.makeText(this, "Permissão de armazenamento necessária para usar Documents/NUN Recomp.",
                    Toast.LENGTH_LONG).show();
        }
    }

    @Override
    public void onBackPressed() {
        if (recompiling) return;
        if (welcomeOverlay != null) {
            // First-run welcome is the only screen until dismissed.
            return;
        }
        if (progressView != null && progressView.isShowing() && progressView.isError()) {
            progressView.hide();
            applyKeepScreenOnFlag();
            return;
        }
        if (settingsView != null && settingsView.isOpen()) {
            closeRecompMenu();
            return;
        }
        super.onBackPressed();
    }

    @Override
    protected void onDestroy() {
        if (uiHangGuard != null) uiHangGuard.destroy();
        releaseCompileWakeLock();
        super.onDestroy();
    }

    // ---- MenuHost (launcher) ----
    @Override public boolean isInGame() { return false; }
    @Override public void applyMenuSettings() {
        applyKeepScreenOnFlag();
    }
    @Override public int maxScreenUpscaleForMenu() {
        android.util.DisplayMetrics dm = getResources().getDisplayMetrics();
        int h = Math.min(dm.widthPixels, dm.heightPixels);
        return h >= 2160 ? 6 : h >= 1440 ? 4 : h >= 1080 ? 3 : h >= 720 ? 2 : 1;
    }
    @Override public void saveState() {}
    @Override public void loadState() {}
    @Override public void openSaveStates() {
        closeRecompMenu();
        SaveStatesDialog.show(this, false, null);
    }
    @Override public void importPs2Save() {
        closeRecompMenu();
        Ps2SaveImporter.openPicker(this, REQ_IMPORT_SAVE);
    }
    @Override public void toggleTouchEditing() {}
    @Override public boolean isTouchEditing() { return false; }
    @Override public void selectGamepad(int player) {
        GamepadSettingsDialog.showDeviceChooser(this, this, player,
                () -> { if (settingsView != null) settingsView.redrawAfterExternalChange(); });
    }
    @Override public void remapGamepad(int player) {
        GamepadSettingsDialog.showRemapDialog(this, this, player,
                () -> { if (settingsView != null) settingsView.redrawAfterExternalChange(); });
    }
    @Override public void closeRecompMenu() {
        if (settingsView != null) settingsView.close();
        if (gameView != null) gameView.showCloudsAgain();
    }
    @Override public void clearDeviceCache() {
        long freed = CacheUtils.clearAppCache(this);
        Toast.makeText(this, String.format(java.util.Locale.US, "Cache limpo (%.1f MB)", freed / (1024.0 * 1024.0)),
                Toast.LENGTH_SHORT).show();
    }
    @Override public void closeGame() {}
}
