package com.nun5.recomp;

import android.content.Context;
import android.content.SharedPreferences;
import android.hardware.input.InputManager;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;

import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;

/**
 * Physical USB/Bluetooth controller support for the Android app:
 *  - enumerates connected gamepads and assigns at most one device to Jogador 1
 *    and one to Jogador 2 (no device can feed both ports);
 *  - remappable PS2 button map per player (stored in game_settings.ini);
 *  - decodes Android key/axis events into PS2 pad states and pushes them to
 *    the runtime through nativeGamepadState().
 */
final class GamepadManager {
    static final int BUTTON_COUNT = 16;
    static final String[] BUTTON_IDS = {
            "cross", "circle", "square", "triangle",
            "l1", "l2", "r1", "r2", "l3", "r3",
            "start", "select", "up", "down", "left", "right"
    };
    static final String[] BUTTON_LABELS = {
            "Cross (X)", "Círculo (O)", "Quadrado", "Triângulo",
            "L1", "L2", "R1", "R2", "L3 (analógico esq.)", "R3 (analógico dir.)",
            "Start", "Select", "D-Pad Cima", "D-Pad Baixo", "D-Pad Esquerda", "D-Pad Direita"
    };
    // Same bit layout as host/window.cpp's Button enum.
    static final int[] BUTTON_MASKS = {
            1 << 14, 1 << 13, 1 << 15, 1 << 12,
            1 << 10, 1 << 8, 1 << 11, 1 << 9, 1 << 1, 1 << 2,
            1 << 3, 1 << 0, 1 << 4, 1 << 6, 1 << 7, 1 << 5
    };
    static final String[] DEFAULT_MAPS = {
            "key:96",                         // Cross -> KEYCODE_BUTTON_A
            "key:97",                         // Circle -> KEYCODE_BUTTON_B
            "key:99",                         // Square -> KEYCODE_BUTTON_X
            "key:100",                        // Triangle -> KEYCODE_BUTTON_Y
            "key:102",                        // L1
            "key:104,axis:17:+,axis:23:+,trig:11:+,trig:12:+",
            "key:103",                        // R1
            "key:105,axis:18:+,axis:22:+,trig:14:+,trig:13:+",
            "key:106",                        // L3
            "key:107",                        // R3
            "key:108",                        // Start
            "key:109",                        // Select
            "key:19,axis:16:-",               // Up (key or HAT_Y-)
            "key:20,axis:16:+",               // Down
            "key:21,axis:15:-",               // Left (key or HAT_X-)
            "key:22,axis:15:+"                // Right
    };

    static final String DEVICE_AUTO = "auto";
    static final String DEVICE_NONE = "none";

    private static final int TOK_KEY = 0;
    private static final int TOK_AXIS = 1;
    private static final int TOK_TRIGGER = 2;

    private static final class Token {
        int type;
        int code;
        int sign;
    }

    static final class DeviceInfo {
        int id;
        String key;
        String name;
    }

    static String devicePrefKey(int player) { return "gamepad_p" + player + "_device"; }
    static String deviceNamePrefKey(int player) { return "gamepad_p" + player + "_device_name"; }
    static String mapPrefKey(int player, int index) {
        return "gamepad_p" + player + "_map_" + BUTTON_IDS[index];
    }

    static String mapIniKey(int player, int index) {
        return "p" + player + "_" + BUTTON_IDS[index];
    }

    static native void nativeGamepadState(int port, int buttons, int lx, int ly,
                                          int rx, int ry, int l2, int r2, boolean connected);

    static void ensureDefaults(SharedPreferences prefs) {
        if (prefs == null) return;
        SharedPreferences.Editor ed = prefs.edit();
        boolean changed = false;
        for (int p = 1; p <= 2; ++p) {
            if (!prefs.contains(devicePrefKey(p))) {
                ed.putString(devicePrefKey(p), DEVICE_AUTO); changed = true;
            }
            if (!prefs.contains(deviceNamePrefKey(p))) {
                ed.putString(deviceNamePrefKey(p), ""); changed = true;
            }
            for (int i = 0; i < BUTTON_COUNT; ++i) {
                if (!prefs.contains(mapPrefKey(p, i))) {
                    ed.putString(mapPrefKey(p, i), DEFAULT_MAPS[i]); changed = true;
                }
            }
        }
        if (changed) ed.apply();
    }

    static String getDevicePref(SharedPreferences prefs, int player) {
        ensureDefaults(prefs);
        String v = prefs.getString(devicePrefKey(player), DEVICE_AUTO);
        return (v == null || v.isEmpty()) ? DEVICE_AUTO : v;
    }

    static String getDeviceNamePref(SharedPreferences prefs, int player) {
        ensureDefaults(prefs);
        String v = prefs.getString(deviceNamePrefKey(player), "");
        return v == null ? "" : v;
    }

    static void setDevicePref(Context ctx, SharedPreferences prefs, int player, String key, String name) {
        ensureDefaults(prefs);
        key = (key == null || key.isEmpty()) ? DEVICE_NONE : key;
        name = name == null ? "" : name;
        prefs.edit()
                .putString(devicePrefKey(player), key)
                .putString(deviceNamePrefKey(player), name)
                .apply();
        GameSettingsIni.writeFromPrefs(ctx, prefs);
    }

    static void assignDevice(Context ctx, SharedPreferences prefs, int player,
                             String key, String name) {
        ensureDefaults(prefs);
        if (key == null || key.isEmpty()) key = DEVICE_NONE;
        int other = player == 1 ? 2 : 1;
        String myKey = getDevicePref(prefs, player);
        String myName = getDeviceNamePref(prefs, player);
        String otherKey = getDevicePref(prefs, other);
        SharedPreferences.Editor ed = prefs.edit();
        if (!key.equals(DEVICE_AUTO) && !key.equals(DEVICE_NONE) && key.equals(otherKey)) {
            // Never let the same physical device feed both players: swap.
            ed.putString(devicePrefKey(other), myKey);
            ed.putString(deviceNamePrefKey(other), myName);
        }
        ed.putString(devicePrefKey(player), key);
        ed.putString(deviceNamePrefKey(player), name == null ? "" : name);
        ed.apply();
        GameSettingsIni.writeFromPrefs(ctx, prefs);
    }

    static String getMap(SharedPreferences prefs, int player, int index) {
        ensureDefaults(prefs);
        String v = prefs.getString(mapPrefKey(player, index), DEFAULT_MAPS[index]);
        return (v == null || v.trim().isEmpty()) ? DEFAULT_MAPS[index] : v;
    }

    static void setMap(SharedPreferences prefs, int player, int index, String value) {
        ensureDefaults(prefs);
        String v = (value == null || value.trim().isEmpty()) ? DEFAULT_MAPS[index] : value.trim();
        prefs.edit().putString(mapPrefKey(player, index), v).apply();
    }

    static void resetMaps(SharedPreferences prefs, int player) {
        ensureDefaults(prefs);
        SharedPreferences.Editor ed = prefs.edit();
        for (int i = 0; i < BUTTON_COUNT; ++i)
            ed.putString(mapPrefKey(player, i), DEFAULT_MAPS[i]);
        ed.apply();
    }

    static void resetAllMaps(SharedPreferences prefs) {
        resetMaps(prefs, 1);
        resetMaps(prefs, 2);
    }

    /** Copies the mapping of one player to the other (handy for identical pads). */
    static void copyMaps(SharedPreferences prefs, int fromPlayer, int toPlayer) {
        ensureDefaults(prefs);
        SharedPreferences.Editor ed = prefs.edit();
        for (int i = 0; i < BUTTON_COUNT; ++i)
            ed.putString(mapPrefKey(toPlayer, i), getMap(prefs, fromPlayer, i));
        ed.apply();
    }

    static String deviceKey(InputDevice d) {
        if (d == null) return "";
        String desc = null;
        try { desc = d.getDescriptor(); } catch (Throwable ignored) {}
        if (desc != null && !desc.trim().isEmpty()) return desc.trim();
        String name = d.getName() == null ? "Controle" : d.getName();
        return "vp:" + d.getVendorId() + ":" + d.getProductId() + ":" + name;
    }

    static boolean isBluetoothKey(String key) {
        return key != null && key.startsWith("bt:");
    }

    static String bluetoothAddress(String key) {
        return isBluetoothKey(key) ? key.substring(3) : "";
    }

    static boolean isGamepadDevice(InputDevice d) {
        if (d == null || d.isVirtual()) return false;
        int src = d.getSources();
        return (src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                || (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
    }

    static boolean isGamepadDeviceId(Context ctx, int deviceId) {
        if (deviceId < 0) return false;
        try {
            InputDevice d = InputDevice.getDevice(deviceId);
            if (d == null && ctx != null) {
                InputManager im = (InputManager) ctx.getSystemService(Context.INPUT_SERVICE);
                if (im != null) d = im.getInputDevice(deviceId);
            }
            return isGamepadDevice(d);
        } catch (Throwable ignored) {
            return false;
        }
    }

    static boolean isGamepadEvent(KeyEvent event) {
        if (event == null) return false;
        int src = event.getSource();
        if ((src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                || (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)
            return true;
        return isGamepadDeviceId(null, event.getDeviceId());
    }

    static boolean isGamepadMotion(MotionEvent event) {
        if (event == null) return false;
        int src = event.getSource();
        if ((src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                || (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)
            return true;
        return isGamepadDeviceId(null, event.getDeviceId());
    }

    static List<DeviceInfo> connectedDevices(Context ctx) {
        List<DeviceInfo> out = new ArrayList<>();
        if (ctx == null) return out;
        try {
            InputManager im = (InputManager) ctx.getSystemService(Context.INPUT_SERVICE);
            if (im == null) return out;
            Map<String, Integer> sameName = new HashMap<>();
            List<DeviceInfo> raw = new ArrayList<>();
            for (int id : im.getInputDeviceIds()) {
                InputDevice d = im.getInputDevice(id);
                if (!isGamepadDevice(d)) continue;
                DeviceInfo info = new DeviceInfo();
                info.id = id;
                info.key = deviceKey(d);
                String name = d.getName();
                info.name = (name == null || name.trim().isEmpty())
                        ? "Controle USB/Bluetooth" : name.trim();
                raw.add(info);
                sameName.put(info.name, (sameName.containsKey(info.name) ? sameName.get(info.name) : 0) + 1);
            }
            Collections.sort(raw, (a, b) -> {
                int c = a.name.compareToIgnoreCase(b.name);
                if (c != 0) return c;
                return Integer.compare(a.id, b.id);
            });
            for (DeviceInfo info : raw) {
                if (sameName.get(info.name) != null && sameName.get(info.name) > 1)
                    info.name = info.name + " (#" + info.id + ")";
                out.add(info);
            }
        } catch (Throwable ignored) {}
        return out;
    }

    /**
     * Resolves the device assigned to each player, enforcing that one physical
     * controller never feeds both ports. Explicit choices are reserved first,
     * then automatic players take the first free connected device.
     */
    static DeviceInfo[] resolveAssigned(Context ctx, SharedPreferences prefs) {
        ensureDefaults(prefs);
        DeviceInfo[] res = new DeviceInfo[2];
        List<DeviceInfo> devs = connectedDevices(ctx);
        Set<String> used = new HashSet<>();
        for (int p = 0; p < 2; ++p) {
            String pref = getDevicePref(prefs, p + 1);
            if (pref.equals(DEVICE_AUTO) || pref.equals(DEVICE_NONE)) continue;
            DeviceInfo match = null;
            for (DeviceInfo d : devs) {
                if (!used.contains(d.key) && d.key.equals(pref)) { match = d; break; }
            }
            if (match == null && pref.startsWith("bt:")) {
                // Bluetooth devices discovered by address before pairing are
                // matched to the connected InputDevice by their stored name.
                String wanted = getDeviceNamePref(prefs, p + 1);
                if (!wanted.isEmpty()) {
                    for (DeviceInfo d : devs) {
                        if (!used.contains(d.key) && d.name != null
                                && d.name.equalsIgnoreCase(wanted)) {
                            match = d;
                            break;
                        }
                    }
                }
            }
            if (match != null) {
                res[p] = match;
                used.add(match.key);
            }
        }
        for (int p = 0; p < 2; ++p) {
            String pref = getDevicePref(prefs, p + 1);
            if (!pref.equals(DEVICE_AUTO)) continue;
            for (DeviceInfo d : devs) {
                if (!used.contains(d.key)) {
                    res[p] = d;
                    used.add(d.key);
                    break;
                }
            }
        }
        return res;
    }

    static String assignedLabel(Context ctx, SharedPreferences prefs, int player) {
        ensureDefaults(prefs);
        String pref = getDevicePref(prefs, player);
        if (pref.equals(DEVICE_NONE)) return "Nenhum";
        if (pref.equals(DEVICE_AUTO)) {
            DeviceInfo[] assigned = resolveAssigned(ctx, prefs);
            DeviceInfo d = assigned[player - 1];
            return d == null ? "Automático" : "Automático · " + d.name;
        }
        DeviceInfo[] assigned = resolveAssigned(ctx, prefs);
        DeviceInfo d = assigned[player - 1];
        if (d != null && d.key.equals(pref)) return d.name;
        String stored = getDeviceNamePref(prefs, player);
        if (!stored.isEmpty()) return stored + " (desconectado)";
        return "Desconectado";
    }

    static java.util.LinkedHashMap<String, String> iniValues(SharedPreferences prefs) {
        ensureDefaults(prefs);
        java.util.LinkedHashMap<String, String> out = new java.util.LinkedHashMap<>();
        for (int p = 1; p <= 2; ++p) {
            out.put("player" + p + "_device", getDevicePref(prefs, p));
            out.put("player" + p + "_device_name", getDeviceNamePref(prefs, p));
            for (int i = 0; i < BUTTON_COUNT; ++i)
                out.put(mapIniKey(p, i), getMap(prefs, p, i));
        }
        return out;
    }

    static List<String> splitTokens(String value) {
        List<String> out = new ArrayList<>();
        if (value == null) return out;
        for (String part : value.split(",")) {
            String t = part.trim();
            if (!t.isEmpty()) out.add(t);
        }
        return out;
    }

    private static List<Token> parseTokens(String value) {
        List<Token> out = new ArrayList<>();
        for (String t : splitTokens(value)) {
            try {
                String[] parts = t.split(":");
                if (parts.length >= 2 && parts[0].equalsIgnoreCase("key")) {
                    Token tok = new Token();
                    tok.type = TOK_KEY;
                    tok.code = Integer.parseInt(parts[1].trim());
                    tok.sign = 1;
                    out.add(tok);
                } else if (parts.length >= 3
                        && (parts[0].equalsIgnoreCase("axis") || parts[0].equalsIgnoreCase("trig"))) {
                    Token tok = new Token();
                    tok.type = parts[0].equalsIgnoreCase("axis") ? TOK_AXIS : TOK_TRIGGER;
                    tok.code = Integer.parseInt(parts[1].trim());
                    tok.sign = parts[2].trim().startsWith("-") ? -1 : 1;
                    out.add(tok);
                }
            } catch (Throwable ignored) {}
        }
        return out;
    }

    static String friendlyToken(String token) {
        try {
            String[] parts = token.split(":");
            if (parts.length >= 2 && parts[0].equalsIgnoreCase("key")) {
                int code = Integer.parseInt(parts[1].trim());
                return keyName(code);
            }
            if (parts.length >= 3
                    && (parts[0].equalsIgnoreCase("axis") || parts[0].equalsIgnoreCase("trig"))) {
                int axis = Integer.parseInt(parts[1].trim());
                boolean neg = parts[2].trim().startsWith("-");
                String name = axisName(axis);
                if (parts[0].equalsIgnoreCase("trig")) name = "Gatilho " + name;
                if (neg) name += " (-)";
                return name;
            }
        } catch (Throwable ignored) {}
        return token;
    }

    static String friendlyMap(int buttonIndex, String value) {
        if (value == null) return "Padrão";
        if (buttonIndex >= 0 && buttonIndex < DEFAULT_MAPS.length
                && DEFAULT_MAPS[buttonIndex].equals(value.trim()))
            return "Padrão";
        List<String> toks = splitTokens(value);
        if (toks.isEmpty()) return "—";
        StringBuilder sb = new StringBuilder();
        for (String t : toks) {
            if (sb.length() > 0) sb.append(" + ");
            sb.append(friendlyToken(t));
        }
        return sb.toString();
    }

    private static String keyName(int code) {
        switch (code) {
            case KeyEvent.KEYCODE_BUTTON_A: return "Botão A";
            case KeyEvent.KEYCODE_BUTTON_B: return "Botão B";
            case KeyEvent.KEYCODE_BUTTON_C: return "Botão C";
            case KeyEvent.KEYCODE_BUTTON_X: return "Botão X";
            case KeyEvent.KEYCODE_BUTTON_Y: return "Botão Y";
            case KeyEvent.KEYCODE_BUTTON_Z: return "Botão Z";
            case KeyEvent.KEYCODE_BUTTON_L1: return "Botão L1";
            case KeyEvent.KEYCODE_BUTTON_R1: return "Botão R1";
            case KeyEvent.KEYCODE_BUTTON_L2: return "Botão L2";
            case KeyEvent.KEYCODE_BUTTON_R2: return "Botão R2";
            case KeyEvent.KEYCODE_BUTTON_THUMBL: return "L3 (clique esq.)";
            case KeyEvent.KEYCODE_BUTTON_THUMBR: return "R3 (clique dir.)";
            case KeyEvent.KEYCODE_BUTTON_START: return "Start";
            case KeyEvent.KEYCODE_BUTTON_SELECT: return "Select";
            case KeyEvent.KEYCODE_BUTTON_MODE: return "Mode";
            case KeyEvent.KEYCODE_DPAD_UP: return "D-Pad Cima";
            case KeyEvent.KEYCODE_DPAD_DOWN: return "D-Pad Baixo";
            case KeyEvent.KEYCODE_DPAD_LEFT: return "D-Pad Esquerda";
            case KeyEvent.KEYCODE_DPAD_RIGHT: return "D-Pad Direita";
            case KeyEvent.KEYCODE_DPAD_CENTER: return "D-Pad Centro";
            default: {
                String s = KeyEvent.keyCodeToString(code);
                if (s != null && s.startsWith("KEYCODE_")) s = s.substring(8);
                return "Botão " + s;
            }
        }
    }

    private static String axisName(int axis) {
        switch (axis) {
            case MotionEvent.AXIS_X: return "Eixo X (analógico esq.)";
            case MotionEvent.AXIS_Y: return "Eixo Y (analógico esq.)";
            case MotionEvent.AXIS_Z: return "Eixo Z (analógico dir.)";
            case MotionEvent.AXIS_RZ: return "Eixo RZ (analógico dir.)";
            case MotionEvent.AXIS_RX: return "Eixo RX";
            case MotionEvent.AXIS_RY: return "Eixo RY";
            case MotionEvent.AXIS_HAT_X: return "Eixo HAT X (D-Pad)";
            case MotionEvent.AXIS_HAT_Y: return "Eixo HAT Y (D-Pad)";
            case MotionEvent.AXIS_LTRIGGER: return "L2 (eixo)";
            case MotionEvent.AXIS_RTRIGGER: return "R2 (eixo)";
            case MotionEvent.AXIS_BRAKE: return "L2/Brake (eixo)";
            case MotionEvent.AXIS_GAS: return "R2/Gas (eixo)";
            default: return "Eixo " + axis;
        }
    }

    // ---- Runtime input state -------------------------------------------------

    private final MainActivity activity;
    private final SharedPreferences prefs;
    private final Map<Integer, DeviceState> states = new HashMap<>();
    private final List<List<Token>>[] mapTokens;
    private final boolean[] lastConnected = {false, false};
    private final int[][] lastState = new int[2][7]; // buttons, lx, ly, rx, ry, l2, r2
    private final DeviceInfo[] assigned = new DeviceInfo[2];
    private boolean active = true;

    private static final class DeviceState {
        final int deviceId;
        final android.util.SparseBooleanArray keys = new android.util.SparseBooleanArray();
        final float[] axes = new float[64];
        int rightXAxis = MotionEvent.AXIS_Z;
        int rightYAxis = MotionEvent.AXIS_RZ;
        final Set<Integer> triggerAxes = new HashSet<>();

        DeviceState(int deviceId) {
            this.deviceId = deviceId;
            configureAxes();
        }

        private void configureAxes() {
            InputDevice dev = null;
            try { dev = InputDevice.getDevice(deviceId); } catch (Throwable ignored) {}
            if (dev == null) {
                triggerAxes.add(MotionEvent.AXIS_LTRIGGER);
                triggerAxes.add(MotionEvent.AXIS_RTRIGGER);
                triggerAxes.add(MotionEvent.AXIS_BRAKE);
                triggerAxes.add(MotionEvent.AXIS_GAS);
                return;
            }
            boolean zCentered = isCentered(dev, MotionEvent.AXIS_Z);
            boolean rzCentered = isCentered(dev, MotionEvent.AXIS_RZ);
            boolean rxCentered = isCentered(dev, MotionEvent.AXIS_RX);
            boolean ryCentered = isCentered(dev, MotionEvent.AXIS_RY);
            String devName = dev.getName() == null ? "" : dev.getName().toLowerCase(Locale.ROOT);
            boolean xboxLike = devName.contains("xbox") || devName.contains("x-input")
                    || dev.getVendorId() == 0x045e;
            if (rxCentered && ryCentered && (xboxLike || !(zCentered && rzCentered))) {
                // Xbox-style pads put the right stick on RX/RY and triggers on Z/RZ.
                rightXAxis = MotionEvent.AXIS_RX;
                rightYAxis = MotionEvent.AXIS_RY;
            } else if (zCentered && rzCentered) {
                rightXAxis = MotionEvent.AXIS_Z;
                rightYAxis = MotionEvent.AXIS_RZ;
            } else if (rxCentered && ryCentered) {
                rightXAxis = MotionEvent.AXIS_RX;
                rightYAxis = MotionEvent.AXIS_RY;
            } else {
                rightXAxis = dev.getMotionRange(MotionEvent.AXIS_Z) != null
                        ? MotionEvent.AXIS_Z : MotionEvent.AXIS_RX;
                rightYAxis = dev.getMotionRange(MotionEvent.AXIS_RZ) != null
                        ? MotionEvent.AXIS_RZ : MotionEvent.AXIS_RY;
            }
            triggerAxes.add(MotionEvent.AXIS_LTRIGGER);
            triggerAxes.add(MotionEvent.AXIS_RTRIGGER);
            triggerAxes.add(MotionEvent.AXIS_BRAKE);
            triggerAxes.add(MotionEvent.AXIS_GAS);
            int[] maybe = {MotionEvent.AXIS_Z, MotionEvent.AXIS_RZ, MotionEvent.AXIS_RX, MotionEvent.AXIS_RY};
            for (int a : maybe) {
                if (a == rightXAxis || a == rightYAxis) continue;
                InputDevice.MotionRange r = dev.getMotionRange(a);
                if (r != null && r.getMin() >= -0.05f) triggerAxes.add(a);
            }
        }

        private static boolean isCentered(InputDevice dev, int axis) {
            try {
                InputDevice.MotionRange r = dev.getMotionRange(axis);
                return r != null && r.getMin() < -0.15f && r.getMax() > 0.15f;
            } catch (Throwable ignored) {
                return false;
            }
        }

        boolean isTriggerLike(int axis) {
            return triggerAxes.contains(axis);
        }
    }

    @SuppressWarnings("unchecked")
    GamepadManager(MainActivity activity) {
        this.activity = activity;
        this.prefs = activity.getSharedPreferences(RecompMenuView.PREFS, 0);
        mapTokens = new List[2];
        for (int p = 0; p < 2; ++p) {
            mapTokens[p] = new ArrayList<>();
            for (int i = 0; i < BUTTON_COUNT; ++i) mapTokens[p].add(new ArrayList<>());
        }
        ensureDefaults(prefs);
        reloadSettings();
    }

    void reloadSettings() {
        ensureDefaults(prefs);
        for (int p = 0; p < 2; ++p) {
            for (int i = 0; i < BUTTON_COUNT; ++i) {
                mapTokens[p].set(i, parseTokens(getMap(prefs, p + 1, i)));
            }
        }
        refreshDevices();
    }

    void refreshDevices() {
        if (!active) return;
        DeviceInfo[] resolved = resolveAssigned(activity, prefs);
        assigned[0] = resolved[0];
        assigned[1] = resolved[1];
        // Remove cached states of devices that vanished.
        Set<Integer> ids = new HashSet<>();
        for (DeviceInfo d : connectedDevices(activity)) ids.add(d.id);
        states.keySet().retainAll(ids);
        updateNative(true);
    }

    private DeviceState stateFor(int deviceId) {
        DeviceState s = states.get(deviceId);
        if (s == null) {
            s = new DeviceState(deviceId);
            states.put(deviceId, s);
        }
        return s;
    }

    void handleKeyEvent(KeyEvent event) {
        if (!active || event == null) return;
        int deviceId = event.getDeviceId();
        boolean gamepad = isGamepadDeviceId(activity, deviceId)
                || (event.getSource() & (InputDevice.SOURCE_GAMEPAD | InputDevice.SOURCE_JOYSTICK)) != 0;
        if (!gamepad) return;
        DeviceState st = stateFor(deviceId);
        int code = event.getKeyCode();
        int action = event.getAction();
        if (action == KeyEvent.ACTION_DOWN) {
            st.keys.put(code, true);
        } else if (action == KeyEvent.ACTION_UP) {
            st.keys.delete(code);
        } else {
            return;
        }
        updateNative(false);
    }

    void handleMotionEvent(MotionEvent event) {
        if (!active || event == null) return;
        int deviceId = event.getDeviceId();
        if (!isGamepadDeviceId(activity, deviceId)) return;
        DeviceState st = stateFor(deviceId);
        try {
            for (int a = 0; a < st.axes.length; ++a)
                st.axes[a] = event.getAxisValue(a);
        } catch (Throwable ignored) {}
        updateNative(false);
    }

    void clearAll() {
        for (DeviceState st : states.values()) {
            st.keys.clear();
            java.util.Arrays.fill(st.axes, 0f);
        }
        for (int p = 0; p < 2; ++p) {
            lastConnected[p] = false;
            for (int i = 0; i < 7; ++i) lastState[p][i] = 0;
            if (active) nativeGamepadState(p, 0, 128, 128, 128, 128, 255, 255, false);
        }
        if (active) {
            // Reset the cache so the next update re-sends the connected state.
            lastConnected[0] = false;
            lastConnected[1] = false;
            for (int p = 0; p < 2; ++p)
                for (int i = 0; i < 7; ++i) lastState[p][i] = -1;
        }
    }

    void shutdown() {
        clearAll();
        active = false;
    }

    private static float clampAxis(float v) {
        if (Float.isNaN(v)) return 0f;
        return Math.max(-1f, Math.min(1f, v));
    }

    private static int axisToByte(float v) {
        v = clampAxis(v);
        if (Math.abs(v) < 0.12f) return 128;
        return Math.max(0, Math.min(255, Math.round((v + 1f) * 127.5f)));
    }

    private void evaluatePort(int port, DeviceInfo dev, int[] out) {
        // out = {buttons, lx, ly, rx, ry, l2, r2}
        if (dev == null) {
            out[0] = 0; out[1] = 128; out[2] = 128; out[3] = 128; out[4] = 128;
            out[5] = 255; out[6] = 255;
            return;
        }
        DeviceState st = states.get(dev.id);
        if (st == null) {
            out[0] = 0; out[1] = 128; out[2] = 128; out[3] = 128; out[4] = 128;
            out[5] = 255; out[6] = 255;
            return;
        }
        int buttons = 0;
        float l2Analog = 0f, r2Analog = 0f;
        for (int i = 0; i < BUTTON_COUNT; ++i) {
            boolean pressed = false;
            float analog = 0f;
            List<Token> toks = mapTokens[port].get(i);
            for (Token t : toks) {
                if (t.type == TOK_KEY) {
                    if (st.keys.get(t.code)) {
                        pressed = true;
                        analog = 1f;
                        break;
                    }
                } else {
                    if (t.type == TOK_TRIGGER && !st.isTriggerLike(t.code)) continue;
                    if (t.code < 0 || t.code >= st.axes.length) continue;
                    float v = st.axes[t.code] * t.sign;
                    if (v > 0.55f) {
                        pressed = true;
                        analog = Math.max(analog, Math.min(1f, v));
                    }
                }
            }
            if (pressed) {
                buttons |= BUTTON_MASKS[i];
                if (i == 5) l2Analog = Math.max(l2Analog, analog);
                if (i == 7) r2Analog = Math.max(r2Analog, analog);
            }
        }
        float lx = st.axes[MotionEvent.AXIS_X];
        float ly = st.axes[MotionEvent.AXIS_Y];
        float rx = st.axes[st.rightXAxis];
        float ry = st.axes[st.rightYAxis];
        out[0] = buttons;
        out[1] = axisToByte(lx);
        out[2] = axisToByte(ly);
        out[3] = axisToByte(rx);
        out[4] = axisToByte(ry);
        out[5] = (buttons & (1 << 8)) != 0
                ? Math.max(1, Math.min(255, Math.round(l2Analog * 255f))) : 255;
        out[6] = (buttons & (1 << 9)) != 0
                ? Math.max(1, Math.min(255, Math.round(r2Analog * 255f))) : 255;
    }

    private void updateNative(boolean force) {
        if (!active) return;
        int[] state = new int[7];
        for (int p = 0; p < 2; ++p) {
            DeviceInfo dev = assigned[p];
            boolean connected = dev != null && states.containsKey(dev.id);
            // Even before the first event, an assigned device is connected at
            // neutral state so Player 2 is recognized and receives input.
            if (dev != null) connected = true;
            evaluatePort(p, dev, state);
            boolean changed = force || connected != lastConnected[p];
            if (!changed) {
                for (int i = 0; i < 7; ++i) {
                    if (state[i] != lastState[p][i]) { changed = true; break; }
                }
            }
            if (!changed) continue;
            lastConnected[p] = connected;
            for (int i = 0; i < 7; ++i) lastState[p][i] = state[i];
            nativeGamepadState(p, state[0], state[1], state[2], state[3],
                    state[4], state[5], state[6], connected);
        }
    }
}
