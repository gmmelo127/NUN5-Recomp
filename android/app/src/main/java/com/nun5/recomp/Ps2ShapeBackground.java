package com.nun5.recomp;

import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;

/**
 * Original, subtle animated background inspired by classic PlayStation button
 * glyphs (triangle, circle, cross, square). Shapes drift and slowly rotate
 * behind the launcher UI; drawn with lightweight paths at a low frame rate.
 */
final class Ps2ShapeBackground {
    private static final class Shape {
        int kind;
        float bx, by;
        float driftX, driftY;
        float speed;
        float phase;
        float size;
        float rotSpeed;
        float rot0;
        int color;
        boolean filled;
        Shape(int kind, float bx, float by, float driftX, float driftY, float speed,
              float phase, float size, float rotSpeed, float rot0, int color, boolean filled) {
            this.kind = kind; this.bx = bx; this.by = by;
            this.driftX = driftX; this.driftY = driftY; this.speed = speed;
            this.phase = phase; this.size = size; this.rotSpeed = rotSpeed;
            this.rot0 = rot0; this.color = color; this.filled = filled;
        }
    }

    private final Shape[] shapes = {
            new Shape(0, 0.11f, 0.17f, 0.035f, 0.045f, 0.21f, 0.3f, 0.115f, 14f, 12f, 0x22FFA94D, false),
            new Shape(1, 0.88f, 0.12f, 0.030f, 0.050f, 0.17f, 1.7f, 0.090f, -10f, 0f, 0x2264B5F6, false),
            new Shape(2, 0.08f, 0.80f, 0.040f, 0.035f, 0.19f, 2.9f, 0.105f, 12f, 45f, 0x22EF5350, false),
            new Shape(3, 0.90f, 0.82f, 0.035f, 0.040f, 0.23f, 4.1f, 0.100f, -12f, 8f, 0x2266BB6A, false),
            new Shape(0, 0.47f, 0.07f, 0.045f, 0.030f, 0.16f, 5.2f, 0.070f, 10f, -18f, 0x14FFFFFF, true),
            new Shape(1, 0.24f, 0.54f, 0.050f, 0.045f, 0.20f, 0.9f, 0.060f, 8f, 0f, 0x16FFFFFF, true),
            new Shape(2, 0.73f, 0.45f, 0.040f, 0.050f, 0.18f, 3.6f, 0.075f, -9f, 30f, 0x18FFA94D, false),
            new Shape(3, 0.83f, 0.63f, 0.035f, 0.035f, 0.22f, 2.2f, 0.055f, 11f, 20f, 0x1464B5F6, true),
            new Shape(1, 0.14f, 0.48f, 0.030f, 0.045f, 0.15f, 4.8f, 0.048f, -8f, 0f, 0x12EF5350, true),
    };

    private final Paint strokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint fillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Path path = new Path();
    private final RectF rect = new RectF();

    void draw(Canvas canvas, int width, int height, float density, long timeMs) {
        if (width <= 0 || height <= 0) return;
        final float minDim = Math.min(width, height);
        final float t = timeMs / 1000f;
        strokePaint.setStyle(Paint.Style.STROKE);
        strokePaint.setStrokeCap(Paint.Cap.ROUND);
        strokePaint.setStrokeJoin(Paint.Join.ROUND);
        fillPaint.setStyle(Paint.Style.FILL);

        for (Shape s : shapes) {
            float cx = (s.bx + s.driftX * (float) Math.sin(t * s.speed + s.phase)) * width;
            float cy = (s.by + s.driftY * (float) Math.cos(t * s.speed * 0.83f + s.phase * 1.4f)) * height;
            float size = s.size * minDim;
            float rot = s.rot0 + t * s.rotSpeed;
            Paint p = s.filled ? fillPaint : strokePaint;
            p.setColor(s.color);
            strokePaint.setStrokeWidth(Math.max(density * 1.4f, size * 0.075f));
            canvas.save();
            canvas.translate(cx, cy);
            canvas.rotate(rot);
            drawShape(canvas, s.kind, size, p);
            canvas.restore();
        }
    }

    private void drawShape(Canvas c, int kind, float s, Paint p) {
        switch (kind) {
            case 0: // triangle
                if (p.getStyle() == Paint.Style.FILL) {
                    path.reset();
                    path.moveTo(0, -s * 0.95f);
                    path.lineTo(-s * 0.86f, s * 0.62f);
                    path.lineTo(s * 0.86f, s * 0.62f);
                    path.close();
                    c.drawPath(path, p);
                } else {
                    path.reset();
                    path.moveTo(0, -s * 0.95f);
                    path.lineTo(-s * 0.86f, s * 0.62f);
                    path.lineTo(s * 0.86f, s * 0.62f);
                    path.close();
                    c.drawPath(path, p);
                }
                break;
            case 1: // circle
                c.drawCircle(0, 0, s * 0.78f, p);
                break;
            case 2: // cross (diagonal, like the PlayStation cross button)
                path.reset();
                path.moveTo(-s * 0.68f, -s * 0.68f);
                path.lineTo(s * 0.68f, s * 0.68f);
                path.moveTo(s * 0.68f, -s * 0.68f);
                path.lineTo(-s * 0.68f, s * 0.68f);
                if (p.getStyle() == Paint.Style.FILL) {
                    Paint stroke = p;
                    int old = stroke.getColor();
                    stroke.setStyle(Paint.Style.STROKE);
                    stroke.setStrokeWidth(s * 0.34f);
                    stroke.setStrokeCap(Paint.Cap.ROUND);
                    c.drawPath(path, stroke);
                    stroke.setStyle(Paint.Style.FILL);
                    stroke.setColor(old);
                } else {
                    c.drawPath(path, p);
                }
                break;
            default: // square
                rect.set(-s * 0.70f, -s * 0.70f, s * 0.70f, s * 0.70f);
                c.drawRoundRect(rect, s * 0.18f, s * 0.18f, p);
                break;
        }
    }
}
