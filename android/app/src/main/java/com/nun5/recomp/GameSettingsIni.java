package com.nun5.recomp;

import android.content.Context;
import android.content.SharedPreferences;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStreamReader;
import java.io.OutputStreamWriter;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * Reads and writes Documents/NUN Recomp/game_settings.ini so the Android menu
 * obeys the same configuration file used by the game/runtime. Unknown keys,
 * comments and sections are preserved when the app saves a change.
 */
final class GameSettingsIni {
    static final String FILE_NAME = "game_settings.ini";
    private static final Pattern SIZE = Pattern.compile("(\\d+)\\s*[xX×]\\s*(\\d+)");
    private static final Pattern MULT = Pattern.compile("(\\d+)\\s*[xX]?");

    private GameSettingsIni() {}

    static File getFile(Context ctx) {
        return new File(GameStorage.getGameDir(ctx), FILE_NAME);
    }

    private static String trim(String s) {
        return s == null ? "" : s.trim();
    }

    private static String lower(String s) {
        return trim(s).toLowerCase(Locale.ROOT);
    }

    private static String stripQuotes(String s) {
        String v = trim(s);
        if (v.length() >= 2 && ((v.startsWith("\"") && v.endsWith("\""))
                || (v.startsWith("'") && v.endsWith("'"))))
            return v.substring(1, v.length() - 1).trim();
        return v;
    }

    private static Map<String, String> parse(File file) {
        LinkedHashMap<String, String> values = new LinkedHashMap<>();
        try (BufferedReader br = new BufferedReader(new InputStreamReader(
                new FileInputStream(file), StandardCharsets.UTF_8))) {
            String section = "";
            String line;
            while ((line = br.readLine()) != null) {
                line = trim(line);
                if (line.isEmpty() || line.startsWith(";") || line.startsWith("#")) continue;
                if (line.startsWith("[") && line.endsWith("]")) {
                    section = lower(line.substring(1, line.length() - 1));
                    if (section.equals("display") || section.equals("graphics") || section.equals("video"))
                        section = "recomp";
                    continue;
                }
                int eq = line.indexOf('=');
                if (eq <= 0 || section.isEmpty()) continue;
                String key = lower(line.substring(0, eq));
                String value = stripQuotes(line.substring(eq + 1));
                if (!key.isEmpty() && !value.isEmpty())
                    values.put(section + "." + key, value);
            }
        } catch (Throwable ignored) {}
        return values;
    }

    private static String get(Map<String, String> v, String section, String key) {
        return v.get(section + "." + key);
    }

    private static Boolean parseBool(String v) {
        if (v == null) return null;
        String s = lower(v);
        if (s.equals("on") || s.equals("true") || s.equals("1") || s.equals("yes") || s.equals("sim"))
            return Boolean.TRUE;
        if (s.equals("off") || s.equals("false") || s.equals("0") || s.equals("no") || s.equals("nao") || s.equals("não"))
            return Boolean.FALSE;
        return null;
    }

    private static Integer parseUpscale(String v) {
        if (v == null) return null;
        String s = lower(v);
        if (s.equals("auto") || s.equals("automatico") || s.equals("automático")) return 0;
        Matcher m = SIZE.matcher(s);
        if (m.find()) {
            int w = Integer.parseInt(m.group(1));
            int h = Integer.parseInt(m.group(2));
            if (h >= 2160 || w >= 3840) return 6;
            if (h >= 1440 || w >= 2560) return 4;
            if (h >= 1080 || w >= 1920) return 3;
            if (h >= 720 || w >= 1280) return 2;
            return 1;
        }
        Matcher mm = MULT.matcher(s);
        if (mm.matches()) {
            int n = Integer.parseInt(mm.group(1));
            if (n == 1 || n == 2 || n == 3 || n == 4 || n == 6) return n;
            if (n <= 0) return 0;
            if (n >= 6) return 6;
            if (n >= 4) return 4;
            if (n >= 3) return 3;
            if (n >= 2) return 2;
            return 1;
        }
        return null;
    }

    private static String normalizeAspect(String v) {
        if (v == null) return null;
        String s = lower(v).replace(" ", "");
        if (s.equals("auto") || s.equals("automatico") || s.equals("automático")) return "Auto";
        if (s.equals("4:3") || s.equals("16:9") || s.equals("21:9") || s.equals("32:9")) return s;
        return null;
    }

    private static Integer parseFilter(String v) {
        if (v == null) return null;
        String s = lower(v);
        if (s.equals("auto") || s.equals("automatico") || s.equals("automático")) return -1;
        if (s.equals("nearest") || s.equals("nearest-neighbor") || s.equals("pixel") || s.equals("0")) return 0;
        if (s.equals("bilinear") || s.equals("linear") || s.equals("1")) return 1;
        return null;
    }

    private static Integer parseAniso(String v) {
        if (v == null) return null;
        String s = lower(v);
        if (s.equals("off") || s.equals("0") || s.equals("false")) return 0;
        if (s.equals("on") || s.equals("true")) return 16;
        Matcher m = MULT.matcher(s);
        if (m.matches()) {
            try {
                int n = Integer.parseInt(m.group(1));
                if (n == 0 || n == 2 || n == 4 || n == 8 || n == 16) return n;
            } catch (Throwable ignored) {}
        }
        return null;
    }

    private static Integer parseInt(String v) {
        if (v == null) return null;
        try { return Integer.parseInt(trim(v)); } catch (Throwable ignored) { return null; }
    }

    private static Float parseAlpha(String v) {
        if (v == null) return null;
        try {
            String s = lower(v);
            boolean pct = s.endsWith("%");
            if (pct) s = s.substring(0, s.length() - 1).trim();
            float f = Float.parseFloat(s);
            if (pct || f > 1.0f) f /= 100.0f;
            if (f < 0.2f) f = 0.2f;
            if (f > 1.0f) f = 1.0f;
            return f;
        } catch (Throwable ignored) { return null; }
    }

    private static Integer parseControlLayout(String v) {
        if (v == null) return null;
        String s = lower(v);
        if (s.equals("1") || s.contains("toque") || s.contains("direita") || s.contains("right") || s.contains("touch"))
            return 1;
        if (s.equals("0") || s.contains("classic") || s.contains("cláss") || s.contains("clas"))
            return 0;
        return null;
    }

    private static Integer parsePerfMode(String v) {
        if (v == null) return null;
        String s = lower(v);
        if (s.equals("2") || s.contains("off") || s.contains("deslig")) return 2;
        if (s.equals("1") || s.contains("compact")) return 1;
        if (s.equals("0") || s.contains("complet") || s.contains("full")) return 0;
        return parseInt(v);
    }

    /** Applies values from game_settings.ini to SharedPreferences. Returns true if changed. */
    static boolean applyToPrefs(Context ctx, SharedPreferences prefs) {
        if (ctx == null || prefs == null) return false;
        GamepadManager.ensureDefaults(prefs);
        try {
            if (!GameStorage.hasAccess(ctx)) return false;
            File file = getFile(ctx);
            if (!file.isFile()) return false;
            Map<String, String> v = parse(file);
            if (v.isEmpty()) return false;
            SharedPreferences.Editor ed = prefs.edit();
            final boolean[] changed = {false};

            String res = get(v, "recomp", "resolution");
            if (res != null) {
                Integer up = parseUpscale(res);
                if (up != null && prefs.getInt("upscale", 0) != up) {
                    ed.putInt("upscale", up); changed[0] = true;
                }
            }
            String aspect = normalizeAspect(get(v, "recomp", "aspect"));
            if (aspect != null && !aspect.equals(prefs.getString("aspect", "Auto"))) {
                ed.putString("aspect", aspect); changed[0] = true;
            }
            Integer filter = parseFilter(get(v, "recomp", "texture_filter"));
            if (filter != null && prefs.getInt("filter", 1) != filter) {
                ed.putInt("filter", filter); changed[0] = true;
            }
            Integer aniso = parseAniso(get(v, "recomp", "aniso"));
            if (aniso != null && prefs.getInt("aniso", 0) != aniso) {
                ed.putInt("aniso", aniso); changed[0] = true;
            }
            Boolean retime = parseBool(get(v, "recomp", "retime"));
            if (retime != null && prefs.getBoolean("retime", false) != retime) {
                ed.putBoolean("retime", retime); changed[0] = true;
            }
            Integer fps = parseInt(get(v, "recomp", "fps"));
            if (fps != null && fps > 0 && prefs.getInt("fps", 30) != fps) {
                ed.putInt("fps", fps); changed[0] = true;
            }

            Integer volume = parseInt(get(v, "android", "volume"));
            if (volume == null) volume = parseInt(get(v, "game", "volume"));
            if (volume != null) {
                int nv = Math.max(0, Math.min(100, volume));
                if (prefs.getInt("volume", 100) != nv) {
                    ed.putInt("volume", nv); changed[0] = true;
                }
            }
            Boolean vibration = parseBool(get(v, "android", "vibration"));
            if (vibration != null && prefs.getBoolean("vibration", true) != vibration) {
                ed.putBoolean("vibration", vibration); changed[0] = true;
            }
            Float alpha = parseAlpha(get(v, "android", "touch_alpha"));
            if (alpha != null && Math.abs(prefs.getFloat("touch_alpha", 1.0f) - alpha) > 0.001f) {
                ed.putFloat("touch_alpha", alpha); changed[0] = true;
            }
            Integer layout = parseControlLayout(get(v, "android", "control_layout"));
            if (layout != null && prefs.getInt("control_layout", 0) != layout) {
                ed.putInt("control_layout", layout); changed[0] = true;
            }
            Integer perf = parsePerfMode(get(v, "android", "perf_mode"));
            if (perf != null && prefs.getInt("perf_mode", 0) != perf) {
                ed.putInt("perf_mode", perf); changed[0] = true;
            }
            Boolean keep = parseBool(get(v, "android", "keep_screen_on"));
            if (keep != null && prefs.getBoolean("keep_screen_on", true) != keep) {
                ed.putBoolean("keep_screen_on", keep); changed[0] = true;
            }
            Boolean showTouch = parseBool(get(v, "android", "touch_controls"));
            if (showTouch != null && prefs.getBoolean("touch_controls", false) != showTouch) {
                ed.putBoolean("touch_controls", showTouch); changed[0] = true;
            }

            // Physical gamepad assignment and per-player button maps.
            for (int p = 1; p <= 2; ++p) {
                String dev = get(v, "gamepad", "player" + p + "_device");
                if (dev != null && !dev.isEmpty()
                        && !dev.equals(prefs.getString(GamepadManager.devicePrefKey(p), "auto"))) {
                    ed.putString(GamepadManager.devicePrefKey(p), dev); changed[0] = true;
                }
                String devName = get(v, "gamepad", "player" + p + "_device_name");
                if (devName != null
                        && !devName.equals(prefs.getString(GamepadManager.deviceNamePrefKey(p), ""))) {
                    ed.putString(GamepadManager.deviceNamePrefKey(p), devName); changed[0] = true;
                }
                for (int i = 0; i < GamepadManager.BUTTON_COUNT; ++i) {
                    String map = trim(get(v, "gamepad", GamepadManager.mapIniKey(p, i)));
                    if (!map.isEmpty()) {
                        String key = GamepadManager.mapPrefKey(p, i);
                        if (!map.equals(prefs.getString(key, GamepadManager.DEFAULT_MAPS[i]))) {
                            ed.putString(key, map); changed[0] = true;
                        }
                    }
                }
            }

            if (changed[0]) ed.apply();
            return changed[0];
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static String resolutionFromUpscale(int upscale) {
        switch (upscale) {
            case 1: return "960x720";
            case 2: return "1280x720";
            case 3: return "1920x1080";
            case 4: return "2560x1440";
            case 6: return "3840x2160";
            case 0: return "Auto";
            default: return "1280x720";
        }
    }

    private static String filterName(int filter) {
        return filter < 0 ? "Auto" : filter == 0 ? "Nearest" : "Bilinear";
    }

    private static String anisoName(int aniso) {
        return aniso <= 0 ? "Off" : aniso + "x";
    }

    /** Writes the Android menu values back to game_settings.ini, preserving other options. */
    static void writeFromPrefs(Context ctx, SharedPreferences prefs) {
        if (ctx == null || prefs == null) return;
        try {
            if (!GameStorage.hasAccess(ctx)) return;
            LinkedHashMap<String, LinkedHashMap<String, String>> updates = new LinkedHashMap<>();
            LinkedHashMap<String, String> recomp = new LinkedHashMap<>();
            recomp.put("resolution", resolutionFromUpscale(prefs.getInt("upscale", 0)));
            recomp.put("aspect", prefs.getString("aspect", "Auto"));
            recomp.put("texture_filter", filterName(prefs.getInt("filter", 1)));
            recomp.put("aniso", anisoName(prefs.getInt("aniso", 0)));
            recomp.put("retime", prefs.getBoolean("retime", false) ? "On" : "Off");
            recomp.put("fps", String.valueOf(Math.max(1, prefs.getInt("fps", 30))));
            updates.put("recomp", recomp);

            LinkedHashMap<String, String> android = new LinkedHashMap<>();
            android.put("volume", String.valueOf(Math.max(0, Math.min(100, prefs.getInt("volume", 100)))));
            android.put("vibration", prefs.getBoolean("vibration", true) ? "On" : "Off");
            android.put("touch_alpha", String.format(Locale.US, "%.2f", prefs.getFloat("touch_alpha", 1.0f)));
            android.put("control_layout", String.valueOf(prefs.getInt("control_layout", 0) == 1 ? 1 : 0));
            android.put("perf_mode", String.valueOf(Math.max(0, Math.min(2, prefs.getInt("perf_mode", 0)))));
            android.put("keep_screen_on", prefs.getBoolean("keep_screen_on", true) ? "On" : "Off");
            android.put("touch_controls", prefs.getBoolean("touch_controls", false) ? "On" : "Off");
            updates.put("android", android);
            updates.put("gamepad", GamepadManager.iniValues(prefs));

            File file = getFile(ctx);
            List<String> lines = new ArrayList<>();
            if (file.isFile()) {
                try (BufferedReader br = new BufferedReader(new InputStreamReader(
                        new FileInputStream(file), StandardCharsets.UTF_8))) {
                    String line;
                    while ((line = br.readLine()) != null) lines.add(line);
                }
            } else {
                lines.add("; RECOMP SETTINGS - Naruto Shippuden: Ultimate Ninja 5 · v0.3");
                lines.add("; Arquivo compartilhado entre o runtime e o app Android.");
            }
            for (Map.Entry<String, LinkedHashMap<String, String>> se : updates.entrySet()) {
                String section = se.getKey();
                int header = -1;
                for (int i = 0; i < lines.size(); ++i) {
                    String t = trim(lines.get(i));
                    if (t.startsWith("[") && t.endsWith("]")
                            && lower(t.substring(1, t.length() - 1)).equals(section)) {
                        header = i;
                        break;
                    }
                }
                if (header < 0) {
                    if (!lines.isEmpty() && !trim(lines.get(lines.size() - 1)).isEmpty())
                        lines.add("");
                    lines.add("[" + section + "]");
                    header = lines.size() - 1;
                }
                int end = lines.size();
                for (int i = header + 1; i < lines.size(); ++i) {
                    String t = trim(lines.get(i));
                    if (t.startsWith("[") && t.endsWith("]")) { end = i; break; }
                }
                for (Map.Entry<String, String> kv : se.getValue().entrySet()) {
                    int found = -1;
                    for (int i = header + 1; i < end; ++i) {
                        String t = trim(lines.get(i));
                        if (t.isEmpty() || t.startsWith(";") || t.startsWith("#")) continue;
                        int eq = t.indexOf('=');
                        if (eq <= 0) continue;
                        if (lower(t.substring(0, eq)).equals(kv.getKey())) { found = i; break; }
                    }
                    String newLine = kv.getKey() + " = " + kv.getValue();
                    if (found >= 0) {
                        lines.set(found, newLine);
                    } else {
                        while (end > header + 1 && trim(lines.get(end - 1)).isEmpty()) end--;
                        lines.add(end, newLine);
                        end++;
                    }
                }
            }
            File parent = file.getParentFile();
            if (parent != null && !parent.isDirectory()) parent.mkdirs();
            File tmp = new File(parent, "." + FILE_NAME + ".tmp");
            try (OutputStreamWriter ow = new OutputStreamWriter(new FileOutputStream(tmp), StandardCharsets.UTF_8)) {
                for (String line : lines) ow.write(line + "\n");
                ow.flush();
            }
            if (!tmp.renameTo(file)) {
                try (FileOutputStream fos = new FileOutputStream(file)) {
                    StringBuilder sb = new StringBuilder();
                    for (String line : lines) sb.append(line).append('\n');
                    fos.write(sb.toString().getBytes(StandardCharsets.UTF_8));
                }
                tmp.delete();
            }
        } catch (Throwable ignored) {}
    }
}
