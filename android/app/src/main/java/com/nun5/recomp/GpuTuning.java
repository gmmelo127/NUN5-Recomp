package com.nun5.recomp;

import android.content.Context;
import android.content.SharedPreferences;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLSurface;
import android.opengl.GLES20;

import java.util.Locale;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * Detects the GPU once and applies a conservative, performance-safe default
 * profile on entry-level Mali GPUs (for example Mali-G57 on MediaTek Helio).
 * On those parts GSdx's shader-based anisotropic filtering is pathologically
 * expensive, and bilinear filtering costs a noticeable share of the frame
 * budget at 1080p. The user can still change both options in Recomp Settings.
 */
final class GpuTuning {
    private static final String KEY_RENDERER = "gpu_renderer";
    private static final String KEY_MALI_PROFILE = "mali_profile_v1";

    private GpuTuning() {}

    private static String renderer(Context ctx) {
        SharedPreferences p = ctx.getSharedPreferences(RecompMenuView.PREFS, Context.MODE_PRIVATE);
        String cached = p.getString(KEY_RENDERER, null);
        if (cached != null) return cached;
        String queried = queryEglRenderer();
        if (!queried.isEmpty()) p.edit().putString(KEY_RENDERER, queried).apply();
        return queried;
    }

    private static String queryEglRenderer() {
        EGLDisplay display = null;
        EGLContext context = null;
        EGLSurface surface = null;
        try {
            display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
            if (display == null || display == EGL14.EGL_NO_DISPLAY) return "";
            int[] version = new int[2];
            if (!EGL14.eglInitialize(display, version, 0, version, 1)) return "";
            int[] configAttribs = {
                    EGL14.EGL_RENDERABLE_TYPE, 0x4, // EGL_OPENGL_ES2_BIT
                    EGL14.EGL_SURFACE_TYPE, EGL14.EGL_PBUFFER_BIT,
                    EGL14.EGL_RED_SIZE, 8,
                    EGL14.EGL_GREEN_SIZE, 8,
                    EGL14.EGL_BLUE_SIZE, 8,
                    EGL14.EGL_NONE
            };
            EGLConfig[] configs = new EGLConfig[1];
            int[] numConfigs = new int[1];
            if (!EGL14.eglChooseConfig(display, configAttribs, 0, configs, 0, 1, numConfigs, 0)
                    || numConfigs[0] <= 0 || configs[0] == null) {
                return "";
            }
            int[] ctxAttribs = {EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE};
            context = EGL14.eglCreateContext(display, configs[0], EGL14.EGL_NO_CONTEXT, ctxAttribs, 0);
            if (context == null || context == EGL14.EGL_NO_CONTEXT) return "";
            int[] pbAttribs = {EGL14.EGL_WIDTH, 1, EGL14.EGL_HEIGHT, 1, EGL14.EGL_NONE};
            surface = EGL14.eglCreatePbufferSurface(display, configs[0], pbAttribs, 0);
            if (surface == null || surface == EGL14.EGL_NO_SURFACE) return "";
            if (!EGL14.eglMakeCurrent(display, surface, surface, context)) return "";
            String r = GLES20.glGetString(GLES20.GL_RENDERER);
            return r == null ? "" : r;
        } catch (Throwable ignored) {
            return "";
        } finally {
            try {
                if (display != null && display != EGL14.EGL_NO_DISPLAY) {
                    EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE,
                            EGL14.EGL_NO_CONTEXT);
                    if (surface != null && surface != EGL14.EGL_NO_SURFACE)
                        EGL14.eglDestroySurface(display, surface);
                    if (context != null && context != EGL14.EGL_NO_CONTEXT)
                        EGL14.eglDestroyContext(display, context);
                    EGL14.eglTerminate(display);
                }
            } catch (Throwable ignored) {
            }
        }
    }

    static boolean isLowEndMali(String renderer) {
        if (renderer == null) return false;
        String s = renderer.toLowerCase(Locale.US);
        if (!s.contains("mali")) return false;
        Matcher m = Pattern.compile("mali-[gt](\\d+)").matcher(s);
        if (m.find()) {
            try {
                int n = Integer.parseInt(m.group(1));
                // G31/G51/G52/G57/G68/G76/G77/G78 are two-digit generations (older Arm GPUs).
                return n < 100;
            } catch (Throwable ignored) {
                return true;
            }
        }
        return true;
    }

    static void applyProfileIfNeeded(Context ctx, SharedPreferences prefs) {
        if (prefs.getBoolean(KEY_MALI_PROFILE, false)) return;
        String r = renderer(ctx);
        if (r.isEmpty()) return; // retry on the next start if EGL failed transiently
        SharedPreferences.Editor ed = prefs.edit();
        ed.putBoolean(KEY_MALI_PROFILE, true);
        if (isLowEndMali(r)) {
            // Avoid the costly shader anisotropic path and bilinear sampling on
            // weak Mali parts; the menu still lets the user change both.
            ed.putInt("aniso", 0);
            ed.putInt("filter", 0);
        }
        ed.apply();
    }
}
