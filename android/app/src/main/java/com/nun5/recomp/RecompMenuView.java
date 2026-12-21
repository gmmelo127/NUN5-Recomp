package com.nun5.recomp;

import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageInfo;
import android.graphics.Canvas;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.SystemClock;
import android.text.TextPaint;
import android.text.TextUtils;
import android.view.MotionEvent;
import android.view.VelocityTracker;
import android.view.View;
import android.view.ViewConfiguration;
import android.widget.OverScroller;

import java.util.ArrayList;
import java.util.List;

/**
 * Modern, scrollable Recomp Settings overlay shared by the launcher and the
 * game Activity. Obeys Documents/NUN Recomp/game_settings.ini, supports
 * animated horizontal swipes between tabs, smooth fling scrolling, fully
 * wrapped tips (dynamic row heights) and tactile button animations.
 */
public class RecompMenuView extends View {
    static final String PREFS = "recomp_android_settings";
    private static final String[] TABS = {"Gráficos", "Controles", "Saves", "Sistema", "Sobre"};
    private static final int TAB_COUNT = TABS.length;
    private static final String GITHUB_URL = "https://github.com/gmmelo127/NUN5-Recomp";

    private static final int TYPE_INFO = 0;
    private static final int TYPE_ACTION = 1;
    private static final int TYPE_TOGGLE = 2;
    private static final int TYPE_SLIDER = 3;

    private static class Row {
        int type;
        String label;
        String value;
        String desc;
        boolean checked;
        boolean enabled = true;
        int sliderValue;
        Runnable action;

        // Layout/measure cache filled by layoutTabContent().
        float topH;
        float descH;
        float sliderBlock;
        float chipW;
        float chipH;
        float labelMaxW;
        List<String> labelLines = new ArrayList<>();
        List<String> valueLines = new ArrayList<>();
        List<String> descLines = new ArrayList<>();

        Row(int type, String label, String value, String desc, Runnable action) {
            this.type = type; this.label = label; this.value = value;
            this.desc = desc; this.action = action;
        }
    }

    private static class TabState {
        int tabIndex;
        final List<Row> rows = new ArrayList<>();
        final List<RectF> rowRects = new ArrayList<>();
        final RectF sliderTrack = new RectF();
        int sliderRow = -1;
        float scrollY = 0f;
        float maxScroll = 0f;
        float contentHeight = 0f;
    }

    private final MenuHost host;
    private final SharedPreferences prefs;
    private final float density;
    private final int touchSlop;
    private final OverScroller scroller;
    private final Paint bgPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint panelPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint borderPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final TextPaint textPaint = new TextPaint(Paint.ANTI_ALIAS_FLAG);
    private final TextPaint smallPaint = new TextPaint(Paint.ANTI_ALIAS_FLAG);
    private final Paint chipPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint accentPaint = new Paint(Paint.ANTI_ALIAS_FLAG);

    private final RectF panel = new RectF();
    private final RectF closeRect = new RectF();
    private final RectF[] tabRects = new RectF[TAB_COUNT];
    private final RectF scrollTrack = new RectF();

    private TabState current = new TabState();

    // Horizontal tab drag/animation.
    private TabState pendingState = null;
    private int pendingTab = -1;
    private int transitionDir = 1; // +1: next tab comes from the right, -1: previous from the left
    private float transitionOffset = 0f;
    private boolean tabDragging = false;
    private boolean tabAnimating = false;
    private boolean tabCommitOnEnd = false;
    private int tabCommitTarget = -1;
    private float animFromOffset = 0f, animToOffset = 0f;
    private long animStartMs = 0L, animDurationMs = 200L;

    private int downTab = -1;
    private int downRow = -1;
    private boolean downClose = false;
    private boolean dragged = false;
    private boolean horizontalSwipe = false;
    private float downX, downY, startScroll;
    private float listTop = 0f, listBottom = 0f, viewLeft = 0f, viewRight = 0f;
    private boolean sliderDragging = false;
    private boolean scrollbarDragging = false;
    // Controller navigation state.
    private boolean navActive = false;
    private int navArea = 0; // 0 = tabs, 1 = list
    private int focusedRow = 0;
    private VelocityTracker velocityTracker;
    private boolean flingQueued = false;
    private int lastFlingY = 0;
    private int width, height;

    // Small press animation (scale + highlight) for rows/tabs/buttons.
    private float pressAnim = 0f;
    private boolean pressDown = false;
    private int pressedRow = -1;
    private int pressedTab = -1;
    private boolean pressedClose = false;
    private long lastPressFrameMs = 0L;

    private final Runnable flingRunnable = new Runnable() {
        @Override public void run() {
            if (!flingQueued) return;
            if (scroller.computeScrollOffset()) {
                int y = scroller.getCurrY();
                if (y != lastFlingY) {
                    lastFlingY = y;
                    setScroll(y);
                }
                postOnAnimation(this);
            } else {
                flingQueued = false;
            }
        }
    };

    private final Runnable pressTick = new Runnable() {
        @Override public void run() {
            long now = SystemClock.uptimeMillis();
            if (lastPressFrameMs == 0L) lastPressFrameMs = now;
            float dt = Math.min(0.05f, Math.max(0f, (now - lastPressFrameMs) / 1000f));
            lastPressFrameMs = now;
            float target = pressDown ? 1f : 0f;
            float speed = pressDown ? (1f / 0.09f) : (1f / 0.20f);
            if (pressAnim < target) pressAnim = Math.min(target, pressAnim + dt * speed);
            else if (pressAnim > target) pressAnim = Math.max(target, pressAnim - dt * speed);
            invalidate();
            if (pressAnim != target) {
                postOnAnimation(this);
            } else if (!pressDown) {
                pressedRow = -1;
                pressedTab = -1;
                pressedClose = false;
            }
        }
    };

    private final Runnable tabAnimRunnable = new Runnable() {
        @Override public void run() {
            if (!tabAnimating) return;
            long now = SystemClock.uptimeMillis();
            float p = animDurationMs <= 0L ? 1f : Math.max(0f, Math.min(1f, (now - animStartMs) / (float) animDurationMs));
            float eased = 1f - (1f - p) * (1f - p) * (1f - p); // ease-out cubic
            transitionOffset = animFromOffset + (animToOffset - animFromOffset) * eased;
            if (p >= 1f) {
                finishTabTransition(tabCommitOnEnd ? tabCommitTarget : -1);
                return;
            }
            invalidate();
            postOnAnimation(this);
        }
    };

    public RecompMenuView(Context context, MenuHost host) {
        super(context);
        this.host = host;
        this.prefs = context.getSharedPreferences(PREFS, 0);
        this.density = getResources().getDisplayMetrics().density;
        this.touchSlop = ViewConfiguration.get(context).getScaledTouchSlop();
        this.scroller = new OverScroller(context);
        for (int i = 0; i < TAB_COUNT; ++i) tabRects[i] = new RectF();
        setVisibility(GONE);
        setClickable(true);
        setFocusable(true);
        textPaint.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        smallPaint.setTypeface(Typeface.create("sans-serif", Typeface.NORMAL));
        borderPaint.setStyle(Paint.Style.STROKE);
        initDefaults();
    }

    private float dp(float v) { return v * density; }
    private float labelSize() { return dp(18.0f); }
    private float descSize() { return dp(13.6f); }
    private float valueSize() { return dp(15.0f); }
    private float labelLineH() { return labelSize() * 1.24f; }
    private float descLineH() { return descSize() * 1.34f; }
    private float valueLineH() { return valueSize() * 1.24f; }
    private float rowGap() { return dp(12f); }
    private float rowPadX() { return dp(18f); }
    private float rowPadTop() { return dp(15f); }
    private float rowPadBottom() { return dp(15f); }

    private void initDefaults() {
        SharedPreferences.Editor ed = prefs.edit();
        if (!prefs.contains("filter")) ed.putInt("filter", 1);
        if (!prefs.contains("aniso")) ed.putInt("aniso", 0);
        if (!prefs.contains("aspect")) ed.putString("aspect", "Auto");
        if (!prefs.contains("upscale")) ed.putInt("upscale", 0);
        if (!prefs.contains("retime")) ed.putBoolean("retime", false);
        if (!prefs.contains("fps")) ed.putInt("fps", 30);
        if (!prefs.contains("touch_alpha")) ed.putFloat("touch_alpha", 1.0f);
        if (!prefs.contains("keep_screen_on")) ed.putBoolean("keep_screen_on", true);
        if (!prefs.contains("control_layout")) ed.putInt("control_layout", 0);
        if (!prefs.contains("volume")) ed.putInt("volume", 100);
        if (!prefs.contains("vibration")) ed.putBoolean("vibration", true);
        if (!prefs.contains("touch_controls")) ed.putBoolean("touch_controls", false);
        if (!prefs.contains("perf_mode")) {
            boolean legacy = prefs.getBoolean("perf", true);
            ed.putInt("perf_mode", legacy ? PerfOverlayView.MODE_FULL : PerfOverlayView.MODE_OFF);
        }
        for (String legacy : new String[]{"vib_cross", "vib_square", "vib_triangle", "vib_circle",
                "vib_start", "vib_select", "vib_r1", "vib_r2", "vib_l1", "vib_l2", "vib_dpad"}) {
            if (prefs.contains(legacy)) ed.remove(legacy);
        }
        GamepadManager.ensureDefaults(prefs);
        ed.apply();
        GpuTuning.applyProfileIfNeeded(getContext(), prefs);
        GameSettingsIni.applyToPrefs(getContext(), prefs);
    }

    private int maxUpscale() {
        int m = 0;
        try { m = host.maxScreenUpscaleForMenu(); } catch (Throwable ignored) {}
        if (m <= 0) {
            android.util.DisplayMetrics dm = getResources().getDisplayMetrics();
            int h = Math.min(dm.widthPixels, dm.heightPixels);
            m = h >= 2160 ? 6 : h >= 1440 ? 4 : h >= 1080 ? 3 : h >= 720 ? 2 : 1;
        }
        return m;
    }

    private void syncIniAndApply() {
        GameSettingsIni.writeFromPrefs(getContext(), prefs);
        try { host.applyMenuSettings(); } catch (Throwable ignored) {}
    }

    private void rebuild() {
        cancelTabTransition();
        populateRows(current.tabIndex, current.rows);
        if (width > 0 && height > 0) layoutRects(width, height);
        invalidate();
    }

    private void addToggle(List<Row> out, String label, boolean checked, String desc, String prefKey) {
        Row r = new Row(TYPE_TOGGLE, label, null, desc, () -> {
            prefs.edit().putBoolean(prefKey, !prefs.getBoolean(prefKey, true)).apply();
            syncIniAndApply();
            rebuild();
        });
        r.checked = checked;
        r.enabled = true;
        out.add(r);
    }

    private String appVersion() {
        try {
            PackageInfo pi = getContext().getPackageManager()
                    .getPackageInfo(getContext().getPackageName(), 0);
            if (pi.versionName != null && !pi.versionName.isEmpty()) return pi.versionName;
        } catch (Throwable ignored) {}
        return "0.3";
    }

    private void openGithub() {
        try {
            Intent i = new Intent(Intent.ACTION_VIEW, Uri.parse(GITHUB_URL));
            i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            getContext().startActivity(i);
        } catch (Throwable t) {
            android.widget.Toast.makeText(getContext(),
                    "Não foi possível abrir o navegador: " + GITHUB_URL,
                    android.widget.Toast.LENGTH_LONG).show();
        }
    }

    private void populateRows(int tabIndex, List<Row> out) {
        out.clear();
        if (tabIndex == 0) {
            final int screenMax = maxUpscale();
            out.add(new Row(TYPE_ACTION, "Resolução interna", upscaleLabel(screenMax),
                    "Classes 720p/1080p/1440p/4K (2x/3x/4x/6x). Opções acima da tela são marcadas; a resolução não cai sozinha.", () -> {
                        int[] opts = {0, 1, 2, 3, 4, 6};
                        int cur = prefs.getInt("upscale", 0), next = 0;
                        for (int i = 0; i < opts.length; ++i) if (opts[i] == cur) next = opts[(i + 1) % opts.length];
                        prefs.edit().putInt("upscale", next).apply();
                        syncIniAndApply();
                        rebuild();
                    }));
            out.add(new Row(TYPE_ACTION, "Proporção de tela", prefs.getString("aspect", "Auto"),
                    "Auto usa a proporção física do aparelho; 16:9, 4:3, 21:9 e 32:9 ajustam FOV e caixa de imagem.", () -> {
                        String[] opts = {"Auto", "16:9", "4:3", "21:9", "32:9"};
                        String cur = prefs.getString("aspect", "Auto"), next = "Auto";
                        for (int i = 0; i < opts.length; ++i) if (opts[i].equals(cur)) next = opts[(i + 1) % opts.length];
                        prefs.edit().putString("aspect", next).apply();
                        syncIniAndApply();
                        rebuild();
                    }));
            out.add(new Row(TYPE_ACTION, "Filtro de textura", filterLabel(),
                    "Bilinear suaviza HUD e texturas; Nearest mantém os pixels duros; Auto segue o jogo.", () -> {
                        int[] opts = {1, 0, -1};
                        int cur = prefs.getInt("filter", 1), next = 1;
                        for (int i = 0; i < opts.length; ++i) if (opts[i] == cur) next = opts[(i + 1) % opts.length];
                        prefs.edit().putInt("filter", next).apply();
                        syncIniAndApply();
                        rebuild();
                    }));
            out.add(new Row(TYPE_ACTION, "Anisotropia", anisoLabel(),
                    "Filtro anisotrópico das texturas 3D no GSdx. Valores altos aumentam muito a carga da GPU (em Mali, use Off).", () -> {
                        int[] opts = {16, 8, 4, 2, 0};
                        int cur = prefs.getInt("aniso", 0), next = 0;
                        for (int i = 0; i < opts.length; ++i) if (opts[i] == cur) next = opts[(i + 1) % opts.length];
                        prefs.edit().putInt("aniso", next).apply();
                        syncIniAndApply();
                        rebuild();
                    }));
            out.add(new Row(TYPE_ACTION, "FPS (apresentação)", fpsValueLabel(),
                    "Escolha 30, 60 ou 120 fps de apresentação. A lógica do jogo roda em NTSC a 30 Hz; 60/120 mostram mais quadros.", () -> {
                        int[] opts = {30, 60, 120};
                        int cur = prefs.getInt("fps", 30), next = 30;
                        for (int i = 0; i < opts.length; ++i) if (opts[i] == cur) next = opts[(i + 1) % opts.length];
                        prefs.edit().putInt("fps", next).apply();
                        syncIniAndApply();
                        rebuild();
                    }));
            Row retime = new Row(TYPE_TOGGLE, "Retime 60 (experimental)", null,
                    "Executa a lógica em 60 Hz com compensação experimental; desligado mantém a lógica NTSC nativa de 30 Hz.", () -> {
                        boolean next = !prefs.getBoolean("retime", false);
                        prefs.edit().putBoolean("retime", next).putInt("fps", next ? 60 : 30).apply();
                        syncIniAndApply();
                        rebuild();
                    });
            retime.checked = prefs.getBoolean("retime", false);
            out.add(retime);
            out.add(new Row(TYPE_INFO, "Resolução da tela", screenLabel(),
                    "Resolução física do aparelho usada como referência para a classe máxima de resolução.", null));
        } else if (tabIndex == 1) {
            out.add(new Row(TYPE_ACTION, "Controle do Jogador 1",
                    GamepadManager.assignedLabel(getContext(), prefs, 1),
                    "Escolha na lista qual controle USB/Bluetooth será usado pelo Jogador 1. Cada controle fica exclusivo de um jogador para um comando não sobrepor o outro.", () -> host.selectGamepad(1)));
            out.add(new Row(TYPE_ACTION, "Controle do Jogador 2",
                    GamepadManager.assignedLabel(getContext(), prefs, 2),
                    "Escolha na lista qual controle USB/Bluetooth será usado pelo Jogador 2. Se escolher o mesmo controle do Jogador 1, as atribuições são trocadas automaticamente.", () -> host.selectGamepad(2)));
            out.add(new Row(TYPE_ACTION, "Remapear botões — Jogador 1", "Abrir",
                    "Redefina qual botão ou gatilho do controle físico corresponde a cada comando do controle do PS2 para o Jogador 1.", () -> host.remapGamepad(1)));
            out.add(new Row(TYPE_ACTION, "Remapear botões — Jogador 2", "Abrir",
                    "Redefina qual botão ou gatilho do controle físico corresponde a cada comando do controle do PS2 para o Jogador 2.", () -> host.remapGamepad(2)));
            out.add(new Row(TYPE_ACTION, "Restaurar mapeamento padrão", "Restaurar",
                    "Volta os mapeamentos dos dois jogadores para o padrão Android (Cross=A, Círculo=B, Quadrado=X, Triângulo=Y, gatilhos nos eixos).", () -> {
                        GamepadManager.resetAllMaps(prefs);
                        syncIniAndApply();
                        rebuild();
                    }));
            out.add(new Row(TYPE_ACTION, "Layout dos controles", layoutLabel(),
                    "Clássico: analógico direito na tela. Toque na direita: arraste o dedo na metade direita para a câmera; segure o analógico esquerdo para cima e toque no botão RUN para fixar L2.", () -> {
                        int cur = prefs.getInt("control_layout", 0);
                        prefs.edit().putInt("control_layout", cur == 0 ? 1 : 0).apply();
                        syncIniAndApply();
                        rebuild();
                    }));
            out.add(new Row(TYPE_ACTION, "Opacidade dos controles", touchAlphaLabel(),
                    "Transparência dos botões touch sobre o jogo (não afeta o menu).", () -> {
                        float[] opts = {1.0f, 0.8f, 0.6f, 0.4f, 0.2f};
                        float cur = prefs.getFloat("touch_alpha", 1.0f), next = 1.0f;
                        for (int i = 0; i < opts.length; ++i) if (Math.abs(opts[i] - cur) < 0.01f) next = opts[(i + 1) % opts.length];
                        prefs.edit().putFloat("touch_alpha", next).apply();
                        syncIniAndApply();
                        rebuild();
                    }));
            out.add(new Row(TYPE_ACTION, "Overlay de desempenho", perfModeLabel(),
                    "Completo mostra FPS, frametime, CPU/GPU e RAM; Compacto mostra só FPS, frametime e RAM numa linha.", () -> {
                        int[] opts = {0, 1, 2};
                        int cur = prefs.getInt("perf_mode", 0), next = 0;
                        for (int i = 0; i < opts.length; ++i) if (opts[i] == cur) next = opts[(i + 1) % opts.length];
                        prefs.edit().putInt("perf_mode", next).apply();
                        syncIniAndApply();
                        rebuild();
                    }));
            if (host.isInGame()) {
                out.add(new Row(TYPE_ACTION, "Editar posição dos botões", host.isTouchEditing() ? "Concluir" : "Abrir",
                        "Fecha o menu e permite arrastar os controles touch. Use o botão OK (✓) na tela para salvar.", () -> {
                            host.closeRecompMenu();
                            host.toggleTouchEditing();
                        }));
            }
            addToggle(out, "Ativar vibração dos botões", prefs.getBoolean("vibration", true),
                    "Liga ou desliga a vibração ao pressionar os botões do controle na tela.", "vibration");
            addToggle(out, "Habilitar controles na tela", prefs.getBoolean("touch_controls", false),
                    "Com um controle USB/Bluetooth conectado os controles na tela ficam ocultos automaticamente. Ative para mostrá-los mesmo com o controle conectado.", "touch_controls");
        } else if (tabIndex == 2) {
            out.add(new Row(TYPE_ACTION, "States salvos (miniaturas)", "Abrir",
                    "Abre o menu de states salvos no celular com imagem em miniatura; salve novos estados, carregue ou apague.", () -> {
                        host.openSaveStates();
                    }));
            out.add(new Row(TYPE_ACTION, "Importar save do PS2", "Escolher",
                    "Arquivos .psu/.cbs/.max são inseridos no memcard.ps2 (substituindo o save do mesmo jogo); também aceita imagem de Memory Card PS2 de 8 MB ou save state do projeto.", () -> host.importPs2Save()));
            if (host.isInGame()) {
                out.add(new Row(TYPE_ACTION, "Salvar estado rápido", "Salvar",
                        "Grava o estado atual em states/naruto.ps2 com miniatura.", () -> {
                            host.saveState();
                        }));
                out.add(new Row(TYPE_ACTION, "Carregar estado rápido", "Carregar",
                        "Carrega o save state rápido states/naruto.ps2.", () -> {
                            host.loadState();
                            host.closeRecompMenu();
                        }));
            } else {
                out.add(new Row(TYPE_INFO, "Salvar estado rápido", "Somente no jogo",
                        "Disponível com o jogo aberto: grava o estado atual em states/naruto.ps2.", null));
                out.add(new Row(TYPE_INFO, "Carregar estado rápido", "Somente no jogo",
                        "Disponível com o jogo aberto: carrega o estado states/naruto.ps2.", null));
            }
        } else if (tabIndex == 3) {
            int vol = prefs.getInt("volume", 100);
            Row volRow = new Row(TYPE_SLIDER, "Volume do jogo", vol + "%",
                    "Ajusta o volume do áudio do jogo (0 a 100%).", null);
            volRow.sliderValue = vol;
            out.add(volRow);
            if (host.hasGame()) {
                final boolean active = host.hasNtscOverlay();
                out.add(new Row(TYPE_ACTION, "Adicionar ISO japonesa (CCS)",
                        active ? "Ativo · Trocar" : "Escolher",
                        "Altera as animações dos ultimate jutsus para 30 fps usando a ISO japonesa. Mantém o restante do jogo (PAL) original e requer cerca de 1,7 GB de espaço livre.", () -> {
                            host.closeRecompMenu();
                            host.addJapaneseIso();
                        }));
            }
            if (!host.isInGame() && !host.hasGame()) {
                out.add(new Row(TYPE_ACTION, "Adicionar ISO do jogo (SLES)", "Escolher",
                        "Selecione a imagem ISO do jogo (SLES-55605) para preparar em Documents/NUN Recomp.", () -> {
                            host.closeRecompMenu();
                            host.addIso();
                        }));
            }
            if (!host.isInGame() && host.hasGame()) {
                out.add(new Row(TYPE_ACTION, "Apagar jogo (ISO)", "Apagar",
                        "Remove a ISO e os arquivos preparados do jogo e o retira da lista. Saves, save states e memory card são mantidos.", () -> host.deleteGame()));
            }
            out.add(new Row(TYPE_ACTION, "Limpar cache do aparelho", "Limpar",
                    "Remove caches temporários do app (não apaga jogo, saves, memory card nem configurações).", () -> host.clearDeviceCache()));
            addToggle(out, "Manter tela ligada", prefs.getBoolean("keep_screen_on", true),
                    "Evita que a tela apague durante o jogo.", "keep_screen_on");
            if (host.isInGame()) {
                out.add(new Row(TYPE_ACTION, "Apagar jogo (ISO)", "Apagar",
                        "Fecha o jogo, remove a ISO e os arquivos preparados e volta à lista. Saves, save states e memory card são mantidos.", () -> host.deleteGame()));
                out.add(new Row(TYPE_ACTION, "Fechar jogo", "Ir para a lista",
                        "Encerra o jogo atual e volta à lista de jogos sem fechar o aplicativo.", () -> host.closeGame()));
            }
        } else {
            out.add(new Row(TYPE_INFO, "NUN Recomp", "Versão " + appVersion(),
                    "Aplicativo Android não oficial de recompilação para Naruto Shippuden: Ultimate Ninja 5.", null));
            out.add(new Row(TYPE_INFO, "Feito de fã para fã", "Sem fins lucrativos",
                    "Projeto independente, feito de fã para fã, sem fins lucrativos e sem vínculo com os detentores dos direitos de Naruto Shippuden.", null));
            out.add(new Row(TYPE_INFO, "Sobre o autor", "gmmelo",
                    "Não sou desenvolvedor, apenas um apaixonado por tecnologia aprendendo. Este projeto usa IA como apoio no desenvolvimento. Meu nick é gmmelo (gmmelo127 no GitHub).", null));
            out.add(new Row(TYPE_ACTION, "Projeto no GitHub", "Abrir",
                    GITHUB_URL, () -> openGithub()));
            out.add(new Row(TYPE_ACTION, "Atualizar aplicativo", "Em breve",
                    "Buscar e baixar atualizações pelo GitHub (em breve).", () ->
                    android.widget.Toast.makeText(getContext(),
                            "Atualização automática pelo GitHub estará disponível em breve.",
                            android.widget.Toast.LENGTH_SHORT).show()));
            out.add(new Row(TYPE_INFO, "Log de diagnóstico", "recomp/",
                    "FPS baixo/variando, travamentos e crashes são gravados em Documents/NUN Recomp/recomp/diagnostico.log e explicados na próxima abertura.", null));
            out.add(new Row(TYPE_INFO, "Licenças", "MIT · GSdx GPL-3.0",
                    "Runtime/recompilador MIT; backend GSdx/PCSX2/ARMSX2 GPL-3.0 em processo separado (:gs).", null));
        }
    }

    private static String classLabel(int scale) {
        return scale >= 6 ? "4K" : scale >= 4 ? "1440p" : scale >= 3 ? "1080p" : scale >= 2 ? "720p" : "Nativo";
    }
    private String upscaleLabel(int screenMax) {
        int cur = prefs.getInt("upscale", 0);
        int eff = cur <= 0 ? screenMax : Math.min(cur, 8);
        String base = (cur <= 0 ? "Automático · " : "") + eff + "x " + classLabel(eff) +
                " (" + (512 * eff) + "×" + (448 * eff) + ")";
        if (cur > 0 && cur > screenMax) base += " · acima da tela";
        return base;
    }
    private String filterLabel() {
        int v = prefs.getInt("filter", 1);
        return v > 0 ? "Bilinear" : v == 0 ? "Nearest" : "Auto";
    }
    private String anisoLabel() {
        int v = prefs.getInt("aniso", 0);
        return v <= 0 ? "Off" : v + "x";
    }
    private String fpsValueLabel() {
        return prefs.getInt("fps", 30) + " fps";
    }
    private String touchAlphaLabel() {
        return Math.round(prefs.getFloat("touch_alpha", 1.0f) * 100f) + "%";
    }
    private String perfModeLabel() {
        int m = prefs.getInt("perf_mode", 0);
        return m == 0 ? "Completo" : m == 1 ? "Compacto" : "Off";
    }
    private String screenLabel() {
        android.util.DisplayMetrics dm = getResources().getDisplayMetrics();
        return Math.max(dm.widthPixels, dm.heightPixels) + "×" + Math.min(dm.widthPixels, dm.heightPixels);
    }
    private String layoutLabel() {
        return prefs.getInt("control_layout", 0) == 1 ? "Toque na direita" : "Clássico";
    }

    private void stopFling() {
        flingQueued = false;
        scroller.forceFinished(true);
        removeCallbacks(flingRunnable);
    }

    private void fling(float velocityY) {
        if (current.maxScroll <= 0f) return;
        stopFling();
        lastFlingY = Math.round(current.scrollY);
        flingQueued = true;
        scroller.fling(0, lastFlingY, 0, Math.round(velocityY),
                0, 0, 0, Math.max(0, Math.round(current.maxScroll)));
        postOnAnimation(flingRunnable);
    }

    private void beginPressAnim() {
        lastPressFrameMs = SystemClock.uptimeMillis();
        removeCallbacks(pressTick);
        postOnAnimation(pressTick);
    }

    public void open() {
        boolean changed = GameSettingsIni.applyToPrefs(getContext(), prefs);
        if (changed) {
            try { host.applyMenuSettings(); } catch (Throwable ignored) {}
        }
        stopFling();
        cancelTabTransition();
        int keepTab = current == null ? 0 : current.tabIndex;
        current = new TabState();
        current.tabIndex = keepTab;
        current.scrollY = 0f;
        sliderDragging = false;
        scrollbarDragging = false;
        dragged = false;
        horizontalSwipe = false;
        downRow = downTab = -1;
        pressedRow = -1; pressedTab = -1; pressedClose = false; pressDown = false; pressAnim = 0f;
        navActive = false;
        navArea = 0;
        focusedRow = 0;
        populateRows(current.tabIndex, current.rows);
        setVisibility(VISIBLE);
        bringToFront();
        if (getWidth() > 0 && getHeight() > 0) layoutRects(getWidth(), getHeight());
        invalidate();
    }

    public void close() {
        stopFling();
        cancelTabTransition();
        removeCallbacks(pressTick);
        recycleVelocityTracker();
        navActive = false;
        setVisibility(GONE);
    }
    public boolean isOpen() { return getVisibility() == VISIBLE; }

    @Override
    protected void onDetachedFromWindow() {
        stopFling();
        cancelTabTransition();
        removeCallbacks(pressTick);
        recycleVelocityTracker();
        super.onDetachedFromWindow();
    }

    private void recycleVelocityTracker() {
        if (velocityTracker != null) {
            velocityTracker.recycle();
            velocityTracker = null;
        }
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        width = w; height = h;
        cancelTabTransition();
        layoutRects(w, h);
    }

    // ---- Tab horizontal drag/animation -------------------------------------

    private float slideWidth() {
        return Math.max(dp(1f), (viewRight - viewLeft) + dp(16f));
    }

    private void cancelTabTransition() {
        removeCallbacks(tabAnimRunnable);
        tabAnimating = false;
        tabDragging = false;
        tabCommitOnEnd = false;
        tabCommitTarget = -1;
        pendingState = null;
        pendingTab = -1;
        transitionOffset = 0f;
    }

    private TabState buildTabState(int tabIndex) {
        TabState ts = new TabState();
        ts.tabIndex = tabIndex;
        populateRows(tabIndex, ts.rows);
        ts.scrollY = 0f;
        layoutTabContent(ts);
        return ts;
    }

    private void prepareTabTransition(int dir, int targetTab) {
        pendingState = buildTabState(targetTab);
        pendingTab = targetTab;
        transitionDir = dir;
    }

    private void startTabSwitchAnimation(int targetTab, float fromOffset) {
        if (targetTab == current.tabIndex) return;
        int dir;
        if (pendingTab == targetTab && pendingState != null) {
            dir = transitionDir;
        } else {
            dir = targetTab > current.tabIndex ? 1 : -1;
            prepareTabTransition(dir, targetTab);
        }
        tabDragging = false;
        horizontalSwipe = false;
        tabAnimating = true;
        tabCommitOnEnd = true;
        tabCommitTarget = targetTab;
        animFromOffset = fromOffset;
        animToOffset = -dir * slideWidth();
        float dist = Math.abs(animToOffset - animFromOffset);
        animDurationMs = Math.max(90L, Math.min(260L, Math.round(260f * dist / Math.max(1f, slideWidth()))));
        animStartMs = SystemClock.uptimeMillis();
        removeCallbacks(tabAnimRunnable);
        postOnAnimation(tabAnimRunnable);
        invalidate();
    }

    private void snapBackTab(float fromOffset) {
        if (pendingState == null) {
            cancelTabTransition();
            return;
        }
        tabDragging = false;
        horizontalSwipe = false;
        tabAnimating = true;
        tabCommitOnEnd = false;
        tabCommitTarget = -1;
        animFromOffset = fromOffset;
        animToOffset = 0f;
        float dist = Math.abs(animToOffset - animFromOffset);
        animDurationMs = Math.max(70L, Math.min(190L, Math.round(190f * dist / Math.max(1f, slideWidth()))));
        animStartMs = SystemClock.uptimeMillis();
        removeCallbacks(tabAnimRunnable);
        postOnAnimation(tabAnimRunnable);
        invalidate();
    }

    private void finishTabTransition(int commitTab) {
        removeCallbacks(tabAnimRunnable);
        tabAnimating = false;
        tabDragging = false;
        horizontalSwipe = false;
        transitionOffset = 0f;
        if (commitTab >= 0 && pendingState != null && pendingState.tabIndex == commitTab) {
            current = pendingState;
            current.scrollY = 0f;
            pendingState = null;
            pendingTab = -1;
            if (width > 0 && height > 0) layoutRects(width, height);
        }
        pendingState = null;
        pendingTab = -1;
        tabCommitOnEnd = false;
        tabCommitTarget = -1;
        pressedTab = -1;
        pressedRow = -1;
        downTab = -1;
        downRow = -1;
        invalidate();
    }

    private void finishTabAnimationNow() {
        if (!tabAnimating) return;
        finishTabTransition(tabCommitOnEnd ? tabCommitTarget : -1);
    }

    private void switchTab(int newTab) {
        int t = ((newTab % TAB_COUNT) + TAB_COUNT) % TAB_COUNT;
        if (t == current.tabIndex || tabAnimating) return;
        stopFling();
        startTabSwitchAnimation(t, transitionOffset);
    }

    // ---- Controller navigation ---------------------------------------------

    public void focusForGamepad() {
        if (getVisibility() != VISIBLE) return;
        navActive = true;
        navArea = 0;
        focusedRow = 0;
        invalidate();
    }

    private void switchTabNow(int newTab) {
        int t = wrapTab(newTab);
        if (t == current.tabIndex) return;
        stopFling();
        cancelTabTransition();
        current = new TabState();
        current.tabIndex = t;
        current.scrollY = 0f;
        populateRows(t, current.rows);
        layoutRects(width, height);
        focusedRow = 0;
        invalidate();
    }

    private void focusRowIndex(int idx) {
        if (current.rows.isEmpty() || current.rowRects.isEmpty()) return;
        idx = Math.max(0, Math.min(current.rows.size() - 1, idx));
        focusedRow = idx;
        navArea = 1;
        layoutTabContent(current);
        if (idx < current.rowRects.size()) {
            RectF rr = current.rowRects.get(idx);
            float margin = dp(10f);
            if (rr.top < listTop + margin)
                current.scrollY = Math.max(0f, current.scrollY - (listTop + margin - rr.top));
            else if (rr.bottom > listBottom - margin)
                current.scrollY = Math.min(current.maxScroll,
                        current.scrollY + (rr.bottom - (listBottom - margin)));
            layoutTabContent(current);
        }
        invalidate();
    }

    private void adjustFocusedSlider(int delta) {
        if (focusedRow < 0 || focusedRow >= current.rows.size()) return;
        Row r = current.rows.get(focusedRow);
        if (r.type != TYPE_SLIDER) return;
        int cur = prefs.getInt("volume", 100);
        int next = Math.max(0, Math.min(100, cur + delta));
        if (next == cur) return;
        prefs.edit().putInt("volume", next).apply();
        r.sliderValue = next;
        r.value = next + "%";
        syncIniAndApply();
        layoutTabContent(current);
        invalidate();
    }

    /** Handles UI navigation from a physical controller (or keyboard in UI). */
    public boolean handleGamepadAction(int action) {
        if (getVisibility() != VISIBLE) return false;
        if (action == GamepadUiInput.ACTION_BACK) {
            host.closeRecompMenu();
            return true;
        }
        if (action == GamepadUiInput.ACTION_MENU) {
            host.closeRecompMenu();
            return true;
        }
        if (!navActive) {
            focusForGamepad();
            if (action == GamepadUiInput.ACTION_CONFIRM) return true;
            if (action != GamepadUiInput.ACTION_DOWN) return true;
        }
        if (action == GamepadUiInput.ACTION_PREV_TAB) {
            switchTabNow(current.tabIndex - 1);
            navArea = 0;
            invalidate();
            return true;
        }
        if (action == GamepadUiInput.ACTION_NEXT_TAB) {
            switchTabNow(current.tabIndex + 1);
            navArea = 0;
            invalidate();
            return true;
        }
        if (navArea == 0) {
            if (action == GamepadUiInput.ACTION_LEFT) {
                switchTabNow(current.tabIndex - 1);
                return true;
            }
            if (action == GamepadUiInput.ACTION_RIGHT) {
                switchTabNow(current.tabIndex + 1);
                return true;
            }
            if (action == GamepadUiInput.ACTION_DOWN || action == GamepadUiInput.ACTION_CONFIRM) {
                if (!current.rows.isEmpty()) focusRowIndex(0);
                return true;
            }
            if (action == GamepadUiInput.ACTION_UP) {
                if (!current.rows.isEmpty()) focusRowIndex(current.rows.size() - 1);
                return true;
            }
            return true;
        }
        // List focused.
        if (action == GamepadUiInput.ACTION_UP) {
            if (focusedRow <= 0) {
                navArea = 0;
                invalidate();
            } else {
                focusRowIndex(focusedRow - 1);
            }
            return true;
        }
        if (action == GamepadUiInput.ACTION_DOWN) {
            if (focusedRow + 1 < current.rows.size()) focusRowIndex(focusedRow + 1);
            return true;
        }
        if (action == GamepadUiInput.ACTION_LEFT) {
            if (focusedRow < current.rows.size()
                    && current.rows.get(focusedRow).type == TYPE_SLIDER)
                adjustFocusedSlider(-5);
            return true;
        }
        if (action == GamepadUiInput.ACTION_RIGHT) {
            if (focusedRow < current.rows.size()
                    && current.rows.get(focusedRow).type == TYPE_SLIDER)
                adjustFocusedSlider(5);
            return true;
        }
        if (action == GamepadUiInput.ACTION_CONFIRM) {
            if (focusedRow >= 0 && focusedRow < current.rows.size()) {
                Row r = current.rows.get(focusedRow);
                if (r.type == TYPE_SLIDER) return true;
                if (r.action != null) {
                    r.action.run();
                    if (getVisibility() == VISIBLE) {
                        if (focusedRow >= current.rows.size())
                            focusedRow = Math.max(0, current.rows.size() - 1);
                        invalidate();
                    }
                }
            }
            return true;
        }
        return true;
    }

    // ---- Layout & row measuring --------------------------------------------

    private List<String> wrapLines(String text, Paint paint, float maxW) {
        List<String> lines = new ArrayList<>();
        if (text == null) return lines;
        String trimmed = text.trim();
        if (trimmed.isEmpty()) return lines;
        if (maxW <= 1f) { lines.add(trimmed); return lines; }
        String[] words = trimmed.split("\\s+");
        StringBuilder cur = new StringBuilder();
        for (String word : words) {
            String cand = cur.length() == 0 ? word : cur + " " + word;
            if (paint.measureText(cand) <= maxW) {
                if (cur.length() > 0) cur.append(' ');
                cur.append(word);
                continue;
            }
            if (cur.length() > 0) {
                lines.add(cur.toString());
                cur.setLength(0);
            }
            // Word wider than the available line: split by characters.
            String rest = word;
            while (paint.measureText(rest) > maxW && rest.length() > 1) {
                int cut = rest.length() - 1;
                while (cut > 1 && paint.measureText(rest.substring(0, cut)) > maxW) --cut;
                lines.add(rest.substring(0, cut));
                rest = rest.substring(cut);
            }
            cur.append(rest);
        }
        if (cur.length() > 0) lines.add(cur.toString());
        if (lines.isEmpty()) lines.add(trimmed);
        return lines;
    }

    private void measureRow(Row r, float rowWidth) {
        final float innerW = Math.max(dp(80f), rowWidth - rowPadX() * 2f);
        final float gap = dp(14f);

        // Value / status chip: full text wrapped, never clipped.
        r.valueLines = new ArrayList<>();
        r.chipW = 0f;
        r.chipH = 0f;
        if (r.type != TYPE_TOGGLE && r.value != null && !r.value.trim().isEmpty()) {
            textPaint.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
            textPaint.setTextSize(valueSize());
            float maxChipW = Math.max(dp(96f), innerW * 0.52f);
            float textMaxW = Math.max(dp(52f), maxChipW - dp(24f));
            r.valueLines = wrapLines(r.value, textPaint, textMaxW);
            float widest = 0f;
            for (String line : r.valueLines) widest = Math.max(widest, textPaint.measureText(line));
            r.chipW = Math.min(innerW * 0.56f, Math.max(dp(64f), widest + dp(24f)));
            r.chipH = Math.max(dp(34f), r.valueLines.size() * valueLineH() + dp(14f));
        }

        // Label: wrapped to the remaining left column.
        textPaint.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        textPaint.setTextSize(labelSize());
        float controlW = r.type == TYPE_TOGGLE ? dp(56f) : r.chipW;
        float labelW = Math.max(dp(56f), innerW - controlW - (controlW > 0f ? gap : 0f));
        r.labelMaxW = labelW;
        r.labelLines = wrapLines(r.label == null ? "" : r.label, textPaint, labelW);
        float labelH = Math.max(1, r.labelLines.size()) * labelLineH();

        // Description: full wrap at full row width, all lines shown.
        smallPaint.setTypeface(Typeface.create("sans-serif", Typeface.NORMAL));
        smallPaint.setTextSize(descSize());
        r.descLines = wrapLines(r.desc == null ? "" : r.desc, smallPaint, innerW);
        r.descH = r.descLines.size() * descLineH();

        float controlH = r.type == TYPE_TOGGLE ? dp(31f) : r.chipH;
        r.topH = Math.max(labelH, Math.max(controlH, dp(34f)));
        r.sliderBlock = r.type == TYPE_SLIDER ? (r.descH > 0f ? dp(42f) : dp(31f)) : 0f;
        r.enabled = true;
    }

    private float rowMeasuredHeight(Row r) {
        float h = rowPadTop() + r.topH + rowPadBottom();
        if (r.type == TYPE_SLIDER) {
            h += r.sliderBlock;
            if (r.descH > 0f) h += r.descH + dp(2f);
        } else if (r.descH > 0f) {
            h += dp(10f) + r.descH;
        }
        return h;
    }

    private void layoutRects(int w, int h) {
        if (w <= 0 || h <= 0) return;
        width = w; height = h;
        final float margin = Math.max(dp(7f), Math.min(dp(18f), Math.min(w, h) * 0.035f));
        float panelW = Math.min(w - margin * 2f, dp(900f));
        float panelH = h - margin * 2f;
        float left = (w - panelW) * 0.5f;
        float top = (h - panelH) * 0.5f;
        panel.set(left, top, left + panelW, top + panelH);

        final float pad = dp(16f);
        final float headerH = dp(66f);
        closeRect.set(panel.right - pad - dp(44f), panel.top + dp(9f),
                panel.right - pad, panel.top + dp(53f));

        final float tabsTop = panel.top + headerH + dp(2f);
        final float tabsLeft = panel.left + pad;
        final float tabsRight = panel.right - pad;
        final float tabGap = dp(7f);
        final float tabH = dp(43f);
        final float rowW = tabsRight - tabsLeft;
        float listStart;
        if (rowW >= dp(520f)) {
            // Wide/landscape: all five tabs in one centered row.
            final float tabW = (rowW - tabGap * (TAB_COUNT - 1)) / TAB_COUNT;
            for (int i = 0; i < TAB_COUNT; ++i) {
                float x = tabsLeft + i * (tabW + tabGap);
                tabRects[i].set(x, tabsTop, x + tabW, tabsTop + tabH);
            }
            listStart = tabsTop + tabH + dp(14f);
        } else {
            // Narrow/portrait: 3 tabs on top + 2 centered below (same pill width).
            final float tabW = (rowW - tabGap * 2f) / 3f;
            for (int i = 0; i < 3; ++i) {
                float x = tabsLeft + i * (tabW + tabGap);
                tabRects[i].set(x, tabsTop, x + tabW, tabsTop + tabH);
            }
            final float secondRowTop = tabsTop + tabH + tabGap;
            final float secondRowWidth = tabW * 2f + tabGap;
            final float secondLeft = tabsLeft + (rowW - secondRowWidth) * 0.5f;
            for (int i = 0; i < 2; ++i) {
                float x = secondLeft + i * (tabW + tabGap);
                tabRects[3 + i].set(x, secondRowTop, x + tabW, secondRowTop + tabH);
            }
            listStart = secondRowTop + tabH + dp(14f);
        }

        listTop = listStart;
        final float footerH = dp(34f);
        listBottom = panel.bottom - footerH - dp(2f);
        viewLeft = panel.left + pad;
        viewRight = panel.right - pad - dp(9f);
        scrollTrack.set(panel.right - dp(9f), listTop, panel.right - dp(5f), listBottom);

        layoutTabContent(current);
    }

    private void layoutTabContent(TabState ts) {
        if (ts == null) return;
        final float rowWidth = Math.max(dp(120f), viewRight - viewLeft);
        ts.rowRects.clear();
        ts.sliderTrack.setEmpty();
        ts.sliderRow = -1;

        float total = 0f;
        for (int i = 0; i < ts.rows.size(); ++i) {
            Row r = ts.rows.get(i);
            measureRow(r, rowWidth);
            float rh = rowMeasuredHeight(r);
            total += rh;
            if (i + 1 < ts.rows.size()) total += rowGap();
        }
        ts.contentHeight = total;
        final float viewportH = Math.max(0f, listBottom - listTop);
        ts.maxScroll = Math.max(0f, ts.contentHeight - viewportH);
        if (ts.scrollY > ts.maxScroll) ts.scrollY = ts.maxScroll;
        if (ts.scrollY < 0f) ts.scrollY = 0f;

        float y = 0f;
        for (int i = 0; i < ts.rows.size(); ++i) {
            Row r = ts.rows.get(i);
            float rh = rowMeasuredHeight(r);
            RectF rr = new RectF(viewLeft, listTop + y - ts.scrollY, viewRight,
                    listTop + y + rh - ts.scrollY);
            ts.rowRects.add(rr);
            if (r.type == TYPE_SLIDER) {
                ts.sliderRow = i;
                float ty = rr.top + rowPadTop() + r.topH + dp(14f);
                ts.sliderTrack.set(rr.left + rowPadX() + dp(2f), ty,
                        rr.right - rowPadX() - dp(2f), ty + dp(8f));
            }
            y += rh + rowGap();
        }
    }

    public void redrawAfterExternalChange() {
        if (getVisibility() == VISIBLE) rebuild();
    }

    private void drawLines(Canvas c, List<String> lines, float x, float topY, float lineH,
                           Paint p, Paint.Align align, float alignX) {
        if (lines == null || lines.isEmpty()) return;
        Paint.FontMetrics fm = p.getFontMetrics();
        p.setTextAlign(align);
        float y = topY;
        for (String line : lines) {
            float baseline = y + lineH * 0.5f - (fm.ascent + fm.descent) * 0.5f;
            c.drawText(line, alignX, baseline, p);
            y += lineH;
        }
        p.setTextAlign(Paint.Align.LEFT);
    }

    // ---- Drawing -----------------------------------------------------------

    @Override
    protected void onDraw(Canvas c) {
        super.onDraw(c);
        final int w = getWidth(), h = getHeight();
        if (w <= 0 || h <= 0) return;
        if (current.rowRects.size() != current.rows.size()) layoutRects(w, h);

        bgPaint.setShader(null);
        bgPaint.setColor(0xAA000000);
        c.drawRect(0, 0, w, h, bgPaint);

        float radius = dp(26f);
        bgPaint.setColor(0x55000000);
        c.drawRoundRect(new RectF(panel.left + dp(2f), panel.top + dp(6f),
                panel.right + dp(2f), panel.bottom + dp(6f)), radius, radius, bgPaint);
        panelPaint.setShader(new LinearGradient(0, panel.top, 0, panel.bottom,
                0xF21B202C, 0xF20A0D14, Shader.TileMode.CLAMP));
        c.drawRoundRect(panel, radius, radius, panelPaint);
        panelPaint.setShader(null);
        borderPaint.setStyle(Paint.Style.STROKE);
        borderPaint.setStrokeWidth(dp(1.2f));
        borderPaint.setColor(0x40FFFFFF);
        c.drawRoundRect(panel, radius, radius, borderPaint);

        final float pad = dp(16f);
        final float left = panel.left + pad;
        final float top = panel.top + dp(12f);
        // Header
        textPaint.setTextAlign(Paint.Align.LEFT);
        textPaint.setTypeface(Typeface.create("sans-serif-black", Typeface.BOLD));
        textPaint.setColor(0xFFFFB45E);
        textPaint.setTextSize(dp(23.0f));
        c.drawText("RECOMP SETTINGS", left, top + dp(22f), textPaint);
        smallPaint.setTextAlign(Paint.Align.LEFT);
        smallPaint.setTypeface(Typeface.create("sans-serif", Typeface.NORMAL));
        smallPaint.setColor(0x99FFFFFF);
        smallPaint.setTextSize(dp(13.2f));
        c.drawText("Naruto Shippuden: Ultimate Ninja 5", left, top + dp(43f), smallPaint);

        // Close button
        float closePress = pressedClose && pressAnim > 0f ? pressAnim : 0f;
        int cSave = c.save();
        if (closePress > 0f)
            c.scale(1f - 0.07f * closePress, 1f - 0.07f * closePress,
                    closeRect.centerX(), closeRect.centerY());
        chipPaint.setColor(downClose ? 0x3AFFFFFF : 0x1FFFFFFF);
        c.drawRoundRect(closeRect, dp(13f), dp(13f), chipPaint);
        if (closePress > 0f) {
            chipPaint.setColor((((int) (0x30 * closePress)) << 24) | 0x00FFFFFF);
            c.drawRoundRect(closeRect, dp(13f), dp(13f), chipPaint);
        }
        borderPaint.setColor(0x33FFFFFF);
        borderPaint.setStrokeWidth(dp(1f));
        c.drawRoundRect(closeRect, dp(13f), dp(13f), borderPaint);
        textPaint.setColor(0xFFFFFFFF);
        textPaint.setTextSize(dp(17f));
        textPaint.setTypeface(Typeface.DEFAULT_BOLD);
        textPaint.setTextAlign(Paint.Align.CENTER);
        Paint.FontMetrics fm = textPaint.getFontMetrics();
        c.drawText("✕", closeRect.centerX(),
                closeRect.centerY() - (fm.ascent + fm.descent) * 0.5f, textPaint);
        textPaint.setTextAlign(Paint.Align.LEFT);
        c.restoreToCount(cSave);

        // Tabs
        for (int i = 0; i < TAB_COUNT; ++i) {
            RectF r = tabRects[i];
            boolean sel = i == current.tabIndex;
            float tp = (pressedTab == i) ? pressAnim : 0f;
            int tsave = c.save();
            if (tp > 0f) c.scale(1f - 0.06f * tp, 1f - 0.06f * tp, r.centerX(), r.centerY());
            chipPaint.setColor(sel ? 0x3DFFA94D : 0x14FFFFFF);
            c.drawRoundRect(r, dp(21f), dp(21f), chipPaint);
            if (tp > 0f) {
                chipPaint.setColor((((int) (0x2A * tp)) << 24) | 0x00FFFFFF);
                c.drawRoundRect(r, dp(21f), dp(21f), chipPaint);
            }
            if (sel) {
                borderPaint.setColor(0x88FFA94D);
                borderPaint.setStrokeWidth(dp(1.2f));
                c.drawRoundRect(r, dp(21f), dp(21f), borderPaint);
            }
            if (navActive && navArea == 0 && sel) {
                chipPaint.setColor(0x22FFFFFF);
                c.drawRoundRect(r, dp(21f), dp(21f), chipPaint);
                borderPaint.setColor(0xF2FFFFFF);
                borderPaint.setStrokeWidth(dp(2.2f));
                c.drawRoundRect(r, dp(21f), dp(21f), borderPaint);
            }
            textPaint.setColor(sel ? 0xFFFFD1A3 : 0xB3FFFFFF);
            textPaint.setTypeface(Typeface.create("sans-serif-medium", sel ? Typeface.BOLD : Typeface.NORMAL));
            float ts = dp(16.5f);
            textPaint.setTextSize(ts);
            float maxTW = Math.max(dp(18f), r.width() - dp(10f));
            float tw = textPaint.measureText(TABS[i]);
            if (tw > maxTW) {
                ts = Math.max(dp(9f), ts * maxTW / tw);
                textPaint.setTextSize(ts);
            }
            textPaint.setTextAlign(Paint.Align.CENTER);
            Paint.FontMetrics tfm = textPaint.getFontMetrics();
            c.drawText(TABS[i], r.centerX(),
                    r.centerY() - (tfm.ascent + tfm.descent) * 0.5f, textPaint);
            textPaint.setTextAlign(Paint.Align.LEFT);
            c.restoreToCount(tsave);
        }

        // Scrollable rows, clipped to the list viewport.
        final int save = c.save();
        c.clipRect(panel.left, listTop, panel.right, listBottom);
        final boolean transitioning = tabDragging || tabAnimating || pendingState != null;
        if (transitioning && pendingState != null) {
            float curOffset = transitionOffset;
            float incomingOffset = transitionOffset + transitionDir * slideWidth();
            int s1 = c.save();
            c.translate(curOffset, 0f);
            drawRowsContent(c, current, true);
            c.restoreToCount(s1);
            int s2 = c.save();
            c.translate(incomingOffset, 0f);
            drawRowsContent(c, pendingState, false);
            c.restoreToCount(s2);
        } else {
            drawRowsContent(c, current, true);
        }
        c.restoreToCount(save);

        // Scrollbar
        if (!transitioning && current.maxScroll > 0.5f) {
            float trackW = Math.max(dp(3.5f), scrollTrack.width());
            float vx = scrollTrack.centerX() - trackW * 0.5f;
            float vy = scrollTrack.top;
            float vh = Math.max(dp(10f), scrollTrack.bottom - scrollTrack.top);
            bgPaint.setColor(0x1FFFFFFF);
            c.drawRoundRect(new RectF(vx, vy, vx + trackW, vy + vh),
                    trackW * 0.5f, trackW * 0.5f, bgPaint);
            float viewportH = Math.max(1f, listBottom - listTop);
            float thumbH = Math.max(dp(32f), vh * viewportH / Math.max(viewportH, current.contentHeight));
            float thumbTravel = Math.max(0f, vh - thumbH);
            float thumbTop = vy + (current.maxScroll > 0f ? (current.scrollY / current.maxScroll) * thumbTravel : 0f);
            bgPaint.setColor(0x99FFFFFF);
            c.drawRoundRect(new RectF(vx - dp(0.5f), thumbTop, vx + trackW + dp(0.5f), thumbTop + thumbH),
                    trackW * 0.5f, trackW * 0.5f, bgPaint);
        }

        // Footer hint
        smallPaint.setTextAlign(Paint.Align.LEFT);
        smallPaint.setColor(0x66FFFFFF);
        smallPaint.setTextSize(dp(11.5f));
        String hint = "Deslize para rolar · horizontal troca de aba · jogo pausa no menu";
        if (current.maxScroll <= 0.5f)
            hint = "Deslize na horizontal para trocar de aba · toque para alterar";
        CharSequence hout = TextUtils.ellipsize(hint, smallPaint,
                Math.max(dp(40f), panel.width() - pad * 2f), TextUtils.TruncateAt.END);
        c.drawText(hout, 0, hout.length(), left, panel.bottom - dp(11f), smallPaint);
    }

    private void drawRowsContent(Canvas c, TabState ts, boolean allowPress) {
        for (int i = 0; i < ts.rows.size() && i < ts.rowRects.size(); ++i) {
            Row r = ts.rows.get(i);
            RectF rr = ts.rowRects.get(i);
            if (rr.bottom < listTop - dp(4f) || rr.top > listBottom + dp(4f)) continue;
            float pr = (allowPress && pressedRow == i && pressAnim > 0f) ? pressAnim : 0f;
            int rsave = c.save();
            if (pr > 0f) c.scale(1f - 0.022f * pr, 1f - 0.022f * pr, rr.centerX(), rr.centerY());
            drawRow(c, r, rr, ts.sliderTrack);
            if (pr > 0f) {
                float cr = dp(16f);
                chipPaint.setColor((((int) (0x24 * pr)) << 24) | 0x00FFFFFF);
                c.drawRoundRect(rr, cr, cr, chipPaint);
            }
            if (allowPress && navActive && navArea == 1 && i == focusedRow) {
                borderPaint.setColor(0xF2FFFFFF);
                borderPaint.setStrokeWidth(dp(2.2f));
                c.drawRoundRect(rr, dp(16f), dp(16f), borderPaint);
                borderPaint.setColor(0x66FFA94D);
                borderPaint.setStrokeWidth(dp(4.5f));
                RectF glow = new RectF(rr.left - dp(2f), rr.top - dp(2f),
                        rr.right + dp(2f), rr.bottom + dp(2f));
                c.drawRoundRect(glow, dp(18f), dp(18f), borderPaint);
            }
            c.restoreToCount(rsave);
        }
    }

    private void drawRow(Canvas c, Row r, RectF rr, RectF slider) {
        final float radius = dp(16f);
        chipPaint.setColor(0x12FFFFFF);
        c.drawRoundRect(rr, radius, radius, chipPaint);
        borderPaint.setColor(0x1AFFFFFF);
        borderPaint.setStrokeWidth(dp(1f));
        c.drawRoundRect(rr, radius, radius, borderPaint);

        final float padX = rowPadX();
        final float padTop = rowPadTop();
        final float innerLeft = rr.left + padX;
        final float innerRight = rr.right - padX;
        final float topCenterY = rr.top + padTop + r.topH * 0.5f;

        // Label (wrapped on the left).
        textPaint.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        textPaint.setColor(r.enabled ? 0xF2FFFFFF : 0x80FFFFFF);
        textPaint.setTextSize(labelSize());
        float labelBlockH = Math.max(1, r.labelLines.size()) * labelLineH();
        float labelTop = rr.top + padTop + Math.max(0f, (r.topH - labelBlockH) * 0.5f);
        drawLines(c, r.labelLines, innerLeft, labelTop, labelLineH(),
                textPaint, Paint.Align.LEFT, innerLeft);

        // Right control / status value, vertically centered in the top row.
        if (r.type == TYPE_TOGGLE) {
            float sw = dp(56f), sh = dp(31f);
            float sx = innerRight - sw;
            float sy = topCenterY - sh * 0.5f;
            RectF track = new RectF(sx, sy, sx + sw, sy + sh);
            Paint swPaint = accentPaint;
            swPaint.setShader(null);
            boolean on = r.checked;
            swPaint.setColor(on ? 0xFFFFA94D : 0x33FFFFFF);
            c.drawRoundRect(track, sh * 0.5f, sh * 0.5f, swPaint);
            float knobR = sh * 0.5f - dp(3.4f);
            float kx = on ? sx + sw - sh * 0.5f : sx + sh * 0.5f;
            swPaint.setColor(0xFFFFFFFF);
            c.drawCircle(kx, sy + sh * 0.5f, knobR, swPaint);
        } else if (r.valueLines != null && !r.valueLines.isEmpty()) {
            textPaint.setTypeface(Typeface.create("sans-serif-medium",
                    r.type == TYPE_SLIDER ? Typeface.BOLD : Typeface.NORMAL));
            textPaint.setTextSize(valueSize());
            float chipH = Math.max(dp(34f), r.chipH);
            float chipW = Math.max(dp(40f), r.chipW);
            float chipRight = innerRight;
            float chipLeft = chipRight - chipW;
            float chipTop = topCenterY - chipH * 0.5f;
            RectF chip = new RectF(chipLeft, chipTop, chipRight, chipTop + chipH);
            chipPaint.setColor(r.action != null ? 0x2EFFA94D : 0x1FFFFFFF);
            c.drawRoundRect(chip, chipH * 0.5f, chipH * 0.5f, chipPaint);
            textPaint.setColor(r.type == TYPE_SLIDER ? 0xFFFFC078
                    : r.action != null ? 0xFFFFC078 : 0xB3FFFFFF);
            float linesH = r.valueLines.size() * valueLineH();
            float linesTop = chipTop + (chipH - linesH) * 0.5f;
            drawLines(c, r.valueLines, chip.centerX(), linesTop, valueLineH(),
                    textPaint, Paint.Align.CENTER, chip.centerX());
        }

        // Slider track + knob.
        if (r.type == TYPE_SLIDER && slider != null && slider.width() > 0f) {
            float th = Math.max(dp(7f), slider.height());
            float cy = slider.centerY();
            bgPaint.setShader(null);
            bgPaint.setColor(0x33FFFFFF);
            c.drawRoundRect(new RectF(slider.left, cy - th * 0.5f, slider.right, cy + th * 0.5f),
                    th * 0.5f, th * 0.5f, bgPaint);
            float frac = Math.max(0f, Math.min(1f, r.sliderValue / 100f));
            float fillRight = slider.left + (slider.right - slider.left) * frac;
            bgPaint.setColor(0xFFFFA94D);
            if (fillRight > slider.left + th * 0.4f)
                c.drawRoundRect(new RectF(slider.left, cy - th * 0.5f, fillRight, cy + th * 0.5f),
                        th * 0.5f, th * 0.5f, bgPaint);
            float knobR = dp(13f);
            float kx = slider.left + (slider.right - slider.left) * frac;
            bgPaint.setColor(0xFFFFFFFF);
            c.drawCircle(kx, cy, knobR, bgPaint);
            bgPaint.setColor(0xFFFFA94D);
            c.drawCircle(kx, cy, knobR * 0.45f, bgPaint);
        }

        // Description / tip: every wrapped line is drawn (never clipped).
        if (r.descH > 0f && r.descLines != null && !r.descLines.isEmpty()) {
            smallPaint.setTypeface(Typeface.create("sans-serif", Typeface.NORMAL));
            smallPaint.setTextSize(descSize());
            smallPaint.setColor(r.enabled ? 0xB3FFFFFF : 0x55FFFFFF);
            float descTop;
            if (r.type == TYPE_SLIDER)
                descTop = rr.top + padTop + r.topH + dp(42f);
            else
                descTop = rr.top + padTop + r.topH + dp(10f);
            drawLines(c, r.descLines, innerLeft, descTop, descLineH(),
                    smallPaint, Paint.Align.LEFT, innerLeft);
        }
    }

    private int hitRow(float x, float y) {
        if (y < listTop || y > listBottom) return -1;
        for (int i = 0; i < current.rowRects.size() && i < current.rows.size(); ++i) {
            if (current.rowRects.get(i).contains(x, y)) return i;
        }
        return -1;
    }

    private void updateSlider(float x) {
        if (current.sliderRow < 0 || current.sliderRow >= current.rows.size()) return;
        Row r = current.rows.get(current.sliderRow);
        if (current.sliderTrack.width() <= 0f) return;
        float frac = (x - current.sliderTrack.left) / current.sliderTrack.width();
        frac = Math.max(0f, Math.min(1f, frac));
        int vol = Math.round(frac * 100f);
        if (prefs.getInt("volume", 100) == vol) return;
        prefs.edit().putInt("volume", vol).apply();
        r.sliderValue = vol;
        r.value = vol + "%";
        try { host.applyMenuSettings(); } catch (Throwable ignored) {}
        invalidate();
    }

    private void setScroll(float value) {
        float clamped = Math.max(0f, Math.min(current.maxScroll, value));
        if (Math.abs(clamped - current.scrollY) > 0.5f) {
            current.scrollY = clamped;
            layoutTabContent(current);
            invalidate();
        }
    }

    private void scrollFromBar(float y) {
        if (current.maxScroll <= 0f) return;
        float viewportH = Math.max(1f, listBottom - listTop);
        float thumbH = Math.max(dp(32f), viewportH * viewportH / Math.max(viewportH, current.contentHeight));
        float travel = Math.max(1f, (listBottom - listTop) - thumbH);
        float frac = (y - listTop - thumbH * 0.5f) / travel;
        frac = Math.max(0f, Math.min(1f, frac));
        setScroll(frac * current.maxScroll);
    }

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        final float x = e.getX(), y = e.getY();
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                if (tabAnimating) finishTabAnimationNow();
                if (navActive) { navActive = false; invalidate(); }
                stopFling();
                recycleVelocityTracker();
                velocityTracker = VelocityTracker.obtain();
                velocityTracker.addMovement(e);
                downX = x; downY = y; startScroll = current.scrollY;
                dragged = false;
                horizontalSwipe = false;
                downClose = closeRect.contains(x, y);
                downTab = -1; downRow = -1;
                for (int i = 0; i < TAB_COUNT; ++i) if (tabRects[i].contains(x, y)) downTab = i;
                pressedRow = -1; pressedTab = -1; pressedClose = false; pressDown = false;
                if (y >= listTop && y <= listBottom && current.maxScroll > 0.5f &&
                        x >= scrollTrack.left - dp(8f) && x <= panel.right) {
                    scrollbarDragging = true;
                    scrollFromBar(y);
                    return true;
                }
                downRow = hitRow(x, y);
                pressedRow = downRow;
                pressedTab = downTab;
                pressedClose = downClose;
                pressDown = (pressedRow >= 0 || pressedTab >= 0 || pressedClose);
                if (pressDown) beginPressAnim();
                if (downRow >= 0 && downRow < current.rows.size()
                        && current.rows.get(downRow).type == TYPE_SLIDER) {
                    if (y >= current.sliderTrack.top - dp(22f)
                            && y <= current.sliderTrack.bottom + dp(22f)) {
                        sliderDragging = true;
                        updateSlider(x);
                        invalidate();
                        return true;
                    }
                }
                invalidate();
                return true;
            case MotionEvent.ACTION_MOVE:
                if (velocityTracker != null) velocityTracker.addMovement(e);
                if (sliderDragging) {
                    updateSlider(x);
                    return true;
                }
                if (scrollbarDragging) {
                    scrollFromBar(y);
                    return true;
                }
                float dx = x - downX, dy = y - downY;
                if (tabDragging) {
                    int wantDir = dx < 0 ? 1 : dx > 0 ? -1 : transitionDir;
                    if (wantDir != transitionDir || pendingState == null) {
                        prepareTabTransition(wantDir, wrapTab(current.tabIndex + wantDir));
                    }
                    float lim = slideWidth();
                    transitionOffset = Math.max(-lim, Math.min(lim, dx));
                    invalidate();
                    return true;
                }
                if (!horizontalSwipe && !dragged && Math.abs(dx) > touchSlop
                        && Math.abs(dx) > Math.abs(dy) * 1.25f) {
                    horizontalSwipe = true;
                    tabDragging = true;
                    dragged = false;
                    downRow = -1; downTab = -1; downClose = false;
                    pressedRow = -1; pressedTab = -1; pressedClose = false;
                    pressDown = false;
                    if (pressAnim > 0f) beginPressAnim();
                    int dir = dx < 0 ? 1 : -1;
                    prepareTabTransition(dir, wrapTab(current.tabIndex + dir));
                    float lim = slideWidth();
                    transitionOffset = Math.max(-lim, Math.min(lim, dx));
                    invalidate();
                    return true;
                }
                if (!dragged && (Math.abs(dx) > touchSlop || Math.abs(dy) > touchSlop)) {
                    if (Math.abs(dy) >= Math.abs(dx) || Math.abs(dy) > touchSlop * 0.6f) {
                        dragged = true;
                        downRow = -1;
                        downTab = -1;
                        downClose = false;
                        pressedRow = -1; pressedTab = -1; pressedClose = false;
                        pressDown = false;
                        if (pressAnim > 0f) beginPressAnim();
                    }
                }
                if (dragged) setScroll(startScroll - dy);
                return true;
            case MotionEvent.ACTION_UP: {
                float upVelocityY = 0f, upVelocityX = 0f;
                if (velocityTracker != null) {
                    velocityTracker.addMovement(e);
                    velocityTracker.computeCurrentVelocity(1000, dp(12000f));
                    upVelocityY = velocityTracker.getYVelocity();
                    upVelocityX = velocityTracker.getXVelocity();
                }
                pressDown = false;
                if (pressAnim > 0f) beginPressAnim();
                if (sliderDragging) {
                    sliderDragging = false;
                    prefs.edit().putInt("volume", Math.max(0, Math.min(100, prefs.getInt("volume", 100)))).apply();
                    GameSettingsIni.writeFromPrefs(getContext(), prefs);
                    try { host.applyMenuSettings(); } catch (Throwable ignored) {}
                    rebuild();
                    recycleVelocityTracker();
                    return true;
                }
                if (scrollbarDragging) {
                    scrollbarDragging = false;
                    recycleVelocityTracker();
                    return true;
                }
                if (tabDragging) {
                    float sdx = x - downX;
                    float lim = slideWidth();
                    boolean far = Math.abs(sdx) > lim * 0.20f;
                    boolean fast = Math.abs(upVelocityX) > dp(420f)
                            && ((sdx < 0 && upVelocityX < 0) || (sdx > 0 && upVelocityX > 0));
                    boolean sameDir = (sdx < 0 && transitionDir > 0) || (sdx > 0 && transitionDir < 0);
                    if (pendingState != null && sameDir && (far || fast)) {
                        startTabSwitchAnimation(pendingTab, transitionOffset);
                    } else {
                        snapBackTab(transitionOffset);
                    }
                    horizontalSwipe = false;
                    pressedTab = -1; pressedRow = -1; pressedClose = false;
                    recycleVelocityTracker();
                    return true;
                }
                if (horizontalSwipe) {
                    horizontalSwipe = false;
                    recycleVelocityTracker();
                    return true;
                }
                if (!dragged) {
                    if (downClose && closeRect.contains(x, y)) {
                        host.closeRecompMenu();
                    } else if (downTab >= 0 && tabRects[downTab].contains(x, y)) {
                        int t = downTab;
                        pressedTab = -1;
                        if (t != current.tabIndex) {
                            stopFling();
                            startTabSwitchAnimation(t, 0f);
                        } else {
                            invalidate();
                        }
                    } else if (downRow >= 0 && downRow < current.rows.size()) {
                        RectF rr = current.rowRects.get(downRow);
                        if (y >= listTop && y <= listBottom && rr.contains(x, y)) {
                            Row r = current.rows.get(downRow);
                            if (r.action != null) {
                                r.action.run();
                                invalidate();
                            }
                        }
                    }
                } else if (Math.abs(upVelocityY) > dp(70f)) {
                    fling(-upVelocityY);
                }
                downClose = false;
                downTab = -1;
                downRow = -1;
                dragged = false;
                horizontalSwipe = false;
                sliderDragging = false;
                scrollbarDragging = false;
                recycleVelocityTracker();
                return true;
            }
            case MotionEvent.ACTION_CANCEL:
                if (tabDragging) {
                    tabDragging = false;
                    horizontalSwipe = false;
                    snapBackTab(transitionOffset);
                }
                downClose = false;
                downTab = -1;
                downRow = -1;
                dragged = false;
                horizontalSwipe = false;
                sliderDragging = false;
                scrollbarDragging = false;
                pressDown = false;
                if (pressAnim > 0f) beginPressAnim();
                recycleVelocityTracker();
                invalidate();
                return true;
        }
        return true;
    }

    private static int wrapTab(int t) {
        return ((t % TAB_COUNT) + TAB_COUNT) % TAB_COUNT;
    }
}
