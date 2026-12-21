package com.nun5.recomp;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.view.Gravity;
import android.view.View;
import android.widget.RelativeLayout;

import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * Centered top performance HUD with two modes:
 *  0 = complete (multi-line), 1 = compact (single horizontal line), 2 = off.
 * FPS coloring: 60fps blue, 30fps green, drops orange/red.
 */
public class PerfOverlayView extends View {
    public static final int MODE_FULL = 0;
    public static final int MODE_COMPACT = 1;
    public static final int MODE_OFF = 2;

    private static final Pattern PFPS = Pattern.compile("FPS ([0-9.]+) / ([0-9.]+)");
    private static final Pattern PFRAME = Pattern.compile("Frame ([0-9.]+) ms");
    private static final Pattern PCPU = Pattern.compile("CPU ([0-9.]+)%");
    private static final Pattern PGPU = Pattern.compile("GPU ([0-9.]+)%");
    private static final Pattern PRAM = Pattern.compile("RAM jogo ([0-9.]+) MB");
    private static final Pattern PDISP = Pattern.compile("RAM disp ([0-9.]+)/([0-9.]+) MB");

    private final float density;
    private final Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint bgPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint borderPaint = new Paint(Paint.ANTI_ALIAS_FLAG);

    private int mode = MODE_FULL;
    private String rawText = "";
    private String extraText = "";
    private int targetFps = 30;
    private double fpsRender, fpsLogic, frameMs, cpu, gpu, ramGame, ramUsed, ramTotal;
    private boolean hasData = false;

    public PerfOverlayView(Context context) {
        super(context);
        density = getResources().getDisplayMetrics().density;
        textPaint.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        borderPaint.setStyle(Paint.Style.STROKE);
        setClickable(false);
        setFocusable(false);
        setVisibility(GONE);
    }

    public void setMode(int mode) {
        this.mode = mode;
        if (mode == MODE_OFF) setVisibility(GONE);
        invalidate();
    }

    public int getMode() { return mode; }

    public void setData(String text, String extra, int targetFps) {
        this.rawText = text != null ? text : "";
        this.extraText = extra != null ? extra : "";
        this.targetFps = targetFps;
        parse();
        if (mode == MODE_OFF || !hasData) {
            setVisibility(GONE);
        } else {
            setVisibility(VISIBLE);
            requestLayout();
            invalidate();
        }
    }

    private static double parse(Pattern p, String s, int group) {
        Matcher m = p.matcher(s);
        return m.find() ? Double.parseDouble(m.group(group)) : 0.0;
    }

    private void parse() {
        String s = rawText;
        Matcher f = PFPS.matcher(s);
        hasData = f.find();
        if (!hasData) return;
        fpsRender = Double.parseDouble(f.group(1));
        fpsLogic = Double.parseDouble(f.group(2));
        frameMs = parse(PFRAME, s, 1);
        cpu = parse(PCPU, s, 1);
        gpu = parse(PGPU, s, 1);
        ramGame = parse(PRAM, s, 1);
        Matcher d = PDISP.matcher(s);
        if (d.find()) {
            ramUsed = Double.parseDouble(d.group(1));
            ramTotal = Double.parseDouble(d.group(2));
        }
    }

    private int fpsColor() {
        if (targetFps >= 90) {
            if (fpsRender >= targetFps * 0.92) return 0xFF4FC3F7;
            if (fpsRender >= targetFps * 0.75) return 0xFFFFA726;
            return 0xFFEF5350;
        }
        if (targetFps >= 55) {
            if (fpsRender >= 55.0) return 0xFF4FC3F7;      // blue (60 fps)
            if (fpsRender >= 45.0) return 0xFFFFA726;      // orange drop
            return 0xFFEF5350;                             // red drop
        }
        if (fpsRender >= 29.5) return 0xFF66BB6A;          // green (30 fps)
        if (fpsRender >= 25.0) return 0xFFFFA726;          // orange
        return 0xFFEF5350;                                 // red
    }

    private String modeText() {
        if (mode == MODE_COMPACT) {
            return String.format(java.util.Locale.US,
                    "FPS %.1f  ·  %.1f ms  ·  RAM %.0f MB  ·  Disp %.1f/%.1f GB",
                    fpsRender, frameMs, ramGame, ramUsed / 1024.0, ramTotal / 1024.0);
        }
        return "";
    }

    @Override
    protected void onMeasure(int widthMeasureSpec, int heightMeasureSpec) {
        int w = MeasureSpec.getSize(widthMeasureSpec);
        if (mode == MODE_COMPACT) {
            float textSize = 12f * density;
            textPaint.setTextSize(textSize);
            String t = modeText();
            float maxW = Math.max(100f, w - 24f * density);
            float tw = textPaint.measureText(t);
            if (tw > maxW) textSize = Math.max(7f * density, textSize * maxW / tw);
            float h = 32f * density;
            setMeasuredDimension(w, (int) Math.ceil(h));
        } else {
            float h = (hasExtra() ? 96f : 82f) * density;
            setMeasuredDimension(w, (int) Math.ceil(h));
        }
    }

    private boolean hasExtra() {
        return extraText != null && !extraText.isEmpty();
    }

    private void drawCentered(Canvas c, String text, float centerX, float baseline, int color, float size) {
        textPaint.setColor(color);
        textPaint.setTextSize(size);
        textPaint.setTextAlign(Paint.Align.LEFT);
        float w = textPaint.measureText(text);
        c.drawText(text, centerX - w * 0.5f, baseline, textPaint);
    }

    @Override
    protected void onDraw(Canvas c) {
        super.onDraw(c);
        if (!hasData || mode == MODE_OFF) return;
        final float w = getWidth();
        final float cx = w * 0.5f;
        final float margin = 8f * density;
        final int fpsColor = fpsColor();

        if (mode == MODE_COMPACT) {
            float textSize = 12f * density;
            textPaint.setTextSize(textSize);
            String full = modeText();
            float maxW = Math.max(100f, w - 24f * density);
            float tw = textPaint.measureText(full);
            if (tw > maxW) {
                textSize = Math.max(7f * density, textSize * maxW / tw);
                textPaint.setTextSize(textSize);
                tw = textPaint.measureText(full);
            }
            float padX = 10f * density;
            float padY = 5f * density;
            float h = textSize + padY * 2f;
            RectF box = new RectF(Math.max(0, cx - tw * 0.5f - padX), margin,
                    Math.min(w, cx + tw * 0.5f + padX), margin + h);
            bgPaint.setColor(0xAA000000);
            c.drawRoundRect(box, 10f * density, 10f * density, bgPaint);
            borderPaint.setColor(0x33FFFFFF);
            borderPaint.setStrokeWidth(1f * density);
            c.drawRoundRect(box, 10f * density, 10f * density, borderPaint);
            // Draw "FPS X" colored then rest white, centered.
            String fpsPart = String.format(java.util.Locale.US, "FPS %.1f", fpsRender);
            String rest = full.substring(fpsPart.length());
            Paint.FontMetrics fm = textPaint.getFontMetrics();
            float baseline = box.centerY() - (fm.ascent + fm.descent) * 0.5f;
            float totalW = textPaint.measureText(fpsPart) + textPaint.measureText(rest);
            float x = cx - totalW * 0.5f;
            textPaint.setTextAlign(Paint.Align.LEFT);
            textPaint.setColor(fpsColor);
            c.drawText(fpsPart, x, baseline, textPaint);
            textPaint.setColor(0xF2FFFFFF);
            c.drawText(rest, x + textPaint.measureText(fpsPart), baseline, textPaint);
            return;
        }

        // Complete mode: compact centered panel near the top.
        final float textSize = 11.5f * density;
        final float lineH = 16f * density;
        final float padX = 12f * density, padY = 8f * density;
        String l1 = String.format(java.util.Locale.US, "FPS %.1f", fpsRender);
        String l1b = String.format(java.util.Locale.US, "  ·  lógica %.1f", fpsLogic);
        String l2 = String.format(java.util.Locale.US, "%.1f ms  ·  CPU %.0f%%  ·  GPU %.0f%%", frameMs, cpu, gpu);
        String l3 = String.format(java.util.Locale.US, "RAM jogo %.0f MB  ·  RAM disp %.1f/%.1f GB",
                ramGame, ramUsed / 1024.0, ramTotal / 1024.0);
        textPaint.setTextSize(textSize);
        float w1 = textPaint.measureText(l1) + textPaint.measureText(l1b);
        float w2 = textPaint.measureText(l2);
        float w3 = textPaint.measureText(l3);
        float width = Math.max(w1, Math.max(w2, w3));
        int lines = hasExtra() ? 4 : 3;
        float height = lineH * lines + padY * 2f;
        RectF box = new RectF(Math.max(margin, cx - width * 0.5f - padX), margin,
                Math.min(w - margin, cx + width * 0.5f + padX), margin + height);
        bgPaint.setColor(0xAA000000);
        c.drawRoundRect(box, 12f * density, 12f * density, bgPaint);
        borderPaint.setColor(0x33FFFFFF);
        borderPaint.setStrokeWidth(1f * density);
        c.drawRoundRect(box, 12f * density, 12f * density, borderPaint);
        float ty = margin + padY;
        Paint.FontMetrics fm = textPaint.getFontMetrics();
        float baseline = ty - fm.ascent;
        // FPS line with colored FPS value, rest white.
        textPaint.setTextSize(textSize);
        float total = textPaint.measureText(l1) + textPaint.measureText(l1b);
        float x = cx - total * 0.5f;
        textPaint.setTextAlign(Paint.Align.LEFT);
        textPaint.setColor(fpsColor);
        c.drawText(l1, x, baseline, textPaint);
        textPaint.setColor(0xF2FFFFFF);
        c.drawText(l1b, x + textPaint.measureText(l1), baseline, textPaint);
        ty += lineH;
        drawCentered(c, l2, cx, ty - fm.ascent, 0xE6FFFFFF, textSize);
        ty += lineH;
        drawCentered(c, l3, cx, ty - fm.ascent, 0xE6FFFFFF, textSize);
        if (hasExtra()) {
            ty += lineH;
            drawCentered(c, extraText.replace('\n', ' '), cx, ty - fm.ascent, 0xFFFFA726, textSize - density);
        }
    }
}
