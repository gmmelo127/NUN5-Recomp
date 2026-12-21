package com.nun5.recomp;

import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;

/**
 * Lightweight main-thread watchdog: a 500 ms heartbeat posted on the UI
 * looper is compared against wall time from a background thread. If the UI
 * thread stops responding for >10 s the event is written to diagnostico.log
 * and a failure reason is recorded for the next launch popup.
 */
final class UiHangGuard {
    private static final long HANG_MS = 10000L;

    private final Context app;
    private final String prefix;
    private final String label;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private volatile long lastBeat = 0L;
    private volatile boolean active = false;
    private volatile boolean reported = false;
    private Thread thread;
    private boolean destroyed = false;

    private final Runnable heartbeat = new Runnable() {
        @Override public void run() {
            lastBeat = SystemClock.uptimeMillis();
            if (active) handler.postDelayed(this, 500L);
        }
    };

    UiHangGuard(Context context, String label) {
        this.app = context.getApplicationContext();
        this.label = label;
        this.prefix = "App Android travou: " + label + " sem resposta";
    }

    void start() {
        if (destroyed) return;
        active = true;
        lastBeat = SystemClock.uptimeMillis();
        handler.removeCallbacks(heartbeat);
        handler.post(heartbeat);
        if (thread == null) {
            thread = new Thread(() -> {
                while (!destroyed && !Thread.currentThread().isInterrupted()) {
                    try { Thread.sleep(2000L); } catch (InterruptedException e) { return; }
                    if (!active) continue;
                    long now = SystemClock.uptimeMillis();
                    long elapsed = now - lastBeat;
                    if (elapsed > HANG_MS) {
                        if (!reported) {
                            reported = true;
                            DiagnosticsLogger.reportHang(app, prefix,
                                    "interface sem resposta há " + (elapsed / 1000L) + " s");
                        }
                    } else if (reported) {
                        reported = false;
                        DiagnosticsLogger.recoverHang(app, prefix,
                                label + " voltou a responder após " + (elapsed / 1000L) + " s");
                    }
                }
            }, "nun5-ui-watchdog");
            thread.setDaemon(true);
            thread.start();
        }
    }

    void stop() {
        active = false;
        handler.removeCallbacks(heartbeat);
    }

    void destroy() {
        destroyed = true;
        stop();
        if (thread != null) {
            thread.interrupt();
            thread = null;
        }
    }
}
