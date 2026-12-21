package com.nun5.recomp;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.view.MotionEvent;
import android.view.View;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * On-screen PS2 pad. Only a translucent three-bar icon is shown for the menu;
 * the gamepad controls keep the previous visual language, with a PS2-style
 * cross D-pad. Positions are editable from Recomp Settings.
 */
public class TouchControlsView extends View {
    private static final String PREFS = "touch_overlay";
    private static final int TYPE_BUTTON = 0;
    private static final int TYPE_STICK = 1;
    private static final int SHAPE_CIRCLE = 0;
    private static final int SHAPE_ROUNDED_SQUARE = 1;
    private static final int SHAPE_RECT = 2;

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
        final String id, label;
        final int type, mask, shape;
        final float defaultX, defaultY, radiusDp, halfWDp, halfHDp, cornerDp;
        float x, y, sx, sy;
        boolean pressed;
        Control(String id, String label, int type, int mask, float dx, float dy, float radiusDp) {
            this(id, label, type, mask, dx, dy, radiusDp, SHAPE_CIRCLE, radiusDp, radiusDp, radiusDp);
        }
        Control(String id, String label, int type, int mask, float dx, float dy, float radiusDp,
                int shape, float hw, float hh, float corner) {
            this.id = id; this.label = label; this.type = type; this.mask = mask;
            this.defaultX = dx; this.defaultY = dy; this.radiusDp = radiusDp; this.shape = shape;
            this.halfWDp = hw; this.halfHDp = hh; this.cornerDp = corner;
            this.x = dx; this.y = dy;
        }
    }

    private final MainActivity activity;
    private final SharedPreferences prefs;
    private final SharedPreferences settingsPrefs;
    private final float density;
    private final Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint fillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint strokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint shadowPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final List<Control> controls = new ArrayList<>();
    private final Control runButton = new Control("run", "RUN", TYPE_BUTTON, K_L2, 0f, 0f, 21f);
    private final Map<Integer, Integer> pointerControl = new HashMap<>();
    private final RectF menuRect = new RectF();
    private final RectF saveRect = new RectF();
    private final Path checkPath = new Path();
    private boolean menuPressed = false;
    private boolean editing = false;
    private boolean rightTouchLayout = false;
    private boolean gamepadConnected = false;
    private boolean controlsVisible = true;
    private boolean runAvailable = false;
    private boolean runLatched = false;
    private int rightDragPointerId = -1;
    private float rightDragStartX, rightDragStartY, rightDragX, rightDragY, rightDragMaxR;
    private int dragPointerId = -1, dragControl = -1;
    private float dragOffsetX, dragOffsetY;
    private int width, height;
    private int lastButtons = 0, lastLx = 128, lastLy = 128, lastRx = 128, lastRy = 128;

    public TouchControlsView(MainActivity activity) {
        super(activity);
        this.activity = activity;
        this.density = getResources().getDisplayMetrics().density;
        this.prefs = activity.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        this.settingsPrefs = activity.getSharedPreferences(RecompMenuView.PREFS, Context.MODE_PRIVATE);
        setFocusable(false);
        setFocusableInTouchMode(false);
        setClickable(true);
        textPaint.setTextAlign(Paint.Align.CENTER);
        textPaint.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
        fillPaint.setStyle(Paint.Style.FILL);
        strokePaint.setStyle(Paint.Style.STROKE);
        shadowPaint.setStyle(Paint.Style.FILL);
        shadowPaint.setColor(0x55000000);
        buildControls();
        loadPrefs();
        rightTouchLayout = settingsPrefs.getInt("control_layout", 0) == 1;
    }

    /** Re-reads layout/visibility settings from the shared Recomp Settings prefs. */
    public void refreshSettings() {
        boolean next = settingsPrefs.getInt("control_layout", 0) == 1;
        if (next != rightTouchLayout) {
            rightTouchLayout = next;
            releaseInputs();
            invalidate();
        }
        updateControlsVisibility();
    }

    public void setGamepadConnected(boolean connected) {
        if (gamepadConnected == connected) return;
        gamepadConnected = connected;
        updateControlsVisibility();
    }

    private void updateControlsVisibility() {
        boolean show = editing || !gamepadConnected
                || settingsPrefs.getBoolean("touch_controls", false);
        if (show != controlsVisible) {
            controlsVisible = show;
            releaseInputs();
            invalidate();
        }
    }

    private static String vibKey(Control c) {
        switch (c.id) {
            case "cross": case "square": case "triangle": case "circle":
            case "start": case "select": case "r1": case "r2": case "l1": case "l2":
                return c.id;
            case "run": return "l2";
            case "up": case "down": case "left": case "right": return "dpad";
            default: return null;
        }
    }

    private void vibrateControl(Control c) {
        if (editing) return;
        String key = vibKey(c);
        if (key != null) activity.vibrateFor(key);
    }

    private static int pressedOutlineColor(String id) {
        switch (id) {
            case "cross": return 0xFF81D4FA;    // azul claro
            case "triangle": return 0xFFA5E08A; // verde claro
            case "square": return 0xFFFF9EC4;   // rosa claro
            case "circle": return 0xFFFF8A80;   // vermelho claro
            default: return 0xFFFFFFFF;
        }
    }

    private float runCenterX() {
        Control ls = findControl("ls");
        return (ls != null ? ls.x : 0.33f) * width;
    }

    private float runCenterY() {
        Control ls = findControl("ls");
        float base = (ls != null ? ls.y : 0.73f) * height;
        float r = (ls != null ? ls.radiusDp : 56f) * density;
        return Math.max(30f * density, base - r - 34f * density);
    }

    private void updateRunAvailability() {
        Control ls = findControl("ls");
        boolean avail = rightTouchLayout && ls != null && ls.pressed && ls.sy <= -0.45f
                && width > 0 && height > 0;
        if (!avail && runLatched) {
            runLatched = false;
            pushState();
        }
        if (avail != runAvailable) {
            runAvailable = avail;
            invalidate();
        }
    }

    private boolean hitRunButton(float px, float py) {
        if (!runAvailable) return false;
        float r = runButton.radiusDp * density * 1.45f;
        float dx = px - runCenterX(), dy = py - runCenterY();
        return dx * dx + dy * dy <= r * r;
    }

    private boolean tryLatchRun(float px, float py) {
        if (runAvailable && hitRunButton(px, py)) {
            if (!runLatched) {
                runLatched = true;
                activity.vibrateFor("l2");
                pushState();
                invalidate();
            }
            return true;
        }
        return false;
    }

    private void buildControls() {
        controls.add(new Control("l2", "L2", TYPE_BUTTON, K_L2, 0.100f, 0.300f, 22f,
                SHAPE_ROUNDED_SQUARE, 22f, 22f, 7f));
        controls.add(new Control("l1", "L1", TYPE_BUTTON, K_L1, 0.100f, 0.440f, 24f,
                SHAPE_ROUNDED_SQUARE, 24f, 24f, 7f));
        controls.add(new Control("r2", "R2", TYPE_BUTTON, K_R2, 0.900f, 0.300f, 22f,
                SHAPE_ROUNDED_SQUARE, 22f, 22f, 7f));
        controls.add(new Control("r1", "R1", TYPE_BUTTON, K_R1, 0.900f, 0.440f, 24f,
                SHAPE_ROUNDED_SQUARE, 24f, 24f, 7f));
        // D-pad: one shared center; drawn as a PS2-style cross.
        controls.add(new Control("up", "▲", TYPE_BUTTON, K_UP, 0.150f, 0.730f, 58f));
        controls.add(new Control("down", "▼", TYPE_BUTTON, K_DOWN, 0.150f, 0.730f, 58f));
        controls.add(new Control("left", "◀", TYPE_BUTTON, K_LEFT, 0.150f, 0.730f, 58f));
        controls.add(new Control("right", "▶", TYPE_BUTTON, K_RIGHT, 0.150f, 0.730f, 58f));
        // Face buttons
        controls.add(new Control("triangle", "△", TYPE_BUTTON, K_TRIANGLE, 0.850f, 0.610f, 26f));
        controls.add(new Control("circle", "○", TYPE_BUTTON, K_CIRCLE, 0.910f, 0.730f, 26f));
        controls.add(new Control("cross", "✕", TYPE_BUTTON, K_CROSS, 0.850f, 0.850f, 26f));
        controls.add(new Control("square", "□", TYPE_BUTTON, K_SQUARE, 0.790f, 0.730f, 26f));
        controls.add(new Control("select", "SELECT", TYPE_BUTTON, K_SELECT, 0.460f, 0.900f, 15f,
                SHAPE_RECT, 30f, 15f, 6f));
        controls.add(new Control("start", "START", TYPE_BUTTON, K_START, 0.540f, 0.900f, 15f,
                SHAPE_RECT, 30f, 15f, 6f));
        controls.add(new Control("l3", "L3", TYPE_BUTTON, K_L3, 0.330f, 0.930f, 20f));
        controls.add(new Control("r3", "R3", TYPE_BUTTON, K_R3, 0.660f, 0.930f, 20f));
        controls.add(new Control("ls", "L", TYPE_STICK, 0, 0.330f, 0.730f, 56f));
        controls.add(new Control("rs", "R", TYPE_STICK, 0, 0.660f, 0.730f, 56f));
    }

    private Control findControl(String id) {
        for (Control c : controls) if (c.id.equals(id)) return c;
        return null;
    }

    private boolean isDpad(Control c) {
        return c.id.equals("up") || c.id.equals("down") || c.id.equals("left") || c.id.equals("right");
    }

    private static boolean sameDragGroup(Control a, Control b) {
        if (a == b) return true;
        boolean da = a.id.equals("up") || a.id.equals("down") || a.id.equals("left") || a.id.equals("right");
        boolean db = b.id.equals("up") || b.id.equals("down") || b.id.equals("left") || b.id.equals("right");
        if (da && db) return true;
        boolean fa = a.id.equals("triangle") || a.id.equals("circle") || a.id.equals("cross") || a.id.equals("square");
        boolean fb = b.id.equals("triangle") || b.id.equals("circle") || b.id.equals("cross") || b.id.equals("square");
        return fa && fb;
    }

    private void loadPrefs() {
        for (Control c : controls) {
            c.x = prefs.getFloat("pos_" + c.id + "_x", c.defaultX);
            c.y = prefs.getFloat("pos_" + c.id + "_y", c.defaultY);
        }
        // Migrate old separate D-pad arrows to a single shared center.
        Control up = findControl("up"), down = findControl("down"), left = findControl("left"), right = findControl("right");
        if (prefs.contains("pos_up_x") && up != null) {
            float cx = (up.x + down.x + left.x + right.x) * 0.25f;
            float cy = (up.y + down.y + left.y + right.y) * 0.25f;
            up.x = down.x = left.x = right.x = cx;
            up.y = down.y = left.y = right.y = cy;
        }
    }

    private void saveLayout() {
        SharedPreferences.Editor ed = prefs.edit();
        for (Control c : controls) {
            ed.putFloat("pos_" + c.id + "_x", c.x);
            ed.putFloat("pos_" + c.id + "_y", c.y);
        }
        ed.commit();
    }

    public boolean isEditing() { return editing; }

    public void toggleEditing() {
        if (editing) {
            finishEditing();
        } else {
            editing = true;
            updateControlsVisibility();
            releaseInputs();
            invalidate();
        }
    }

    private void finishEditing() {
        if (!editing) return;
        editing = false;
        saveLayout();
        updateControlsVisibility();
        releaseInputs();
        try {
            android.widget.Toast.makeText(activity, "Layout dos controles salvo",
                    android.widget.Toast.LENGTH_SHORT).show();
        } catch (Throwable ignored) {}
        invalidate();
    }

    private void layoutSaveButton() {
        if (width <= 0 || height <= 0) return;
        final float size = 58f * density;
        final float margin = 10f * density;
        final float top = 8f * density + 44f * density + 12f * density;
        saveRect.set(width - margin - size, top, width - margin, top + size);
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        width = w;
        height = h;
        layoutSaveButton();
    }

    private float dpadHalf() { return 58f * density; }
    private float dpadThick() { return 13f * density; }
    private float dpadGap() { return 20f * density; }

    private void dpadCenter(float[] out) {
        Control up = findControl("up");
        out[0] = (up != null ? up.x : 0.15f) * width;
        out[1] = (up != null ? up.y : 0.73f) * height;
    }

    private int dpadIndexAt(float px, float py) {
        float[] ctr = new float[2];
        dpadCenter(ctr);
        float dx = px - ctr[0], dy = py - ctr[1];
        final float half = dpadHalf();
        final float thick = dpadThick();
        final float gap = dpadGap();
        final float slop = 3f * density;
        // Generous touch targets around each separated arm; keep a small
        // center dead zone so the four directions stay distinct.
        String id = null;
        if (Math.abs(dx) <= thick + slop && dy <= -gap + slop && dy >= -half - slop) id = "up";
        else if (Math.abs(dx) <= thick + slop && dy >= gap - slop && dy <= half + slop) id = "down";
        else if (Math.abs(dy) <= thick + slop && dx <= -gap + slop && dx >= -half - slop) id = "left";
        else if (Math.abs(dy) <= thick + slop && dx >= gap - slop && dx <= half + slop) id = "right";
        if (id == null) return -1;
        for (int i = 0; i < controls.size(); ++i) if (controls.get(i).id.equals(id)) return i;
        return -1;
    }

    private float halfWidthPx(Control c) {
        return (c.shape == SHAPE_CIRCLE ? c.radiusDp : c.halfWDp) * density;
    }
    private float halfHeightPx(Control c) {
        return (c.shape == SHAPE_CIRCLE ? c.radiusDp : c.halfHDp) * density;
    }

    private RectF controlRect(Control c) {
        float cx = c.x * width, cy = c.y * height;
        return new RectF(cx - halfWidthPx(c), cy - halfHeightPx(c), cx + halfWidthPx(c), cy + halfHeightPx(c));
    }

    private boolean controlContains(Control c, float px, float py, float scale) {
        float cx = c.x * width, cy = c.y * height;
        if (c.shape == SHAPE_CIRCLE) {
            float r = c.radiusDp * density * scale;
            float dx = px - cx, dy = py - cy;
            return dx * dx + dy * dy <= r * r;
        }
        return Math.abs(px - cx) <= halfWidthPx(c) * scale &&
               Math.abs(py - cy) <= halfHeightPx(c) * scale;
    }

    private int hitControl(float px, float py) {
        int dp = dpadIndexAt(px, py);
        if (dp >= 0) return dp;
        int best = -1;
        float bestDist = Float.MAX_VALUE;
        for (int i = 0; i < controls.size(); ++i) {
            Control c = controls.get(i);
            if (isDpad(c)) continue;
            if (rightTouchLayout && c.id.equals("rs")) continue;
            float scale = c.type == TYPE_STICK ? 1.05f : (c.shape == SHAPE_CIRCLE ? 1.25f : 1.05f);
            if (!controlContains(c, px, py, scale)) continue;
            float dx = px - c.x * width, dy = py - c.y * height;
            float d2 = dx * dx + dy * dy;
            if (d2 < bestDist) { best = i; bestDist = d2; }
        }
        return best;
    }

    private void updateStick(Control c, float px, float py) {
        float cx = c.x * width, cy = c.y * height;
        float maxR = c.radiusDp * density * 0.85f;
        float dx = (px - cx) / maxR, dy = (py - cy) / maxR;
        float len = (float) Math.sqrt(dx * dx + dy * dy);
        if (len > 1f) { dx /= len; dy /= len; }
        c.sx = dx; c.sy = dy;
    }

    private void handlePointerDown(int pointerId, float px, float py) {
        if (menuRect.contains(px, py)) {
            menuPressed = true;
            invalidate();
            return;
        }
        if (!controlsVisible) return;
        if (editing) {
            layoutSaveButton();
            if (saveRect.contains(px, py)) {
                finishEditing();
                return;
            }
            int ci = hitControl(px, py);
            if (ci < 0) return;
            Control c = controls.get(ci);
            if (isDpad(c)) {
                for (int i = 0; i < controls.size(); ++i) if (isDpad(controls.get(i))) { c = controls.get(i); break; }
            }
            dragPointerId = pointerId;
            dragControl = controls.indexOf(c);
            dragOffsetX = px - c.x * width;
            dragOffsetY = py - c.y * height;
            invalidate();
            return;
        }
        if (tryLatchRun(px, py)) return;
        int ci = hitControl(px, py);
        if (ci < 0) {
            if (rightTouchLayout && rightDragPointerId < 0 && width > 0 && px >= width * 0.5f) {
                rightDragPointerId = pointerId;
                rightDragStartX = rightDragX = px;
                rightDragStartY = rightDragY = py;
                rightDragMaxR = Math.max(60f * density, Math.min(width, height) * 0.17f);
                Control rs = findControl("rs");
                if (rs != null) { rs.sx = 0f; rs.sy = 0f; }
                pushState();
                invalidate();
            }
            return;
        }
        Control c = controls.get(ci);
        pointerControl.put(pointerId, ci);
        if (c.type == TYPE_STICK) {
            c.pressed = true;
            updateStick(c, px, py);
            if (c.id.equals("ls")) updateRunAvailability();
        } else {
            boolean was = c.pressed;
            c.pressed = true;
            if (!was) vibrateControl(c);
        }
        pushState();
        invalidate();
    }

    private void handlePointerMove(int pointerId, float px, float py) {
        if (menuPressed) {
            if (!menuRect.contains(px, py)) { menuPressed = false; invalidate(); }
            return;
        }
        if (!controlsVisible) return;
        if (!editing && pointerId == rightDragPointerId) {
            rightDragX = px;
            rightDragY = py;
            Control rs = findControl("rs");
            if (rs != null) {
                float dx = (px - rightDragStartX) / Math.max(1f, rightDragMaxR);
                float dy = (py - rightDragStartY) / Math.max(1f, rightDragMaxR);
                float len = (float) Math.sqrt(dx * dx + dy * dy);
                if (len > 1f) { dx /= len; dy /= len; }
                rs.sx = dx; rs.sy = dy;
                pushState();
                invalidate();
            }
            return;
        }
        if (!editing && runAvailable && !runLatched) tryLatchRun(px, py);
        if (editing && pointerId == dragPointerId && dragControl >= 0) {
            Control c = controls.get(dragControl);
            float nx = (px - dragOffsetX) / Math.max(1, width);
            float ny = (py - dragOffsetY) / Math.max(1, height);
            float dx = nx - c.x, dy = ny - c.y;
            float dxMin = -Float.MAX_VALUE, dxMax = Float.MAX_VALUE;
            float dyMin = -Float.MAX_VALUE, dyMax = Float.MAX_VALUE;
            for (Control m : controls) {
                if (!sameDragGroup(c, m)) continue;
                float minX = Math.min(0.5f, halfWidthPx(m) / Math.max(1, width));
                float minY = Math.min(0.5f, halfHeightPx(m) / Math.max(1, height));
                dxMin = Math.max(dxMin, minX - m.x);
                dxMax = Math.min(dxMax, 1f - minX - m.x);
                dyMin = Math.max(dyMin, minY - m.y);
                dyMax = Math.min(dyMax, 1f - minY - m.y);
            }
            dx = (dxMin <= dxMax) ? Math.max(dxMin, Math.min(dxMax, dx)) : 0f;
            dy = (dyMin <= dyMax) ? Math.max(dyMin, Math.min(dyMax, dy)) : 0f;
            for (Control m : controls) if (sameDragGroup(c, m)) { m.x += dx; m.y += dy; }
            invalidate();
            return;
        }
        Integer idx = pointerControl.get(pointerId);
        if (idx == null) return;
        Control c = controls.get(idx);
        if (isDpad(c)) {
            int ni = dpadIndexAt(px, py);
            if (ni >= 0 && ni != idx) {
                Control nc = controls.get(ni);
                c.pressed = false;
                pointerControl.put(pointerId, ni);
                boolean was = nc.pressed;
                nc.pressed = true;
                if (!was) vibrateControl(nc);
                pushState();
                invalidate();
            }
            return;
        }
        if (c.type == TYPE_STICK) {
            updateStick(c, px, py);
            if (c.id.equals("ls")) updateRunAvailability();
            pushState();
            invalidate();
        } else {
            float scale = c.shape == SHAPE_CIRCLE ? 1.9f : 1.5f;
            boolean inside = controlContains(c, px, py, scale);
            if (inside != c.pressed) {
                c.pressed = inside;
                if (inside) vibrateControl(c);
                pushState();
                invalidate();
            }
        }
    }

    private void handlePointerUp(int pointerId, float px, float py, boolean cancel) {
        if (menuPressed) {
            if (!cancel && menuRect.contains(px, py)) {
                releaseInputs();
                activity.openRecompMenu();
            }
            menuPressed = false;
            invalidate();
            return;
        }
        if (!controlsVisible) return;
        if (editing && pointerId == dragPointerId) {
            dragPointerId = -1; dragControl = -1;
            saveLayout();
            invalidate();
            return;
        }
        if (!editing && pointerId == rightDragPointerId) {
            rightDragPointerId = -1;
            Control rs = findControl("rs");
            if (rs != null) { rs.sx = 0f; rs.sy = 0f; rs.pressed = false; }
            pushState();
            invalidate();
            return;
        }
        Integer idx = pointerControl.remove(pointerId);
        if (idx != null) {
            Control c = controls.get(idx);
            c.pressed = false; c.sx = 0f; c.sy = 0f;
            if (c.id.equals("ls")) updateRunAvailability();
            pushState();
            invalidate();
        }
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        if (width <= 0 || height <= 0) return;
        if (controlsVisible) {
            for (Control c : controls) {
                if (isDpad(c)) continue;
                if (rightTouchLayout && c.id.equals("rs")) continue;
                drawControl(canvas, c);
            }
            drawDpad(canvas);
            if (rightTouchLayout) drawRightDragFeedback(canvas);
            if (runAvailable) drawRunButton(canvas);
        }
        drawMenuBars(canvas);
        if (editing && controlsVisible) {
            drawSaveButton(canvas);
            String hint = "Arraste os botões para ajustar · toque no ícone ✓ OK para salvar";
            textPaint.setTextSize(11.5f * getResources().getDisplayMetrics().scaledDensity);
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
        final float cx = c.x * width, cy = c.y * height;
        final float radius = c.radiusDp * density;
        final boolean pressed = c.pressed || (c.id.equals("l2") && runLatched);
        if (c.type == TYPE_STICK) {
            fillPaint.setColor(0x33000000);
            canvas.drawCircle(cx, cy, radius, fillPaint);
            strokePaint.setColor(editing ? 0xFF4FC3F7 : 0x80FFFFFF);
            strokePaint.setStrokeWidth((editing ? 3f : 2f) * density);
            canvas.drawCircle(cx, cy, radius, strokePaint);
            final float maxR = radius * 0.62f;
            final float kx = cx + c.sx * maxR, ky = cy + c.sy * maxR;
            fillPaint.setColor(c.pressed ? 0xCCFFC107 : 0x99FFFFFF);
            canvas.drawCircle(kx, ky, radius * 0.38f, fillPaint);
            strokePaint.setColor(0xCCFFFFFF);
            strokePaint.setStrokeWidth(1.5f * density);
            canvas.drawCircle(kx, ky, radius * 0.38f, strokePaint);
            textPaint.setColor(c.pressed ? 0xFF000000 : 0xCC000000);
            textPaint.setTextSize(radius * 0.34f);
            Paint.FontMetrics fm = textPaint.getFontMetrics();
            canvas.drawText(c.label, kx, ky - (fm.ascent + fm.descent) * 0.5f, textPaint);
            return;
        }
        if (pressed) {
            fillPaint.setColor(0x99FFC107);
            strokePaint.setColor(pressedOutlineColor(c.id));
        } else {
            fillPaint.setColor(0x55000000);
            strokePaint.setColor(editing ? 0xFF4FC3F7 : 0x99FFFFFF);
        }
        strokePaint.setStrokeWidth((pressed || editing ? 3.0f : 2f) * density);
        final float hw = halfWidthPx(c), hh = halfHeightPx(c);
        if (c.shape == SHAPE_CIRCLE) {
            canvas.drawCircle(cx, cy, radius, fillPaint);
            canvas.drawCircle(cx, cy, radius, strokePaint);
        } else {
            final float corner = c.cornerDp * density;
            canvas.drawRoundRect(cx - hw, cy - hh, cx + hw, cy + hh, corner, corner, fillPaint);
            canvas.drawRoundRect(cx - hw, cy - hh, cx + hw, cy + hh, corner, corner, strokePaint);
        }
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
        textPaint.setColor(pressed ? 0xFF000000 : 0xEEFFFFFF);
        Paint.FontMetrics fm = textPaint.getFontMetrics();
        canvas.drawText(c.label, cx, cy - (fm.ascent + fm.descent) * 0.5f, textPaint);
    }

    private void drawRunButton(Canvas canvas) {
        final float cx = runCenterX(), cy = runCenterY();
        final float radius = runButton.radiusDp * density;
        if (runLatched) {
            fillPaint.setColor(0x99FFC107);
            strokePaint.setColor(0xFFFFFFFF);
        } else {
            fillPaint.setColor(0x88000000);
            strokePaint.setColor(0xCCFFFFFF);
        }
        strokePaint.setStrokeWidth((runLatched ? 2.8f : 2f) * density);
        canvas.drawCircle(cx, cy, radius, fillPaint);
        canvas.drawCircle(cx, cy, radius, strokePaint);
        textPaint.setColor(runLatched ? 0xFF000000 : 0xEEFFFFFF);
        textPaint.setTextSize(radius * 0.62f);
        textPaint.setTypeface(Typeface.create("sans-serif-black", Typeface.BOLD));
        Paint.FontMetrics fm = textPaint.getFontMetrics();
        canvas.drawText("RUN", cx, cy - (fm.ascent + fm.descent) * 0.5f, textPaint);
        textPaint.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
    }

    private void drawRightDragFeedback(Canvas canvas) {
        if (rightDragPointerId < 0) return;
        final float startR = Math.max(30f * density, Math.min(width, height) * 0.11f);
        fillPaint.setColor(0x18000000);
        canvas.drawCircle(rightDragStartX, rightDragStartY, startR, fillPaint);
        strokePaint.setColor(0x44FFFFFF);
        strokePaint.setStrokeWidth(1.5f * density);
        canvas.drawCircle(rightDragStartX, rightDragStartY, startR, strokePaint);
        Control rs = findControl("rs");
        float dx = rs != null ? rs.sx : 0f, dy = rs != null ? rs.sy : 0f;
        float kx = rightDragStartX + dx * rightDragMaxR * 0.72f;
        float ky = rightDragStartY + dy * rightDragMaxR * 0.72f;
        fillPaint.setColor(0x55FFFFFF);
        canvas.drawCircle(kx, ky, 15f * density, fillPaint);
        strokePaint.setColor(0xAAFFFFFF);
        strokePaint.setStrokeWidth(1.5f * density);
        canvas.drawCircle(kx, ky, 15f * density, strokePaint);
    }

    private void drawDpad(Canvas canvas) {
        float[] ctr = new float[2];
        dpadCenter(ctr);
        final float cx = ctr[0], cy = ctr[1];
        final float half = dpadHalf(), thick = dpadThick();
        final float gap = dpadGap();
        final float corner = 9f * density;
        Control[] arms = {findControl("up"), findControl("down"), findControl("left"), findControl("right")};
        for (Control arm : arms) {
            if (arm == null) continue;
            RectF r;
            if (arm.id.equals("up")) r = new RectF(cx - thick, cy - half, cx + thick, cy - gap);
            else if (arm.id.equals("down")) r = new RectF(cx - thick, cy + gap, cx + thick, cy + half);
            else if (arm.id.equals("left")) r = new RectF(cx - half, cy - thick, cx - gap, cy + thick);
            else r = new RectF(cx + gap, cy - thick, cx + half, cy + thick);
            fillPaint.setColor(arm.pressed ? 0x99FFC107 : 0x55000000);
            strokePaint.setColor(arm.pressed ? 0xFFFFFFFF : (editing ? 0xFF4FC3F7 : 0x99FFFFFF));
            strokePaint.setStrokeWidth((arm.pressed || editing ? 2.5f : 2f) * density);
            canvas.drawRoundRect(r, corner, corner, fillPaint);
            canvas.drawRoundRect(r, corner, corner, strokePaint);
        }
        // Four clearly separated directional arms; no center hub/bridge.
        String[] labels = {"▲", "▼", "◀", "▶"};
        final float labelDist = (gap + half) * 0.5f;
        for (int i = 0; i < 4; ++i) {
            Control arm = arms[i];
            if (arm == null) continue;
            float lx = cx, ly = cy;
            if (i == 0) ly = cy - labelDist;
            else if (i == 1) ly = cy + labelDist;
            else if (i == 2) lx = cx - labelDist;
            else lx = cx + labelDist;
            textPaint.setColor(arm.pressed ? 0xFF201006 : 0xB3FFFFFF);
            textPaint.setTextSize(10f * density);
            Paint.FontMetrics fm = textPaint.getFontMetrics();
            canvas.drawText(labels[i], lx, ly - (fm.ascent + fm.descent) * 0.5f, textPaint);
        }
    }

    private void drawSaveButton(Canvas canvas) {
        layoutSaveButton();
        final float cx = saveRect.centerX(), cy = saveRect.centerY();
        final float r = saveRect.width() * 0.5f;
        shadowPaint.setColor(0x77000000);
        canvas.drawCircle(cx, cy + 3f * density, r, shadowPaint);
        fillPaint.setColor(0xF2FFA94D);
        canvas.drawCircle(cx, cy, r, fillPaint);
        strokePaint.setColor(0xFFFFFFFF);
        strokePaint.setStrokeWidth(2.5f * density);
        canvas.drawCircle(cx, cy, r - 2f * density, strokePaint);
        checkPath.reset();
        checkPath.moveTo(cx - r * 0.42f, cy + r * 0.02f);
        checkPath.lineTo(cx - r * 0.10f, cy + r * 0.34f);
        checkPath.lineTo(cx + r * 0.46f, cy - r * 0.34f);
        strokePaint.setColor(0xFF201006);
        strokePaint.setStrokeWidth(5f * density);
        strokePaint.setStrokeCap(Paint.Cap.ROUND);
        strokePaint.setStrokeJoin(Paint.Join.ROUND);
        canvas.drawPath(checkPath, strokePaint);
        strokePaint.setStrokeCap(Paint.Cap.BUTT);
        strokePaint.setStrokeJoin(Paint.Join.MITER);
    }

    private void drawMenuBars(Canvas canvas) {
        final float size = 44f * density;
        final float margin = 8f * density;
        menuRect.set(width - margin - size, margin, width - margin, margin + size);
        fillPaint.setColor(menuPressed ? 0x66000000 : 0x33000000);
        canvas.drawRoundRect(menuRect, 12f * density, 12f * density, fillPaint);
        strokePaint.setColor(menuPressed ? 0xCCFFFFFF : 0x66FFFFFF);
        strokePaint.setStrokeWidth(1.2f * density);
        canvas.drawRoundRect(menuRect, 12f * density, 12f * density, strokePaint);
        final float barW = 20f * density, barH = 2.8f * density, barGap = 4.5f * density;
        final float total = barH * 3f + barGap * 2f;
        final float top = menuRect.centerY() - total * 0.5f;
        fillPaint.setColor(0xE6FFFFFF);
        for (int i = 0; i < 3; ++i) {
            final float y = top + i * (barH + barGap);
            canvas.drawRoundRect(menuRect.centerX() - barW * 0.5f, y,
                    menuRect.centerX() + barW * 0.5f, y + barH, barH * 0.5f, barH * 0.5f, fillPaint);
        }
    }

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        if (width <= 0 || height <= 0) return true;
        switch (event.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN: {
                int idx = event.getActionIndex();
                handlePointerDown(event.getPointerId(idx), event.getX(idx), event.getY(idx));
                return true;
            }
            case MotionEvent.ACTION_MOVE: {
                for (int i = 0; i < event.getPointerCount(); ++i)
                    handlePointerMove(event.getPointerId(i), event.getX(i), event.getY(i));
                return true;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP: {
                int idx = event.getActionIndex();
                handlePointerUp(event.getPointerId(idx), event.getX(idx), event.getY(idx), false);
                return true;
            }
            case MotionEvent.ACTION_CANCEL:
                releaseInputs();
                return true;
            default: return true;
        }
    }

    public void releaseInputs() {
        pointerControl.clear();
        menuPressed = false;
        dragPointerId = -1; dragControl = -1;
        rightDragPointerId = -1;
        runLatched = false;
        runAvailable = false;
        for (Control c : controls) { c.pressed = false; c.sx = 0f; c.sy = 0f; }
        pushState();
        invalidate();
    }

    private void pushState() {
        int buttons = 0, lx = 128, ly = 128, rx = 128, ry = 128;
        for (Control c : controls) {
            if (c.type == TYPE_BUTTON && c.pressed) buttons |= c.mask;
            else if (c.id.equals("ls")) { lx = clampAxis(128f + c.sx * 127f); ly = clampAxis(128f + c.sy * 127f); }
            else if (c.id.equals("rs")) { rx = clampAxis(128f + c.sx * 127f); ry = clampAxis(128f + c.sy * 127f); }
        }
        if (runLatched) buttons |= K_L2;
        if (buttons != lastButtons || lx != lastLx || ly != lastLy || rx != lastRx || ry != lastRy) {
            lastButtons = buttons; lastLx = lx; lastLy = ly; lastRx = rx; lastRy = ry;
            activity.setVirtualPadState(buttons, lx, ly, rx, ry);
        }
    }

    private static int clampAxis(float v) { return Math.max(0, Math.min(255, Math.round(v))); }
}
