package com.nun5.recomp;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.view.MotionEvent;
import android.view.View;

import java.util.Locale;

/** Responsive progress/error overlay shown while the ISO is prepared on device. */
public class RecompileProgressView extends View {
    private final float density;
    private final Paint bgPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint panelPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint borderPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint trackPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint fillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint buttonPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF panel = new RectF();
    private final RectF track = new RectF();
    private final RectF fill = new RectF();
    private final RectF closeRect = new RectF();

    private int percent = 0;
    private String phase = "Preparando...";
    private String detail = "";
    private boolean error = false;
    private String errorMessage = "";
    private Runnable onDismiss;
    private int width, height;

    public RecompileProgressView(Context context, Runnable onDismiss) {
        super(context);
        this.onDismiss = onDismiss;
        this.density = getResources().getDisplayMetrics().density;
        setClickable(true);
        setFocusable(true);
        setVisibility(GONE);
        borderPaint.setStyle(Paint.Style.STROKE);
        textPaint.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
    }

    private float dp(float v) { return v * density; }

    public void show() {
        error = false;
        errorMessage = "";
        percent = 0;
        phase = "Preparando...";
        detail = "";
        setVisibility(VISIBLE);
        bringToFront();
        layoutRects();
        requestLayout();
        invalidate();
    }

    public void hide() {
        setVisibility(GONE);
        invalidate();
    }

    public boolean isShowing() { return getVisibility() == VISIBLE; }
    public boolean isError() { return error; }

    public void setProgress(int percent, String phase, String detail) {
        if (error) return;
        this.percent = percent;
        if (phase != null) this.phase = phase;
        if (detail != null) this.detail = detail;
        invalidate();
    }

    public void setError(String message) {
        error = true;
        errorMessage = message == null ? "" : message;
        layoutRects();
        invalidate();
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        width = w;
        height = h;
        layoutRects();
    }

    private void layoutRects() {
        if (width <= 0 || height <= 0) return;
        float panelW = Math.min(width - dp(28), dp(460));
        float panelH = Math.min(dp(error ? 272 : 188), height - dp(24));
        float left = (width - panelW) * 0.5f;
        float top = (height - panelH) * 0.5f;
        panel.set(left, top, left + panelW, top + panelH);
        float pad = dp(22);
        track.set(panel.left + pad, panel.top + (error ? dp(104) : dp(106)),
                panel.right - pad, panel.top + (error ? dp(104) : dp(106)) + dp(10));
        closeRect.set(panel.right - dp(132), panel.bottom - dp(50),
                panel.right - dp(20), panel.bottom - dp(16));
    }

    private void drawCentered(Canvas c, String text, float cy, int color, float sizePx) {
        textPaint.setColor(color);
        textPaint.setTextSize(sizePx);
        textPaint.setTextAlign(Paint.Align.CENTER);
        Paint.FontMetrics fm = textPaint.getFontMetrics();
        c.drawText(text, panel.centerX(), cy - (fm.ascent + fm.descent) * 0.5f, textPaint);
        textPaint.setTextAlign(Paint.Align.LEFT);
    }

    private void drawWrapped(Canvas c, String text, float x, float y, float maxW, float lineH, int color, float sizePx) {
        textPaint.setColor(color);
        textPaint.setTextSize(sizePx);
        textPaint.setTextAlign(Paint.Align.LEFT);
        Paint.FontMetrics fm = textPaint.getFontMetrics();
        String[] words = text.split("\\s+");
        StringBuilder line = new StringBuilder();
        float baseline = y - fm.ascent;
        for (String w : words) {
            String candidate = line.length() == 0 ? w : line + " " + w;
            if (textPaint.measureText(candidate) > maxW && line.length() > 0) {
                c.drawText(line.toString(), x, baseline, textPaint);
                baseline += lineH;
                line.setLength(0);
                line.append(w);
            } else {
                line.setLength(0);
                line.append(candidate);
            }
        }
        if (line.length() > 0) c.drawText(line.toString(), x, baseline, textPaint);
    }

    @Override
    protected void onDraw(Canvas c) {
        super.onDraw(c);
        if (width <= 0 || height <= 0) return;
        if (panel.isEmpty()) layoutRects();
        bgPaint.setColor(0xB3000000);
        c.drawRect(0, 0, width, height, bgPaint);

        float radius = dp(22);
        panelPaint.setShader(new LinearGradient(0, panel.top, 0, panel.bottom,
                0xEE181C25, 0xEE090B10, Shader.TileMode.CLAMP));
        c.drawRoundRect(panel, radius, radius, panelPaint);
        panelPaint.setShader(null);
        borderPaint.setColor(0x4DFFFFFF);
        borderPaint.setStrokeWidth(dp(1.2f));
        c.drawRoundRect(panel, radius, radius, borderPaint);

        textPaint.setTypeface(Typeface.create("sans-serif-black", Typeface.BOLD));
        drawCentered(c, error ? "FALHA AO PREPARAR" : "RECOMPILANDO JOGO",
                panel.top + dp(34), 0xFFFFA94D, dp(15));

        if (error) {
            drawWrapped(c, errorMessage, panel.left + dp(22), panel.top + dp(58),
                    panel.width() - dp(44), dp(17), 0xF2FFFFFF, dp(11.5f));

            buttonPaint.setShader(new LinearGradient(closeRect.left, closeRect.top, closeRect.right, closeRect.bottom,
                    0xFFFFB45E, 0xFFD97A22, Shader.TileMode.CLAMP));
            c.drawRoundRect(closeRect, dp(14), dp(14), buttonPaint);
            buttonPaint.setShader(null);
            textPaint.setTypeface(Typeface.create("sans-serif-black", Typeface.BOLD));
            drawCentered(c, "FECHAR", closeRect.centerY(), 0xFF201006, dp(12.5f));
            return;
        }

        textPaint.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        drawCentered(c, phase == null ? "" : phase, panel.top + dp(74), 0xF2FFFFFF, dp(12.5f));

        float trackRadius = track.height() * 0.5f;
        trackPaint.setColor(0x33FFFFFF);
        c.drawRoundRect(track, trackRadius, trackRadius, trackPaint);
        int save = c.save();
        c.clipRect(track);
        if (percent < 0) {
            float bw = track.width() * 0.30f;
            float span = track.width() + bw;
            float t = (android.os.SystemClock.uptimeMillis() % 1400L) / 1400f;
            float x = track.left - bw + span * t;
            fill.set(x, track.top, x + bw, track.bottom);
            fillPaint.setShader(null);
            fillPaint.setColor(0xFFFFA94D);
            c.drawRoundRect(fill, trackRadius, trackRadius, fillPaint);
            postInvalidateDelayed(50);
        } else {
            float p = Math.max(0f, Math.min(100f, percent)) / 100f;
            fill.set(track.left, track.top, track.left + track.width() * p, track.bottom);
            fillPaint.setShader(new LinearGradient(track.left, 0, track.right, 0,
                    0xFFFFC078, 0xFFD97A22, Shader.TileMode.CLAMP));
            c.drawRoundRect(fill, trackRadius, trackRadius, fillPaint);
            fillPaint.setShader(null);
        }
        c.restoreToCount(save);

        textPaint.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        if (percent >= 0) {
            textPaint.setColor(0xFFFFC078);
            textPaint.setTextSize(dp(12));
            textPaint.setTextAlign(Paint.Align.RIGHT);
            c.drawText(String.format(Locale.US, "%d%%", percent), panel.right - dp(22),
                    panel.top + dp(84), textPaint);
            textPaint.setTextAlign(Paint.Align.LEFT);
        }
        if (detail != null && !detail.isEmpty()) {
            textPaint.setColor(0x99FFFFFF);
            textPaint.setTextSize(dp(9.8f));
            textPaint.setTextAlign(Paint.Align.CENTER);
            Paint.FontMetrics fm = textPaint.getFontMetrics();
            float baseline = panel.top + dp(134) - (fm.ascent + fm.descent) * 0.5f;
            c.drawText(detail, panel.centerX(), baseline, textPaint);
            textPaint.setTextAlign(Paint.Align.LEFT);
        }
        textPaint.setColor(0x66FFFFFF);
        textPaint.setTextSize(dp(8.8f));
        textPaint.setTextAlign(Paint.Align.CENTER);
        c.drawText("Mantenha o aplicativo aberto · a tela permanecerá ligada",
                panel.centerX(), panel.bottom - dp(15), textPaint);
        textPaint.setTextAlign(Paint.Align.LEFT);
    }

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        if (error && e.getActionMasked() == MotionEvent.ACTION_UP && closeRect.contains(e.getX(), e.getY())) {
            if (onDismiss != null) onDismiss.run();
        }
        return true;
    }
}
