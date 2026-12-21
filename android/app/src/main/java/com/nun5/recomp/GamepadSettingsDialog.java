package com.nun5.recomp;

import android.Manifest;
import android.app.Activity;
import android.app.Dialog;
import android.bluetooth.BluetoothDevice;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.graphics.Rect;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowManager;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.lang.ref.WeakReference;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/** Device selection (USB/Bluetooth, including unpaired discovered devices) and button remapping. */
final class GamepadSettingsDialog {
    static final int REQ_BLUETOOTH_PERMISSIONS = 5512;
    private static WeakReference<Activity> pendingActivity;
    private static Runnable pendingBluetoothAction;

    private GamepadSettingsDialog() {}

    private static float dp(Context ctx, float v) {
        return v * ctx.getResources().getDisplayMetrics().density;
    }

    private static GradientDrawable rounded(int color, int strokeColor, float radiusDp, float density) {
        GradientDrawable g = new GradientDrawable();
        g.setColor(color);
        g.setCornerRadius(radiusDp * density);
        if (strokeColor != 0) g.setStroke(Math.max(1, Math.round(density)), strokeColor);
        return g;
    }

    static void ensureBluetoothPermissions(Activity activity, Runnable onReady) {
        if (activity == null) { if (onReady != null) onReady.run(); return; }
        List<String> needed = new ArrayList<>();
        try {
            if (Build.VERSION.SDK_INT >= 31) {
                if (activity.checkSelfPermission(Manifest.permission.BLUETOOTH_SCAN)
                        != PackageManager.PERMISSION_GRANTED)
                    needed.add(Manifest.permission.BLUETOOTH_SCAN);
                if (activity.checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT)
                        != PackageManager.PERMISSION_GRANTED)
                    needed.add(Manifest.permission.BLUETOOTH_CONNECT);
            } else {
                if (activity.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION)
                        != PackageManager.PERMISSION_GRANTED)
                    needed.add(Manifest.permission.ACCESS_FINE_LOCATION);
            }
        } catch (Throwable ignored) {}
        if (needed.isEmpty()) {
            if (onReady != null) onReady.run();
            return;
        }
        pendingActivity = new WeakReference<>(activity);
        pendingBluetoothAction = onReady;
        try {
            activity.requestPermissions(needed.toArray(new String[0]), REQ_BLUETOOTH_PERMISSIONS);
        } catch (Throwable t) {
            pendingBluetoothAction = null;
            if (onReady != null) onReady.run();
        }
    }

    static void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        if (requestCode != REQ_BLUETOOTH_PERMISSIONS) return;
        Runnable r = pendingBluetoothAction;
        pendingBluetoothAction = null;
        pendingActivity = null;
        if (r != null) r.run();
    }

    static void showDeviceChooser(final Activity activity, final MenuHost host,
                                  final int player, final Runnable onChanged) {
        if (activity == null || activity.isFinishing()) return;
        ensureBluetoothPermissions(activity, () -> {
            if (activity.isFinishing()) return;
            new DeviceChooserDialog(activity, host, player, onChanged).show();
        });
    }

    private static final class Option {
        String key;
        String name;
        String label;
        BluetoothGamepadScanner.FoundDevice bt;
        boolean previous;
    }

    private static final class DeviceChooserDialog extends Dialog {
        private final Activity activity;
        private final MenuHost host;
        private final Runnable onChanged;
        private final SharedPreferences prefs;
        private final int player;
        private final float density;
        private final GamepadUiInput uiInput;
        private final List<Option> options = new ArrayList<>();
        private final List<TextView> rowViews = new ArrayList<>();
        private BluetoothGamepadScanner scanner;
        private List<BluetoothGamepadScanner.FoundDevice> btDevices = new ArrayList<>();
        private boolean btScanning = false, btEnabled = false, btDenied = false;
        private LinearLayout listContainer;
        private ScrollView scrollView;
        private TextView statusView;
        private int focusedIndex = 0;
        private String focusedKey = "";

        DeviceChooserDialog(Activity activity, MenuHost host, int player, Runnable onChanged) {
            super(activity);
            this.activity = activity;
            this.host = host;
            this.onChanged = onChanged;
            this.prefs = activity.getSharedPreferences(RecompMenuView.PREFS, 0);
            this.player = player == 2 ? 2 : 1;
            this.density = activity.getResources().getDisplayMetrics().density;
            this.uiInput = new GamepadUiInput(action -> {
                if (action == GamepadUiInput.ACTION_BACK) { dismiss(); return true; }
                if (action == GamepadUiInput.ACTION_CONFIRM) {
                    chooseFocused();
                    return true;
                }
                if (action == GamepadUiInput.ACTION_UP || action == GamepadUiInput.ACTION_LEFT) {
                    moveFocus(-1); return true;
                }
                if (action == GamepadUiInput.ACTION_DOWN || action == GamepadUiInput.ACTION_RIGHT) {
                    moveFocus(1); return true;
                }
                return false;
            });
            GamepadManager.ensureDefaults(prefs);
            buildUi();
            focusedKey = GamepadManager.getDevicePref(prefs, player);
            rebuildOptions();
            setOnDismissListener(d -> {
                if (scanner != null) scanner.stop();
                uiInput.reset();
                if (onChanged != null) onChanged.run();
            });
        }

        private void buildUi() {
            LinearLayout root = new LinearLayout(activity);
            root.setOrientation(LinearLayout.VERTICAL);
            int pad = Math.round(dp(activity, 16));
            root.setPadding(pad, pad, pad, pad);
            root.setBackground(rounded(0xF21B202C, 0x40FFFFFF, 22f, density));

            TextView title = new TextView(activity);
            title.setText("Controle do Jogador " + player);
            title.setTextSize(21f);
            title.setTextColor(0xFFFFB45E);
            title.setTypeface(Typeface.create("sans-serif-black", Typeface.BOLD));
            root.addView(title);

            TextView msg = new TextView(activity);
            msg.setText("Escolha o controle USB/Bluetooth do Jogador " + player
                    + ". Cada controle fica exclusivo de um jogador; escolher o mesmo aparelho do outro jogador troca as atribuições."
                    + "\nLista = conectados USB/Bluetooth + controles Bluetooth encontrados, mesmo não pareados."
                    + "\nD-Pad/analógico: navegar · A: escolher · B: fechar");
            msg.setTextSize(13f);
            msg.setTextColor(0xCFFFFFFF);
            msg.setLineSpacing(dp(activity, 2), 1f);
            LinearLayout.LayoutParams mlp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            mlp.topMargin = Math.round(dp(activity, 6));
            mlp.bottomMargin = Math.round(dp(activity, 6));
            root.addView(msg, mlp);

            statusView = new TextView(activity);
            statusView.setTextSize(12.5f);
            statusView.setTextColor(0xFFFFC078);
            LinearLayout.LayoutParams stlp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            stlp.bottomMargin = Math.round(dp(activity, 8));
            root.addView(statusView, stlp);

            scrollView = new ScrollView(activity);
            listContainer = new LinearLayout(activity);
            listContainer.setOrientation(LinearLayout.VERTICAL);
            scrollView.addView(listContainer, new ScrollView.LayoutParams(
                    ScrollView.LayoutParams.MATCH_PARENT, ScrollView.LayoutParams.WRAP_CONTENT));
            android.util.DisplayMetrics dm = activity.getResources().getDisplayMetrics();
            LinearLayout.LayoutParams slp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, Math.round(dm.heightPixels * 0.48f));
            root.addView(scrollView, slp);

            TextView close = new TextView(activity);
            close.setText("Fechar");
            close.setTextSize(14f);
            close.setTextColor(0xE6FFFFFF);
            close.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
            close.setGravity(Gravity.CENTER);
            close.setPadding(Math.round(dp(activity, 12)), Math.round(dp(activity, 12)),
                    Math.round(dp(activity, 12)), Math.round(dp(activity, 12)));
            close.setBackground(rounded(0x1FFFFFFF, 0x33FFFFFF, 13f, density));
            close.setOnClickListener(v -> dismiss());
            LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            clp.topMargin = Math.round(dp(activity, 8));
            root.addView(close, clp);

            setContentView(root);
            scanner = new BluetoothGamepadScanner(activity, (devices, scanning, enabled, permissionDenied) -> {
                if (isShowing()) {
                    btDevices = devices;
                    btScanning = scanning;
                    btEnabled = enabled;
                    btDenied = permissionDenied;
                    rebuildOptions();
                }
            });
        }

        private Option makeOption(String key, String name, String label,
                                  BluetoothGamepadScanner.FoundDevice bt, boolean previous) {
            Option o = new Option();
            o.key = key;
            o.name = name == null ? "" : name;
            o.label = label;
            o.bt = bt;
            o.previous = previous;
            return o;
        }

        private void rebuildOptions() {
            String current = GamepadManager.getDevicePref(prefs, player);
            String storedName = GamepadManager.getDeviceNamePref(prefs, player);
            List<GamepadManager.DeviceInfo> connected = GamepadManager.connectedDevices(activity);
            boolean currentIsBt = GamepadManager.isBluetoothKey(current);
            boolean currentConnected = false;

            options.clear();
            options.add(makeOption(GamepadManager.DEVICE_AUTO, "",
                    "Automático (primeiro controle livre)", null, false));
            options.add(makeOption(GamepadManager.DEVICE_NONE, "",
                    "Nenhum (não usar controle)", null, false));

            // Currently connected USB/Bluetooth controllers (InputManager).
            for (GamepadManager.DeviceInfo d : connected) {
                boolean prev = d.key.equals(current)
                        || (currentIsBt && !storedName.isEmpty() && d.name.equalsIgnoreCase(storedName));
                if (prev) currentConnected = true;
                String lbl = d.name + " · conectado"
                        + (prev ? " · usado anteriormente" : "");
                options.add(makeOption(d.key, d.name, lbl, null, prev));
            }

            boolean btHasStoredName = false;
            if (!storedName.isEmpty()) {
                for (BluetoothGamepadScanner.FoundDevice bt : btDevices) {
                    if (bt.name != null && storedName.equalsIgnoreCase(bt.name)) {
                        btHasStoredName = true;
                        break;
                    }
                }
            }
            // Previously used controller even if currently disconnected/unknown.
            // If it is also in the Bluetooth discovery list, that row already
            // carries the "usado anteriormente" annotation.
            if (!current.equals(GamepadManager.DEVICE_AUTO)
                    && !current.equals(GamepadManager.DEVICE_NONE)
                    && !currentConnected && !btHasStoredName) {
                String name = storedName.isEmpty() ? "Controle anterior" : storedName;
                String lbl = name + " · usado anteriormente"
                        + (currentIsBt ? " · Bluetooth" : " · desconectado");
                options.add(makeOption(current, storedName, lbl, null, true));
            }

            // Bluetooth discovery results (even unpaired devices).
            for (BluetoothGamepadScanner.FoundDevice bt : btDevices) {
                boolean alreadyConnected = false;
                for (GamepadManager.DeviceInfo d : connected) {
                    if (bt.name != null && d.name != null && bt.name.equalsIgnoreCase(d.name)) {
                        alreadyConnected = true;
                        break;
                    }
                }
                if (alreadyConnected) continue;
                String key = "bt:" + bt.address;
                boolean prev = key.equals(current)
                        || (currentIsBt && !storedName.isEmpty()
                                && bt.name != null && storedName.equalsIgnoreCase(bt.name));
                String lbl = bt.name + (bt.bonded
                        ? " · Bluetooth pareado" : " · Bluetooth encontrado (não pareado)")
                        + (prev ? " · usado anteriormente" : "");
                options.add(makeOption(key, bt.name, lbl, bt, prev));
            }

            // Preserve focus by key when the list updates live.
            int focus = -1;
            for (int i = 0; i < options.size(); ++i) {
                if (options.get(i).key.equals(focusedKey)) { focus = i; break; }
            }
            if (focus < 0) {
                for (int i = 0; i < options.size(); ++i) {
                    if (options.get(i).key.equals(current)) { focus = i; break; }
                }
            }
            if (focus < 0) focus = 0;
            focusedIndex = focus;
            focusedKey = options.get(focusedIndex).key;

            if (statusView != null) {
                String s;
                if (btDenied) s = "Permissão Bluetooth não concedida — mostrando controles já conectados.";
                else if (!BluetoothGamepadScanner.hasBluetoothPermissions(activity))
                    s = "Permissão Bluetooth pendente — mostrando controles já conectados.";
                else if (!btEnabled) s = "Bluetooth desligado — ligue para encontrar controles Bluetooth.";
                else if (btScanning) s = "Buscando controles Bluetooth...";
                else s = "Busca Bluetooth concluída.";
                s += "  Conectados agora: " + connected.size() + " · Bluetooth encontrados: " + btDevices.size();
                statusView.setText(s);
            }
            rebuildRows();
            if (scanner != null && !scannerStarted()) {
                scannerStarted = true;
                scanner.start();
            }
        }

        private boolean scannerStarted = false;

        private boolean scannerStarted() { return scannerStarted; }

        private void rebuildRows() {
            listContainer.removeAllViews();
            rowViews.clear();
            for (int i = 0; i < options.size(); ++i) {
                final int index = i;
                Option o = options.get(i);
                TextView row = new TextView(activity);
                row.setText(o.label);
                row.setTextSize(14.5f);
                row.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
                int rp = Math.round(dp(activity, 11));
                row.setPadding(rp, rp, rp, rp);
                row.setOnClickListener(v -> {
                    focusedIndex = index;
                    focusedKey = o.key;
                    chooseOption(o);
                });
                LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                rlp.bottomMargin = Math.round(dp(activity, 6));
                listContainer.addView(row, rlp);
                rowViews.add(row);
            }
            refreshRowVisuals();
        }

        private void refreshRowVisuals() {
            for (int i = 0; i < options.size() && i < rowViews.size(); ++i) {
                Option o = options.get(i);
                TextView row = rowViews.get(i);
                row.setText((i == focusedIndex ? "▶  " : "   ") + o.label);
                row.setTextColor(i == focusedIndex ? 0xFFFFD1A3 : 0xF2FFFFFF);
                row.setTypeface(Typeface.create("sans-serif-medium",
                        i == focusedIndex ? Typeface.BOLD : Typeface.NORMAL));
                if (i == focusedIndex) {
                    row.setBackground(rounded(0x3DFFA94D, 0xFFFFE0B2, 13f, density));
                } else if (o.previous) {
                    row.setBackground(rounded(0x1FFFA94D, 0x55FFA94D, 13f, density));
                } else {
                    row.setBackground(rounded(0x12FFFFFF, 0x1AFFFFFF, 13f, density));
                }
            }
        }

        private void moveFocus(int delta) {
            if (options.isEmpty()) return;
            focusedIndex = (focusedIndex + delta + options.size()) % options.size();
            focusedKey = options.get(focusedIndex).key;
            refreshRowVisuals();
            if (focusedIndex < rowViews.size()) {
                TextView row = rowViews.get(focusedIndex);
                try { row.requestRectangleOnScreen(new Rect(0, 0, row.getWidth(), row.getHeight()), true); }
                catch (Throwable ignored) {}
            }
        }

        private void chooseFocused() {
            if (focusedIndex >= 0 && focusedIndex < options.size())
                chooseOption(options.get(focusedIndex));
        }

        private void chooseOption(Option o) {
            if (o.key.equals(GamepadManager.DEVICE_AUTO) || o.key.equals(GamepadManager.DEVICE_NONE)) {
                GamepadManager.assignDevice(activity, prefs, player, o.key, "");
            } else if (GamepadManager.isBluetoothKey(o.key)) {
                GamepadManager.assignDevice(activity, prefs, player, o.key, o.name);
                BluetoothGamepadScanner.FoundDevice bt = o.bt;
                if (bt == null && scanner != null) {
                    bt = scanner.findByAddress(GamepadManager.bluetoothAddress(o.key));
                }
                if (bt != null && bt.device != null) {
                    try {
                        if (bt.device.getBondState() != BluetoothDevice.BOND_BONDED) {
                            boolean started = bt.device.createBond();
                            Toast.makeText(activity, "Jogador " + player + ": " + o.name
                                    + " — pareando pelo Android...", Toast.LENGTH_LONG).show();
                        } else {
                            Toast.makeText(activity, "Jogador " + player + ": " + o.name
                                    + " — conecte/ative o controle no Bluetooth do Android.",
                                    Toast.LENGTH_LONG).show();
                        }
                    } catch (Throwable t) {
                        Toast.makeText(activity, "Jogador " + player + ": " + o.name
                                + " — selecione e pareie em Configurações > Bluetooth.",
                                Toast.LENGTH_LONG).show();
                    }
                } else {
                    Toast.makeText(activity, "Jogador " + player + ": " + o.name,
                            Toast.LENGTH_SHORT).show();
                }
            } else {
                GamepadManager.assignDevice(activity, prefs, player, o.key, o.name);
                Toast.makeText(activity, "Jogador " + player + ": " + o.name,
                        Toast.LENGTH_SHORT).show();
            }
            try { host.applyMenuSettings(); } catch (Throwable ignored) {}
            if (onChanged != null) onChanged.run();
            DiagnosticsLogger.appendEvent(activity, "INPUT",
                    "Jogador " + player + " -> " + o.key + " (" + o.name + ")");
            dismiss();
        }

        @Override
        public boolean dispatchKeyEvent(KeyEvent event) {
            if (GamepadManager.isGamepadEvent(event) || event != null) {
                if (uiInput.handleKeyEvent(event, true)) return true;
            }
            return super.dispatchKeyEvent(event);
        }

        @Override
        public boolean dispatchGenericMotionEvent(MotionEvent event) {
            if (GamepadManager.isGamepadMotion(event)) {
                uiInput.handleGenericMotion(event, true);
                return true;
            }
            return super.dispatchGenericMotionEvent(event);
        }

        @Override
        public void show() {
            super.show();
            try {
                Window w = getWindow();
                if (w != null) {
                    w.setBackgroundDrawable(new ColorDrawable(0x00000000));
                    android.util.DisplayMetrics dm = activity.getResources().getDisplayMetrics();
                    int width = Math.min(dm.widthPixels, Math.max(Math.round(dp(activity, 360)),
                            Math.round(dm.widthPixels * 0.94f)));
                    int height = Math.min(dm.heightPixels - Math.round(dp(activity, 32)),
                            Math.round(dm.heightPixels * 0.90f));
                    w.setLayout(width, height);
                    w.setGravity(Gravity.CENTER);
                }
            } catch (Throwable ignored) {}
        }
    }

    static void showRemapDialog(Activity activity, MenuHost host, int player, Runnable onChanged) {
        if (activity == null || activity.isFinishing()) return;
        RemapDialog dialog = new RemapDialog(activity, host, player, onChanged);
        dialog.show();
    }

    private static final class RemapDialog extends Dialog {
        private final Activity activity;
        private final MenuHost host;
        private final SharedPreferences prefs;
        private final Runnable onChanged;
        private final float density;
        private final GamepadUiInput uiInput;
        private int player;
        private int capturing = -1;
        private int navFocus = 0; // 0..15 rows, 16 restore default, 17 close
        private TextView titleView;
        private TextView subtitleView;
        private TextView statusView;
        private TextView player1Chip;
        private TextView player2Chip;
        private LinearLayout rowsContainer;
        private ScrollView scrollView;
        private TextView resetButton;
        private TextView closeButton;
        private final List<LinearLayout> rowViews = new ArrayList<>();
        private final List<TextView> valueViews = new ArrayList<>();

        RemapDialog(Activity activity, MenuHost host, int player, Runnable onChanged) {
            super(activity);
            this.activity = activity;
            this.host = host;
            this.prefs = activity.getSharedPreferences(RecompMenuView.PREFS, 0);
            this.onChanged = onChanged;
            this.player = player == 2 ? 2 : 1;
            this.density = activity.getResources().getDisplayMetrics().density;
            this.uiInput = new GamepadUiInput(action -> {
                if (capturing >= 0) return false;
                if (action == GamepadUiInput.ACTION_BACK) { dismiss(); return true; }
                if (action == GamepadUiInput.ACTION_PREV_TAB) { switchPlayer(3 - player); return true; }
                if (action == GamepadUiInput.ACTION_NEXT_TAB) { switchPlayer(3 - player); return true; }
                if (action == GamepadUiInput.ACTION_UP) { moveFocus(-1); return true; }
                if (action == GamepadUiInput.ACTION_DOWN) { moveFocus(1); return true; }
                if (action == GamepadUiInput.ACTION_CONFIRM) { activateFocused(); return true; }
                return action == GamepadUiInput.ACTION_LEFT || action == GamepadUiInput.ACTION_RIGHT;
            });
            GamepadManager.ensureDefaults(prefs);
            buildContentView();
            setOnDismissListener(d -> {
                capturing = -1;
                uiInput.reset();
                if (onChanged != null) onChanged.run();
            });
        }

        private void switchPlayer(int newPlayer) {
            if (newPlayer == player) return;
            player = newPlayer;
            capturing = -1;
            rebuildRows();
            updateHeader();
            statusView.setText("Toque em um comando ou use o controle para remapear o Jogador " + player + ".");
        }

        private TextView makeChip(String text) {
            TextView tv = new TextView(activity);
            tv.setText(text);
            tv.setTextSize(14f);
            tv.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
            tv.setGravity(Gravity.CENTER);
            tv.setPadding(Math.round(dp(activity, 14)), Math.round(dp(activity, 8)),
                    Math.round(dp(activity, 14)), Math.round(dp(activity, 8)));
            tv.setOnClickListener(v -> switchPlayer(text.contains("2") ? 2 : 1));
            return tv;
        }

        private void buildContentView() {
            LinearLayout root = new LinearLayout(activity);
            root.setOrientation(LinearLayout.VERTICAL);
            int pad = Math.round(dp(activity, 16));
            root.setPadding(pad, pad, pad, pad);
            root.setBackground(rounded(0xF21B202C, 0x40FFFFFF, 22f, density));

            titleView = new TextView(activity);
            titleView.setText("Remapear controles");
            titleView.setTextSize(21f);
            titleView.setTextColor(0xFFFFB45E);
            titleView.setTypeface(Typeface.create("sans-serif-black", Typeface.BOLD));
            root.addView(titleView);

            subtitleView = new TextView(activity);
            subtitleView.setTextSize(12.5f);
            subtitleView.setTextColor(0x99FFFFFF);
            LinearLayout.LayoutParams slp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            slp.topMargin = Math.round(dp(activity, 3));
            slp.bottomMargin = Math.round(dp(activity, 10));
            subtitleView.setLayoutParams(slp);
            root.addView(subtitleView);

            LinearLayout chips = new LinearLayout(activity);
            chips.setOrientation(LinearLayout.HORIZONTAL);
            player1Chip = makeChip("Jogador 1");
            player2Chip = makeChip("Jogador 2");
            LinearLayout.LayoutParams c1 = new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            c1.rightMargin = Math.round(dp(activity, 6));
            chips.addView(player1Chip, c1);
            LinearLayout.LayoutParams c2 = new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            c2.leftMargin = Math.round(dp(activity, 6));
            chips.addView(player2Chip, c2);
            LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            clp.bottomMargin = Math.round(dp(activity, 10));
            root.addView(chips, clp);

            statusView = new TextView(activity);
            statusView.setTextSize(13f);
            statusView.setTextColor(0xFFFFC078);
            statusView.setLineSpacing(dp(activity, 2), 1f);
            LinearLayout.LayoutParams stlp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            stlp.bottomMargin = Math.round(dp(activity, 8));
            statusView.setLayoutParams(stlp);
            root.addView(statusView);

            scrollView = new ScrollView(activity);
            rowsContainer = new LinearLayout(activity);
            rowsContainer.setOrientation(LinearLayout.VERTICAL);
            scrollView.addView(rowsContainer, new ScrollView.LayoutParams(
                    ScrollView.LayoutParams.MATCH_PARENT, ScrollView.LayoutParams.WRAP_CONTENT));
            LinearLayout.LayoutParams scrollLp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f);
            root.addView(scrollView, scrollLp);

            LinearLayout footer = new LinearLayout(activity);
            footer.setOrientation(LinearLayout.HORIZONTAL);
            LinearLayout.LayoutParams flp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            flp.topMargin = Math.round(dp(activity, 10));

            resetButton = new TextView(activity);
            resetButton.setText("Restaurar padrão");
            resetButton.setTextSize(14f);
            resetButton.setTextColor(0xE6FFFFFF);
            resetButton.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
            resetButton.setGravity(Gravity.CENTER);
            resetButton.setPadding(Math.round(dp(activity, 12)), Math.round(dp(activity, 12)),
                    Math.round(dp(activity, 12)), Math.round(dp(activity, 12)));
            resetButton.setOnClickListener(v -> {
                navFocus = 16;
                doReset();
            });
            LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            rlp.rightMargin = Math.round(dp(activity, 6));
            footer.addView(resetButton, rlp);

            closeButton = new TextView(activity);
            closeButton.setText("Fechar");
            closeButton.setTextSize(14f);
            closeButton.setTextColor(0xFF201006);
            closeButton.setTypeface(Typeface.create("sans-serif-black", Typeface.BOLD));
            closeButton.setGravity(Gravity.CENTER);
            closeButton.setPadding(Math.round(dp(activity, 12)), Math.round(dp(activity, 12)),
                    Math.round(dp(activity, 12)), Math.round(dp(activity, 12)));
            closeButton.setOnClickListener(v -> {
                navFocus = 17;
                dismiss();
            });
            LinearLayout.LayoutParams clo = new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            clo.leftMargin = Math.round(dp(activity, 6));
            footer.addView(closeButton, clo);
            root.addView(footer, flp);

            setContentView(root);
            rebuildRows();
            updateHeader();
            statusView.setText("Toque em um comando ou use o controle para remapear o Jogador " + player
                    + ". D-Pad navega · A captura · B volta · L1/R1 troca jogador.");
        }

        private void doReset() {
            capturing = -1;
            GamepadManager.resetMaps(prefs, player);
            GameSettingsIni.writeFromPrefs(activity, prefs);
            try { host.applyMenuSettings(); } catch (Throwable ignored) {}
            if (onChanged != null) onChanged.run();
            rebuildRows();
            statusView.setText("Mapeamento do Jogador " + player + " restaurado ao padrão.");
        }

        private void moveFocus(int delta) {
            navFocus = (navFocus + delta + 18) % 18;
            refreshFocusVisuals();
            if (navFocus < rowViews.size()) {
                View row = rowViews.get(navFocus);
                try { row.requestRectangleOnScreen(new Rect(0, 0, row.getWidth(), row.getHeight()), true); }
                catch (Throwable ignored) {}
            }
        }

        private void activateFocused() {
            if (navFocus >= 0 && navFocus < GamepadManager.BUTTON_COUNT) startCapture(navFocus);
            else if (navFocus == 16) doReset();
            else if (navFocus == 17) dismiss();
        }

        private void updateHeader() {
            subtitleView.setText("Jogador " + player + " · Controle: "
                    + GamepadManager.assignedLabel(activity, prefs, player));
            boolean p1 = player == 1;
            player1Chip.setTextColor(p1 ? 0xFFFFD1A3 : 0xB3FFFFFF);
            player1Chip.setBackground(p1
                    ? rounded(0x3DFFA94D, 0x88FFA94D, 16f, density)
                    : rounded(0x14FFFFFF, 0x22FFFFFF, 16f, density));
            player2Chip.setTextColor(!p1 ? 0xFFFFD1A3 : 0xB3FFFFFF);
            player2Chip.setBackground(!p1
                    ? rounded(0x3DFFA94D, 0x88FFA94D, 16f, density)
                    : rounded(0x14FFFFFF, 0x22FFFFFF, 16f, density));
        }

        private void rebuildRows() {
            rowsContainer.removeAllViews();
            rowViews.clear();
            valueViews.clear();
            for (int i = 0; i < GamepadManager.BUTTON_COUNT; ++i) {
                final int index = i;
                LinearLayout row = new LinearLayout(activity);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                int rp = Math.round(dp(activity, 10));
                row.setPadding(rp, rp, rp, rp);
                row.setOnClickListener(v -> {
                    navFocus = index;
                    startCapture(index);
                });

                TextView label = new TextView(activity);
                label.setText(GamepadManager.BUTTON_LABELS[i]);
                label.setTextSize(15f);
                label.setTextColor(0xF2FFFFFF);
                label.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
                LinearLayout.LayoutParams llp = new LinearLayout.LayoutParams(0,
                        ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
                llp.rightMargin = Math.round(dp(activity, 8));
                row.addView(label, llp);

                TextView value = new TextView(activity);
                value.setTextSize(13f);
                value.setGravity(Gravity.CENTER);
                value.setPadding(Math.round(dp(activity, 10)), Math.round(dp(activity, 6)),
                        Math.round(dp(activity, 10)), Math.round(dp(activity, 6)));
                row.addView(value);

                LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                rowLp.bottomMargin = Math.round(dp(activity, 6));
                rowsContainer.addView(row, rowLp);
                rowViews.add(row);
                valueViews.add(value);
            }
            refreshFocusVisuals();
        }

        private void refreshFocusVisuals() {
            for (int i = 0; i < rowViews.size(); ++i) {
                boolean cap = capturing == i;
                boolean focus = navFocus == i;
                LinearLayout row = rowViews.get(i);
                if (cap) {
                    row.setBackground(rounded(0x3DFFA94D, 0xCCFFE0B2, 12f, density));
                } else if (focus) {
                    row.setBackground(rounded(0x24FFA94D, 0xFFFFE0B2, 12f, density));
                } else {
                    row.setBackground(rounded(0x12FFFFFF, 0x1AFFFFFF, 12f, density));
                }
                TextView value = valueViews.get(i);
                if (cap) {
                    value.setText("Pressione...");
                    value.setTextColor(0xFFFFD1A3);
                    value.setBackground(rounded(0x33FFA94D, 0, 12f, density));
                } else {
                    value.setText(GamepadManager.friendlyMap(i,
                            GamepadManager.getMap(prefs, player, i)));
                    value.setTextColor(0xFFFFC078);
                    value.setBackground(rounded(0x1FFFFFFF, 0, 12f, density));
                }
            }
            resetButton.setBackground(navFocus == 16
                    ? rounded(0x3DFFA94D, 0xFFFFE0B2, 13f, density)
                    : rounded(0x1FFFFFFF, 0x33FFFFFF, 13f, density));
            closeButton.setBackground(rounded(navFocus == 17 ? 0xFFFFE0B2 : 0xFFFFB45E,
                    0, 13f, density));
        }

        private void startCapture(int index) {
            if (capturing == index) {
                cancelCapture();
                return;
            }
            navFocus = index;
            capturing = index;
            refreshFocusVisuals();
            statusView.setText("Pressione o botão ou gatilho do controle para: "
                    + GamepadManager.BUTTON_LABELS[index]
                    + "\n(Toque novamente na linha, B ou Voltar para cancelar.)");
        }

        private void cancelCapture() {
            if (capturing < 0) return;
            capturing = -1;
            refreshFocusVisuals();
            statusView.setText("Captura cancelada. Use o D-Pad para escolher um comando e A para capturar.");
        }

        private void finishCapture(String token) {
            int index = capturing;
            if (index < 0) return;
            capturing = -1;
            GamepadManager.setMap(prefs, player, index, token);
            GameSettingsIni.writeFromPrefs(activity, prefs);
            try { host.applyMenuSettings(); } catch (Throwable ignored) {}
            if (onChanged != null) onChanged.run();
            refreshFocusVisuals();
            statusView.setText("Jogador " + player + " · " + GamepadManager.BUTTON_LABELS[index]
                    + ": " + GamepadManager.friendlyToken(token));
            DiagnosticsLogger.appendEvent(activity, "INPUT",
                    "Remapeado P" + player + " " + GamepadManager.BUTTON_IDS[index] + " = " + token);
        }

        private static boolean isSystemCaptureKey(int code) {
            return code == KeyEvent.KEYCODE_VOLUME_UP || code == KeyEvent.KEYCODE_VOLUME_DOWN
                    || code == KeyEvent.KEYCODE_POWER || code == KeyEvent.KEYCODE_HOME
                    || code == KeyEvent.KEYCODE_MENU;
        }

        @Override
        public boolean dispatchKeyEvent(KeyEvent event) {
            int code = event.getKeyCode();
            if (capturing >= 0) {
                if (event.getAction() == KeyEvent.ACTION_DOWN) {
                    if (code == KeyEvent.KEYCODE_BACK || code == KeyEvent.KEYCODE_BUTTON_B) {
                        cancelCapture();
                    } else if (isSystemCaptureKey(code)) {
                        statusView.setText("Tecla do sistema ignorada. Pressione um botão do controle.");
                    } else {
                        finishCapture("key:" + code);
                    }
                }
                return true;
            }
            if (uiInput.handleKeyEvent(event, true)) return true;
            if (GamepadManager.isGamepadEvent(event)) return true;
            return super.dispatchKeyEvent(event);
        }

        @Override
        public boolean dispatchGenericMotionEvent(MotionEvent event) {
            if (capturing >= 0) {
                if (GamepadManager.isGamepadMotion(event)) {
                    int bestAxis = -1;
                    float best = 0f;
                    for (int axis = 0; axis <= 63; ++axis) {
                        float v = event.getAxisValue(axis);
                        if (Math.abs(v) > Math.abs(best) && Math.abs(v) > 0.62f) {
                            best = v;
                            bestAxis = axis;
                        }
                    }
                    if (bestAxis >= 0) {
                        finishCapture("axis:" + bestAxis + ":" + (best < 0 ? "-" : "+"));
                    }
                }
                return true;
            }
            if (GamepadManager.isGamepadMotion(event)) {
                uiInput.handleGenericMotion(event, true);
                return true;
            }
            return super.dispatchGenericMotionEvent(event);
        }

        @Override
        public void onBackPressed() {
            if (capturing >= 0) cancelCapture();
            else super.onBackPressed();
        }

        @Override
        public void show() {
            super.show();
            try {
                Window w = getWindow();
                if (w != null) {
                    w.setBackgroundDrawable(new ColorDrawable(0x00000000));
                    android.util.DisplayMetrics dm = activity.getResources().getDisplayMetrics();
                    int width = Math.min(dm.widthPixels, Math.max(Math.round(dp(activity, 360)),
                            Math.round(dm.widthPixels * 0.94f)));
                    int height = Math.min(dm.heightPixels - Math.round(dp(activity, 32)),
                            Math.round(dm.heightPixels * 0.90f));
                    w.setLayout(width, height);
                    w.setGravity(Gravity.CENTER);
                }
            } catch (Throwable ignored) {}
        }
    }
}
