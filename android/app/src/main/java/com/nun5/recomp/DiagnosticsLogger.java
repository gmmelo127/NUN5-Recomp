package com.nun5.recomp;

import android.content.Context;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStreamReader;
import java.io.PrintWriter;
import java.io.RandomAccessFile;
import java.io.StringWriter;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.ArrayDeque;
import java.util.Date;
import java.util.Locale;

/**
 * On-device diagnostics for the Android app. Writes performance warnings
 * (low/unstable FPS), hangs and crashes to Documents/NUN Recomp/recomp/diagnostico.log
 * and keeps a pending failure marker so the next app/game launch can explain
 * why the previous session ended.
 */
final class DiagnosticsLogger {
    static final String LOG_NAME = "diagnostico.log";
    private static final String OLD_LOG_NAME = "diagnostico.anterior.log";
    private static final String SESSION_NAME = "sessao_ativa";
    private static final String FAILURE_NAME = "falha_motivo.txt";
    private static final long MAX_LOG_BYTES = 512L * 1024L;
    private static final Object LOCK = new Object();

    private static boolean crashGuardInstalled = false;
    private static final ArrayDeque<Double> fpsWindow = new ArrayDeque<>();
    private static int lowStreak = 0;
    private static long lastLowLog = 0L;
    private static long lastVarLog = 0L;
    private static long lastSampleWall = 0L;
    private static volatile String lastPerfSummary = "";

    static final class PendingFailure {
        final String reason;
        final String tail;
        PendingFailure(String reason, String tail) { this.reason = reason; this.tail = tail; }
    }

    private DiagnosticsLogger() {}

    private static String stamp() {
        return new SimpleDateFormat("yyyy-MM-dd HH:mm:ss.SSS", Locale.US).format(new Date());
    }

    private static File getDir(Context ctx) {
        if (ctx == null) return null;
        try {
            if (!GameStorage.hasAccess(ctx)) return null;
            File dir = GameStorage.getRecompDir(ctx);
            if (!dir.isDirectory() && !dir.mkdirs()) return null;
            return dir;
        } catch (Throwable ignored) {
            return null;
        }
    }

    static File getLogFile(Context ctx) {
        File dir = getDir(ctx);
        return dir == null ? null : new File(dir, LOG_NAME);
    }

    static void appendEvent(Context ctx, String tag, String message) {
        synchronized (LOCK) {
            File dir = getDir(ctx);
            if (dir == null) return;
            try {
                File log = new File(dir, LOG_NAME);
                if (log.isFile() && log.length() > MAX_LOG_BYTES) {
                    File old = new File(dir, OLD_LOG_NAME);
                    if (old.exists()) old.delete();
                    log.renameTo(old);
                }
                String clean = message == null ? "" : message.replace("\r", "");
                String line = "[" + stamp() + "] [" + tag + "] " + clean + "\n";
                try (FileOutputStream out = new FileOutputStream(log, true)) {
                    out.write(line.getBytes(StandardCharsets.UTF_8));
                    out.flush();
                }
            } catch (Throwable ignored) {}
        }
    }

    private static void writeReasonFile(Context ctx, String reason) {
        File dir = getDir(ctx);
        if (dir == null) return;
        try {
            File f = new File(dir, FAILURE_NAME);
            try (FileOutputStream out = new FileOutputStream(f)) {
                out.write((reason == null ? "" : reason).getBytes(StandardCharsets.UTF_8));
                out.flush();
                try { out.getFD().sync(); } catch (Throwable ignored) {}
            }
        } catch (Throwable ignored) {}
    }

    static void reportHang(Context ctx, String prefix, String detail) {
        String reason = prefix + (detail == null || detail.isEmpty() ? "" : " — " + detail);
        // Always rewrite the marker with the newest failure. It is only consumed
        // when the popup is actually shown, so repeated errors are reported again.
        writeReasonFile(ctx, reason);
        appendEvent(ctx, "FALHA", reason);
    }

    static void recoverHang(Context ctx, String prefix, String detail) {
        // Recovery only clears the live hang state; it must NOT erase the
        // pending failure marker, otherwise the next new error would be the
        // first one shown again (or a transient hang would be silently lost).
        appendEvent(ctx, "RECUPERADO", detail == null ? "condição normal restaurada" : detail);
    }

    private static String readAll(File f) {
        if (f == null || !f.isFile()) return "";
        StringBuilder sb = new StringBuilder();
        try (BufferedReader br = new BufferedReader(new InputStreamReader(
                new FileInputStream(f), StandardCharsets.UTF_8))) {
            String line;
            while ((line = br.readLine()) != null) {
                if (sb.length() > 0) sb.append('\n');
                sb.append(line);
            }
        } catch (Throwable ignored) {}
        return sb.toString();
    }

    private static String readTail(File f, int maxLines) {
        if (f == null || !f.isFile() || f.length() <= 0) return "";
        RandomAccessFile raf = null;
        try {
            raf = new RandomAccessFile(f, "r");
            long len = raf.length();
            int take = (int) Math.min(len, 4096L);
            byte[] bytes = new byte[take];
            raf.seek(len - take);
            raf.readFully(bytes);
            String text = new String(bytes, StandardCharsets.UTF_8);
            String[] lines = text.split("\n");
            StringBuilder sb = new StringBuilder();
            int added = 0;
            for (int i = lines.length - 1; i >= 0 && added < maxLines; --i) {
                String l = lines[i].trim();
                if (l.isEmpty()) continue;
                if (sb.length() > 0) sb.insert(0, "\n");
                sb.insert(0, l);
                added++;
            }
            return sb.toString();
        } catch (Throwable ignored) {
            return "";
        } finally {
            if (raf != null) try { raf.close(); } catch (Throwable ignored) {}
        }
    }

    static void installCrashGuard(Context context, final String tag) {
        if (context == null) return;
        synchronized (LOCK) {
            if (crashGuardInstalled) return;
            crashGuardInstalled = true;
        }
        final Context app = context.getApplicationContext();
        final Thread.UncaughtExceptionHandler previous = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler((thread, error) -> {
            try {
                StringWriter sw = new StringWriter();
                error.printStackTrace(new PrintWriter(sw));
                String reason = "Exceção não tratada no " + tag + " (" + thread.getName() + "): "
                        + error.getClass().getSimpleName()
                        + (error.getMessage() == null ? "" : ": " + error.getMessage());
                appendEvent(app, "CRASH_JAVA", reason + "\n" + sw);
                writeReasonFile(app, reason);
            } catch (Throwable ignored) {}
            if (previous != null) previous.uncaughtException(thread, error);
            else {
                android.os.Process.killProcess(android.os.Process.myPid());
                System.exit(10);
            }
        });
    }

    static void beginGameSession(Context ctx) {
        File dir = getDir(ctx);
        if (dir == null) return;
        try {
            String content = "inicio=" + stamp() + "\npid=" + android.os.Process.myPid() + "\n";
            try (FileOutputStream out = new FileOutputStream(new File(dir, SESSION_NAME))) {
                out.write(content.getBytes(StandardCharsets.UTF_8));
                out.flush();
                try { out.getFD().sync(); } catch (Throwable ignored) {}
            }
        } catch (Throwable ignored) {}
        appendEvent(ctx, "SESSAO", "Jogo iniciado (pid=" + android.os.Process.myPid() + ")");
        synchronized (LOCK) {
            fpsWindow.clear();
            lowStreak = 0;
            lastLowLog = 0L;
            lastVarLog = 0L;
            lastSampleWall = 0L;
            lastPerfSummary = "";
        }
    }

    static void endGameSession(Context ctx, String how) {
        File dir = getDir(ctx);
        if (dir == null) return;
        try { new File(dir, SESSION_NAME).delete(); } catch (Throwable ignored) {}
        // Keep FAILURE_NAME: if an error was detected it must still be shown.
        appendEvent(ctx, "SESSAO", "Jogo encerrado normalmente (" + (how == null ? "menu" : how) + ")");
    }

    static PendingFailure takePendingFailure(Context ctx) {
        File dir = getDir(ctx);
        if (dir == null) return null;
        File session = new File(dir, SESSION_NAME);
        File fail = new File(dir, FAILURE_NAME);
        boolean hasSession = session.isFile();
        boolean hasFail = fail.isFile();
        if (!hasSession && !hasFail) return null;
        String reason = hasFail ? readAll(fail).trim() : "";
        if (reason.isEmpty()) {
            if (hasSession)
                reason = "O jogo foi encerrado inesperadamente (crash nativo ou processo finalizado pelo sistema Android).";
            else
                reason = "O aplicativo foi encerrado inesperadamente.";
        }
        String tail = readTail(new File(dir, LOG_NAME), 4);
        try { fail.delete(); } catch (Throwable ignored) {}
        try { session.delete(); } catch (Throwable ignored) {}
        appendEvent(ctx, "DIAG", "Falha anterior detectada: " + reason.replace('\n', ' '));
        return new PendingFailure(reason, tail);
    }

    /**
     * Consumes only the pending failure marker (leaving sessao_ativa alone).
     * Used while the current game session is alive or on every resume so each
     * newly recorded error gets its own popup.
     */
    static PendingFailure takeFailureMarker(Context ctx) {
        File dir = getDir(ctx);
        if (dir == null) return null;
        File fail = new File(dir, FAILURE_NAME);
        if (!fail.isFile()) return null;
        String reason = readAll(fail).trim();
        if (reason.isEmpty()) reason = "Falha detectada no jogo/aplicativo.";
        String tail = readTail(new File(dir, LOG_NAME), 4);
        try { fail.delete(); } catch (Throwable ignored) {}
        appendEvent(ctx, "DIAG", "Falha detectada: " + reason.replace('\n', ' '));
        return new PendingFailure(reason, tail);
    }

    static boolean hasPendingFailureMarker(Context ctx) {
        File dir = getDir(ctx);
        return dir != null && new File(dir, FAILURE_NAME).isFile();
    }

    private static String flatten(String raw) {
        if (raw == null) return "";
        return raw.replace("\r", "").replace("\n", " | ").trim();
    }

    /** Called once per newly refreshed native perf sample (~1 s). */
    static void recordFpsSample(Context ctx, String raw, double renderFps, double logicFps,
                                double frameMs, int targetFps) {
        if (targetFps <= 0) targetFps = 30;
        double lowThreshold = targetFps * 0.80;
        synchronized (LOCK) {
            lastPerfSummary = String.format(Locale.US,
                    "render=%.1f logica=%.1f frame=%.1fms alvo=%d", renderFps, logicFps, frameMs, targetFps)
                    + " | " + flatten(raw);
            fpsWindow.addLast(renderFps);
            while (fpsWindow.size() > 8) fpsWindow.removeFirst();
            if (renderFps < lowThreshold) lowStreak++; else lowStreak = 0;

            long now = System.currentTimeMillis();
            boolean low = false;
            if (lowStreak >= 3) low = true;
            if (!low && fpsWindow.size() >= 3) {
                double sum = 0;
                int n = 0;
                int i = 0;
                int size = fpsWindow.size();
                for (Double d : fpsWindow) {
                    if (i++ >= size - 3) { sum += d; n++; }
                }
                if (n > 0 && (sum / n) < targetFps * 0.72) low = true;
            }
            if (low && now - lastLowLog > 15000L) {
                lastLowLog = now;
                appendEvent(ctx, "FPS_BAIXO", lastPerfSummary);
            }
            if (fpsWindow.size() >= 6) {
                double min = Double.MAX_VALUE, max = -Double.MAX_VALUE;
                for (Double d : fpsWindow) { min = Math.min(min, d); max = Math.max(max, d); }
                double range = max - min;
                if (range >= Math.max(8.0, targetFps * 0.35) && min < targetFps * 0.92
                        && now - lastVarLog > 20000L && now - lastLowLog > 3000L) {
                    lastVarLog = now;
                    appendEvent(ctx, "FPS_VARIANDO", String.format(Locale.US,
                            "FPS variando: min=%.1f max=%.1f (faixa %.1f) alvo=%d | %s",
                            min, max, range, targetFps, lastPerfSummary));
                }
            }
            lastSampleWall = now;
        }
    }

    static String lastPerformanceSummary() {
        return lastPerfSummary;
    }
}
