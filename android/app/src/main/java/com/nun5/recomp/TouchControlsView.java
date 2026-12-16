package com.nun5.recomp;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.view.MotionEvent;
import android.view.View;
import android.widget.Toast;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * On-screen PS2 controller overlay drawn above the SDLSurface.
 *
 * Every control has a normalized position (0..1) stored in SharedPreferences,
 * so the layout can be dragged in edit mode and saved. A persistent tool strip
 * toggles edit/save, hides the pad, and shows/hides the performance overlay.
 */
public class TouchControlsView extends View {
    private static final String PREFS = "touch_overlay";
    private static final int TYPE_BUTTON = 0;
    private static final int TYPE_STICK = 1;
    private static final int SHAPE_CIRCLE = 0;
    private static final int SHAPE_ROUNDED_SQUARE = 1;
    private static final int SHAPE_RECT = 2;

    // Button masks shared with host/window.cpp (ps2::set_pad_buttons bit layout).
    private static final int K_SELECT = 1 << 0;
    private static final int K_L3 = 1 << 1;
    private static final int K_R3 = 1 << 2;
    private static final int K_START = 1 << 3;
    private static final int K_UP = 1 << 4;
    private static final int K_RIGHT = 1 << 5;
    private static final int K_DOWN = 1 << 6;
    private static final int K_LEFT = 1 << 7;
    private static final int K_L2 = 1 << 8;
    private static final int K_R2 = 1 << 9;
    private static final int K_L1 = 1 << 10;
    private static final int K_R1 = 1 << 11;
    private static final int K_TRIANGLE = 1 << 12;
    private static final int K_CIRCLE = 1 << 13;
    private static final int K_CROSS = 1 << 14;
    private static final int K_SQUARE = 1 << 15;

    private static class Control {
        final String id;
        final String label;
        final int type;
        final int mask;
        final float defaultX, defaultY;
        final float radiusDp;
        final int shape;
        final float halfWDp, halfHDp;
        final float cornerDp;
        float x, y;
        boolean pressed;
        float sx, sy; // analog stick displacement -1..1

        Control(String id, String label, int type, int mask, float defaultX, float defaultY, float radiusDp) {
            this(id, label, type, mask, defaultX, defaultY, radiusDp, SHAPE_CIRCLE, radiusDp, radiusDp, radiusDp);
        }

        Control(String id, String label, int type, int mask, float defaultX, float defaultY,
                float radiusDp, int shape, float halfWDp, float halfHDp, float cornerDp) {
            this.id = id;
            this.label = label;
            this.type = type;
            this.mask = mask;
            this.defaultX = defaultX;
            this.defaultY = defaultY;
            this.radiusDp = radiusDp;
            this.shape = shape;
            this.halfWDp = halfWDp;
            this.halfHDp = halfHDp;
            this.cornerDp = cornerDp;
            this.x = defaultX;
            this.y = defaultY;
        }
    }

    private static class ToolButton {
        String id;
        String label;
        RectF rect = new RectF();
        boolean active;
    }

    private final MainActivity activity;
    private final SharedPreferences prefs;
    private final float density;
    private final Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint toolTextPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint fillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint strokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint shadowPaint = new Paint(Paint.ANTI_ALIAS_FLAG);

    private final List<Control> controls = new ArrayList<>();
    private final List<ToolButton> tools = new ArrayList<>();
    private final RectF toolRect = new RectF();
    private final Map<Integer, Integer> pointerControl = new HashMap<>(); // pointerId -> control index
    private int toolbarPointerId = -1;
    private String toolbarDownId = null;
    private int dragPointerId = -1;
    private int dragControl = -1;
    private float dragOffsetX, dragOffsetY;

    private boolean hidden = false;
    private boolean editing = false;
    private boolean perfEnabled = true;
    private int width, height;
    private int lastButtons = 0, lastLx = 128, lastLy = 128, lastRx = 128, lastRy = 128;

    public TouchControlsView(MainActivity activity) {
        super(activity);
        this.activity = activity;
        this.density = getResources().getDisplayMetrics().density;
        this.prefs = activity.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        setFocusable(false);
        setFocusableInTouchMode(false);
        setClickable(true);

        textPaint.setTextAlign(Paint.Align.CENTER);
        textPaint.setTypeface(Typeface.DEFAULT_BOLD);
        textPaint.setColor(0xFFFFFFFF);

        toolTextPaint.setTextAlign(Paint.Align.CENTER);
        toolTextPaint.setTypeface(Typeface.DEFAULT_BOLD);
        toolTextPaint.setTextSize(11f * getResources().getDisplayMetrics().scaledDensity);

        fillPaint.setStyle(Paint.Style.FILL);
        strokePaint.setStyle(Paint.Style.STROKE);
        shadowPaint.setStyle(Paint.Style.FILL);
        shadowPaint.setColor(0x55000000);

        buildControls();
        loadPrefs();
        buildTools();
    }

    private void buildControls() {
        // Left shoulder/trigger: rounded squares so they read differently from
        // the round face buttons and analog sticks.
        controls.add(new Control("l2", "L2", TYPE_BUTTON, K_L2, 0.100f, 0.310f, 22f,
                SHAPE_ROUNDED_SQUARE, 22f, 22f, 7f));
        controls.add(new Control("l1", "L1", TYPE_BUTTON, K_L1, 0.100f, 0.440f, 24f,
                SHAPE_ROUNDED_SQUARE, 24f, 24f, 7f));
        // Right shoulder/trigger
        controls.add(new Control("r2", "R2", TYPE_BUTTON, K_R2, 0.900f, 0.310f, 22f,
                SHAPE_ROUNDED_SQUARE, 22f, 22f, 7f));
        controls.add(new Control("r1", "R1", TYPE_BUTTON, K_R1, 0.900f, 0.440f, 24f,
                SHAPE_ROUNDED_SQUARE, 24f, 24f, 7f));
        // D-pad (moves as one group in edit mode)
        controls.add(new Control("up", "\u25B2", TYPE_BUTTON, K_UP, 0.150f, 0.610f, 26f));
        controls.add(new Control("down", "\u25BC", TYPE_BUTTON, K_DOWN, 0.150f, 0.850f, 26f));
        controls.add(new Control("left", "\u25C0", TYPE_BUTTON, K_LEFT, 0.095f, 0.730f, 26f));
        controls.add(new Control("right", "\u25B6", TYPE_BUTTON, K_RIGHT, 0.205f, 0.730f, 26f));
        // Face buttons (move as one group in edit mode)
        controls.add(new Control("triangle", "\u25B3", TYPE_BUTTON, K_TRIANGLE, 0.850f, 0.610f, 26f));
        controls.add(new Control("circle", "\u25CB", TYPE_BUTTON, K_CIRCLE, 0.910f, 0.730f, 26f));
        controls.add(new Control("cross", "\u2715", TYPE_BUTTON, K_CROSS, 0.850f, 0.850f, 26f));
        controls.add(new Control("square", "\u25A1", TYPE_BUTTON, K_SQUARE, 0.790f, 0.730f, 26f));
        // Center buttons: rectangles (wider than tall).
        controls.add(new Control("select", "SELECT", TYPE_BUTTON, K_SELECT, 0.460f, 0.900f, 15f,
                SHAPE_RECT, 30f, 15f, 6f));
        controls.add(new Control("start", "START", TYPE_BUTTON, K_START, 0.540f, 0.900f, 15f,
                SHAPE_RECT, 30f, 15f, 6f));
        controls.add(new Control("l3", "L3", TYPE_BUTTON, K_L3, 0.330f, 0.930f, 20f));
        controls.add(new Control("r3", "R3", TYPE_BUTTON, K_R3, 0.660f, 0.930f, 20f));
        // Analog sticks (L = movement, R = camera)
        controls.add(new Control("ls", "L", TYPE_STICK, 0, 0.330f, 0.730f, 56f));
        controls.add(new Control("rs", "R", TYPE_STICK, 0, 0.660f, 0.730f, 56f));
    }

    private static String dragGroup(Control c) {
        switch (c.id) {
            case "triangle":
            case "circle":
            case "cross":
            case "square":
                return "face";
            case "up":
            case "down":
            case "left":
            case "right":
                return "dpad";
            default:
                return null;
        }
    }

    private static boolean sameDragGroup(Control a, Control b) {
        if (a == b) return true;
        String ga = dragGroup(a);
        return ga != null && ga.equals(dragGroup(b));
    }

    private void loadPrefs() {
        hidden = prefs.getBoolean("pad_hidden", false);
        perfEnabled = prefs.getBoolean("perf_enabled", true);
        for (Control c : controls) {
            c.x = prefs.getFloat("pos_" + c.id + "_x", c.defaultX);
            c.y = prefs.getFloat("pos_" + c.id + "_y", c.defaultY);
        }
    }

    private void saveLayout() {
        SharedPreferences.Editor ed = prefs.edit();
        for (Control c : controls) {
            ed.putFloat("pos_" + c.id + "_x", c.x);
            ed.putFloat("pos_" + c.id + "_y", c.y);
        }
        ed.putBoolean("pad_hidden", hidden);
        ed.commit();
    }

    public boolean isPerfEnabled() {
        return perfEnabled;
    }

    private void buildTools() {
        tools.clear();
        if (hidden) {
            // Hidden overlay leaves only a translucent three-bar icon; all
            // text buttons disappear until it is tapped again.
            ToolButton show = new ToolButton();
            show.id = "show";
            show.label = "";
            tools.add(show);
            layoutTools();
            return;
        }
        if (!editing) {
            ToolButton fps = new ToolButton();
            fps.id = "fps";
            fps.label = perfEnabled ? "FPS ON" : "FPS OFF";
            fps.active = perfEnabled;
            tools.add(fps);
            ToolButton edit = new ToolButton();
            edit.id = "edit";
            edit.label = "EDITAR";
            tools.add(edit);
            ToolButton save = new ToolButton();
            save.id = "save";
            save.label = "SALVAR";
            save.active = true;
            tools.add(save);
        } else {
            ToolButton save = new ToolButton();
            save.id = "save";
            save.label = "SALVAR";
            save.active = true;
            tools.add(save);
            ToolButton edit = new ToolButton();
            edit.id = "edit";
            edit.label = "EDITANDO";
            edit.active = true;
            tools.add(edit);
            ToolButton fps = new ToolButton();
            fps.id = "fps";
            fps.label = perfEnabled ? "FPS ON" : "FPS OFF";
            fps.active = perfEnabled;
            tools.add(fps);
        }
        ToolButton hide = new ToolButton();
        hide.id = "hide";
        hide.label = "OCULTAR";
        tools.add(hide);
        layoutTools();
    }

    private void layoutTools() {
        final float margin = 8f * density;
        final float gap = 6f * density;
        final float height = 32f * density;
        final float padX = 9f * density;
        final float top = margin;
        float total = 0f;
        float[] widths = new float[tools.size()];
        for (int i = 0; i < tools.size(); ++i) {
            ToolButton t = tools.get(i);
            widths[i] = Math.max(44f * density, toolTextPaint.measureText(t.label) + padX * 2f);
            total += widths[i];
        }
        total += gap * Math.max(0, tools.size() - 1);
        float x = Math.max(margin, width - margin - total);
        for (int i = 0; i < tools.size(); ++i) {
            ToolButton t = tools.get(i);
            t.rect.set(x, top, x + widths[i], top + height);
            x += widths[i] + gap;
        }
        toolRect.set(margin, top, Math.max(margin + 1f, width - margin), top + height);
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        width = w;
        height = h;
        layoutTools();
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        if (width <= 0 || height <= 0) return;

        if (!hidden) {
            for (Control c : controls) {
                drawControl(canvas, c);
            }
        }
        drawToolbar(canvas);
        if (editing && !hidden) {
            String hint = "Arraste os botoes. Toque em SALVAR para gravar.";
            textPaint.setTextSize(12f * getResources().getDisplayMetrics().scaledDensity);
            textPaint.setColor(0xFFFFFFFF);
            float tw = textPaint.measureText(hint);
            float y = height - 12f * density;
            shadowPaint.setColor(0xAA000000);
            canvas.drawRoundRect(new RectF(width * 0.5f - tw * 0.5f - 10f * density, y - 17f * density,
                    width * 0.5f + tw * 0.5f + 10f * density, y + 7f * density),
                    8f * density, 8f * density, shadowPaint);
            canvas.drawText(hint, width * 0.5f, y, textPaint);
        }
    }

    private void drawControl(Canvas canvas, Control c) {
        final float cx = c.x * width;
        final float cy = c.y * height;
        final float radius = c.radiusDp * density;
        if (c.type == TYPE_STICK) {
            // Base circle
            fillPaint.setColor(0x33000000);
            canvas.drawCircle(cx, cy, radius, fillPaint);
            strokePaint.setColor(editing ? 0xFF4FC3F7 : 0x80FFFFFF);
            strokePaint.setStrokeWidth((editing ? 3f : 2f) * density);
            canvas.drawCircle(cx, cy, radius, strokePaint);
            // Knob
            final float maxR = radius * 0.62f;
            final float kx = cx + c.sx * maxR;
            final float ky = cy + c.sy * maxR;
            fillPaint.setColor(c.pressed ? 0xCCFFC107 : 0x99FFFFFF);
            canvas.drawCircle(kx, ky, radius * 0.38f, fillPaint);
            strokePaint.setColor(0xCCFFFFFF);
            strokePaint.setStrokeWidth(1.5f * density);
            canvas.drawCircle(kx, ky, radius * 0.38f, strokePaint);
            // Label inside the knob
            textPaint.setColor(c.pressed ? 0xFF000000 : 0xCC000000);
            textPaint.setTextSize(radius * 0.34f);
            Paint.FontMetrics fm = textPaint.getFontMetrics();
            float baseY = ky - (fm.ascent + fm.descent) * 0.5f;
            canvas.drawText(c.label, kx, baseY, textPaint);
            return;
        }

        if (c.pressed) {
            fillPaint.setColor(0x99FFC107);
            strokePaint.setColor(0xFFFFFFFF);
        } else {
            fillPaint.setColor(0x55000000);
            strokePaint.setColor(editing ? 0xFF4FC3F7 : 0x99FFFFFF);
        }
        strokePaint.setStrokeWidth((c.pressed || editing ? 2.5f : 2f) * density);
        final float hw = halfWidthPx(c);
        final float hh = halfHeightPx(c);
        if (c.shape == SHAPE_CIRCLE) {
            canvas.drawCircle(cx, cy, radius, fillPaint);
            canvas.drawCircle(cx, cy, radius, strokePaint);
        } else {
            final float corner = c.cornerDp * density;
            canvas.drawRoundRect(cx - hw, cy - hh, cx + hw, cy + hh, corner, corner, fillPaint);
            canvas.drawRoundRect(cx - hw, cy - hh, cx + hw, cy + hh, corner, corner, strokePaint);
        }

        // Scale text to fit the shape, smaller for long labels.
        float textSize;
        if (c.shape == SHAPE_CIRCLE) {
            textSize = radius * 0.72f;
            if (c.label.length() >= 5) textSize = radius * 0.46f;
            else if (c.label.length() >= 3) textSize = radius * 0.58f;
        } else {
            textSize = Math.min(hw, hh) * 0.66f;
            if (c.label.length() >= 5) textSize *= 0.90f;
            else if (c.label.length() >= 3) textSize *= 0.86f;
        }
        textPaint.setTextSize(textSize);
        textPaint.setColor(c.pressed ? 0xFF000000 : 0xEEFFFFFF);
        Paint.FontMetrics fm = textPaint.getFontMetrics();
        float baseY = cy - (fm.ascent + fm.descent) * 0.5f;
        canvas.drawText(c.label, cx, baseY, textPaint);
    }

    private void drawToolbar(Canvas canvas) {
        shadowPaint.setColor(0xAA000000);
        for (ToolButton t : tools) {
            if (!t.id.equals("show"))
                canvas.drawRoundRect(t.rect, 8f * density, 8f * density, shadowPaint);
        }
        for (ToolButton t : tools) {
            if (t.id.equals("show")) {
                // Hidden state: only a translucent three-bar (hamburger) icon.
                final float cx = t.rect.centerX();
                final float cy = t.rect.centerY();
                final float barW = 21f * density;
                final float barH = 3f * density;
                final float gap = 5f * density;
                final float total = barH * 3f + gap * 2f;
                final float top = cy - total * 0.5f;
                final boolean down = t.id.equals(toolbarDownId);
                for (int i = 0; i < 3; ++i) {
                    final float y = top + i * (barH + gap);
                    fillPaint.setColor(0x66000000);
                    canvas.drawRoundRect(cx - barW * 0.5f + 1.5f * density, y + 1.5f * density,
                            cx + barW * 0.5f + 1.5f * density, y + barH + 1.5f * density,
                            barH * 0.5f, barH * 0.5f, fillPaint);
                }
                fillPaint.setColor(down ? 0xCCFFFFFF : 0x99FFFFFF);
                for (int i = 0; i < 3; ++i) {
                    final float y = top + i * (barH + gap);
                    canvas.drawRoundRect(cx - barW * 0.5f, y, cx + barW * 0.5f, y + barH,
                            barH * 0.5f, barH * 0.5f, fillPaint);
                }
                continue;
            }
            if (t.id.equals("save")) fillPaint.setColor(0xDD1B5E20);
            else if (t.id.equals("edit")) fillPaint.setColor(t.active ? 0xDDE65100 : 0xCC202020);
            else if (t.id.equals("fps")) fillPaint.setColor(t.active ? 0xDD1B5E20 : 0xCC202020);
            else if (t.id.equals("hide")) fillPaint.setColor(0xCC202020);
            else fillPaint.setColor(0xDD1565C0);
            canvas.drawRoundRect(t.rect, 8f * density, 8f * density, fillPaint);
            strokePaint.setColor(t.id.equals(toolbarDownId) ? 0xFFFFFFFF : 0x99FFFFFF);
            strokePaint.setStrokeWidth(1.5f * density);
            canvas.drawRoundRect(t.rect, 8f * density, 8f * density, strokePaint);
            toolTextPaint.setColor(Color.WHITE);
            Paint.FontMetrics fm = toolTextPaint.getFontMetrics();
            float baseY = t.rect.centerY() - (fm.ascent + fm.descent) * 0.5f;
            canvas.drawText(t.label, t.rect.centerX(), baseY, toolTextPaint);
        }
    }

    private float halfWidthPx(Control c) {
        return (c.shape == SHAPE_CIRCLE ? c.radiusDp : c.halfWDp) * density;
    }

    private float halfHeightPx(Control c) {
        return (c.shape == SHAPE_CIRCLE ? c.radiusDp : c.halfHDp) * density;
    }

    private RectF controlRect(Control c) {
        float cx = c.x * width;
        float cy = c.y * height;
        float hw = halfWidthPx(c);
        float hh = halfHeightPx(c);
        return new RectF(cx - hw, cy - hh, cx + hw, cy + hh);
    }

    private boolean controlContains(Control c, float px, float py, float scale) {
        float cx = c.x * width;
        float cy = c.y * height;
        if (c.shape == SHAPE_CIRCLE) {
            float r = c.radiusDp * density * scale;
            float dx = px - cx, dy = py - cy;
            return dx * dx + dy * dy <= r * r;
        }
        return Math.abs(px - cx) <= halfWidthPx(c) * scale &&
               Math.abs(py - cy) <= halfHeightPx(c) * scale;
    }

    private int hitTool(float px, float py) {
        for (int i = 0; i < tools.size(); ++i) {
            if (tools.get(i).rect.contains(px, py)) return i;
        }
        return -1;
    }

    private int hitControl(float px, float py) {
        if (hidden) return -1;
        int best = -1;
        float bestDist = Float.MAX_VALUE;
        for (int i = 0; i < controls.size(); ++i) {
            Control c = controls.get(i);
            float scale = c.type == TYPE_STICK ? 1.05f
                    : (c.shape == SHAPE_CIRCLE ? 1.25f : 1.05f);
            if (!controlContains(c, px, py, scale)) continue;
            float cx = c.x * width;
            float cy = c.y * height;
            float dx = px - cx, dy = py - cy;
            float d2 = dx * dx + dy * dy;
            if (d2 < bestDist) {
                best = i;
                bestDist = d2;
            }
        }
        return best;
    }

    private void handlePointerDown(int pointerId, float px, float py) {
        int ti = hitTool(px, py);
        if (ti >= 0) {
            toolbarPointerId = pointerId;
            toolbarDownId = tools.get(ti).id;
            invalidate();
            return;
        }
        if (hidden) return;
        int ci = hitControl(px, py);
        if (ci < 0) return;
        Control c = controls.get(ci);
        if (editing) {
            dragPointerId = pointerId;
            dragControl = ci;
            dragOffsetX = px - c.x * width;
            dragOffsetY = py - c.y * height;
            invalidate();
            return;
        }
        pointerControl.put(pointerId, ci);
        if (c.type == TYPE_STICK) {
            c.pressed = true;
            updateStick(c, px, py);
        } else {
            c.pressed = true;
        }
        pushState();
        invalidate();
    }

    private void updateStick(Control c, float px, float py) {
        float cx = c.x * width;
        float cy = c.y * height;
        float maxR = c.radiusDp * density * 0.85f;
        float dx = (px - cx) / maxR;
        float dy = (py - cy) / maxR;
        float len = (float) Math.sqrt(dx * dx + dy * dy);
        if (len > 1f) {
            dx /= len;
            dy /= len;
        }
        c.sx = dx;
        c.sy = dy;
    }

    private void handlePointerMove(int pointerId, float px, float py) {
        if (pointerId == toolbarPointerId) {
            int ti = hitTool(px, py);
            String now = ti >= 0 ? tools.get(ti).id : null;
            if (now == null ? toolbarDownId != null : !now.equals(toolbarDownId)) {
                toolbarDownId = null;
                invalidate();
            }
            return;
        }
        if (editing && pointerId == dragPointerId && dragControl >= 0) {
            Control c = controls.get(dragControl);
            final float w = Math.max(1, width);
            final float h = Math.max(1, height);
            final float nx = (px - dragOffsetX) / w;
            final float ny = (py - dragOffsetY) / h;
            float dx = nx - c.x;
            float dy = ny - c.y;
            // Face buttons and D-pad arrows move as a group, preserving their
            // relative geometry and staying inside the screen together.
            float dxMin = -Float.MAX_VALUE, dxMax = Float.MAX_VALUE;
            float dyMin = -Float.MAX_VALUE, dyMax = Float.MAX_VALUE;
            for (Control m : controls) {
                if (!sameDragGroup(c, m)) continue;
                float minX = Math.min(0.5f, halfWidthPx(m) / w);
                float minY = Math.min(0.5f, halfHeightPx(m) / h);
                dxMin = Math.max(dxMin, minX - m.x);
                dxMax = Math.min(dxMax, 1f - minX - m.x);
                dyMin = Math.max(dyMin, minY - m.y);
                dyMax = Math.min(dyMax, 1f - minY - m.y);
            }
            dx = (dxMin <= dxMax) ? Math.max(dxMin, Math.min(dxMax, dx)) : 0f;
            dy = (dyMin <= dyMax) ? Math.max(dyMin, Math.min(dyMax, dy)) : 0f;
            for (Control m : controls) {
                if (!sameDragGroup(c, m)) continue;
                m.x += dx;
                m.y += dy;
            }
            invalidate();
            return;
        }
        Integer idx = pointerControl.get(pointerId);
        if (idx == null) return;
        Control c = controls.get(idx);
        if (c.type == TYPE_STICK) {
            updateStick(c, px, py);
            pushState();
            invalidate();
        } else {
            float scale = c.shape == SHAPE_CIRCLE ? 1.9f : 1.5f;
            boolean inside = controlContains(c, px, py, scale);
            if (inside != c.pressed) {
                c.pressed = inside;
                pushState();
                invalidate();
            }
        }
    }

    private void handlePointerUp(int pointerId, float px, float py, boolean cancel) {
        if (pointerId == toolbarPointerId) {
            int ti = cancel ? -1 : hitTool(px, py);
            String upId = ti >= 0 ? tools.get(ti).id : null;
            if (upId != null && upId.equals(toolbarDownId)) {
                onTool(upId);
            }
            toolbarPointerId = -1;
            toolbarDownId = null;
            invalidate();
            return;
        }
        if (editing && pointerId == dragPointerId) {
            dragPointerId = -1;
            dragControl = -1;
            invalidate();
            return;
        }
        Integer idx = pointerControl.remove(pointerId);
        if (idx != null) {
            Control c = controls.get(idx);
            c.pressed = false;
            c.sx = 0f;
            c.sy = 0f;
            pushState();
            invalidate();
        }
    }

    private void onTool(String id) {
        if (id.equals("fps")) {
            perfEnabled = !perfEnabled;
            prefs.edit().putBoolean("perf_enabled", perfEnabled).apply();
            activity.setPerfOverlayEnabled(perfEnabled);
            buildTools();
            invalidate();
        } else if (id.equals("edit")) {
            editing = !editing;
            releaseInputs();
            buildTools();
            invalidate();
        } else if (id.equals("save")) {
            saveLayout();
            Toast.makeText(activity, "Layout dos botoes salvo", Toast.LENGTH_SHORT).show();
            editing = false;
            buildTools();
            invalidate();
        } else if (id.equals("hide")) {
            editing = false;
            dragPointerId = -1;
            dragControl = -1;
            releaseInputs();
            hidden = true;
            prefs.edit().putBoolean("pad_hidden", true).apply();
            buildTools();
            invalidate();
        } else if (id.equals("show")) {
            hidden = false;
            prefs.edit().putBoolean("pad_hidden", false).apply();
            buildTools();
            invalidate();
        }
    }

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        if (width <= 0 || height <= 0) return true;
        final int action = event.getActionMasked();
        switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN: {
                int idx = event.getActionIndex();
                handlePointerDown(event.getPointerId(idx), event.getX(idx), event.getY(idx));
                return true;
            }
            case MotionEvent.ACTION_MOVE: {
                for (int i = 0; i < event.getPointerCount(); ++i) {
                    handlePointerMove(event.getPointerId(i), event.getX(i), event.getY(i));
                }
                return true;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP: {
                int idx = event.getActionIndex();
                handlePointerUp(event.getPointerId(idx), event.getX(idx), event.getY(idx), false);
                return true;
            }
            case MotionEvent.ACTION_CANCEL: {
                releaseInputs();
                return true;
            }
            default:
                return true;
        }
    }

    /** Releases every virtual button/stick and clears pointers (pause/hide). */
    public void releaseInputs() {
        pointerControl.clear();
        toolbarPointerId = -1;
        toolbarDownId = null;
        dragPointerId = -1;
        dragControl = -1;
        for (Control c : controls) {
            c.pressed = false;
            c.sx = 0f;
            c.sy = 0f;
        }
        pushState();
        invalidate();
    }

    private void pushState() {
        int buttons = 0;
        int lx = 128, ly = 128, rx = 128, ry = 128;
        for (Control c : controls) {
            if (c.type == TYPE_BUTTON) {
                if (c.pressed) buttons |= c.mask;
            } else if (c.id.equals("ls")) {
                lx = clampAxis(128f + c.sx * 127f);
                ly = clampAxis(128f + c.sy * 127f);
            } else if (c.id.equals("rs")) {
                rx = clampAxis(128f + c.sx * 127f);
                ry = clampAxis(128f + c.sy * 127f);
            }
        }
        if (buttons != lastButtons || lx != lastLx || ly != lastLy || rx != lastRx || ry != lastRy) {
            lastButtons = buttons;
            lastLx = lx;
            lastLy = ly;
            lastRx = rx;
            lastRy = ry;
            activity.setVirtualPadState(buttons, lx, ly, rx, ry);
        }
    }

    private static int clampAxis(float v) {
        return Math.max(0, Math.min(255, Math.round(v)));
    }
}
