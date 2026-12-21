package com.nun5.recomp;

import android.content.Context;
import android.content.res.AssetManager;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.PorterDuff;
import android.graphics.PorterDuffXfermode;
import android.graphics.RadialGradient;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.os.SystemClock;
import android.view.MotionEvent;
import android.view.View;

import java.io.InputStream;
import java.util.Random;

/**
 * Responsive launcher screen. When no on-device game preparation exists it
 * shows only the animated PS2-symbol background and an "ADICIONAR ISO" empty
 * state — no game cover or name. Once the ISO has been prepared in
 * Documents/NUN Recomp, the game card (cover, title, gear, JOGAR) is shown.
 */
public class GameListView extends View {
    interface Listener {
        void onPlayGame();
        void onOpenGameSettings();
        void onAddIso();
    }

    private static final String TITLE_LINE_1 = "Naruto Shippuden:";
    private static final String TITLE_LINE_2 = "Ultimate Ninja 5";

    private final Listener listener;
    private final float density;
    private final Paint bgPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint panelPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint borderPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint accentPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint gearPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint gearFillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint bitmapPaint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
    private final Paint reticlePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private Bitmap backgroundBitmap;
    private Bitmap[] cloudBitmaps = new Bitmap[0];
    private float[] cloudPos = new float[0];   // horizontal center as screen-width fraction
    private float[] cloudLane = new float[0];  // vertical center as screen-height fraction
    private float[] cloudScale = new float[0];
    private float[] cloudSpeed = new float[0];
    private Rect[] cloudSrc = new Rect[0];
    private long lastAnimMs = 0L;
    private float cloudPresence = 1f;      // 1 = visible, 0 = fully off-screen
    private boolean cloudTargetVisible = true;
    private Runnable pendingCloudAction = null;
    private float buttonScale = 1f;
    private long lastButtonAnimMs = 0L;
    private static final String[] CLOUD_ASSETS = {
            "fundo_app_nuvens1.png", "fundo_app_nuvens2.png", "fundo_app_nuvens3.png",
            "fundo_app_nuvens4.png", "fundo_app_nuvens5.png", "fundo_app_nuvens6.png",
    };

    private final RectF card = new RectF();
    private final RectF coverRect = new RectF();
    private final RectF gearRect = new RectF();
    private final RectF playRect = new RectF();
    private final RectF emptyPanel = new RectF();
    private final RectF addIsoRect = new RectF();
    private final RectF topGearRect = new RectF();
    private final Path coverClip = new Path();
    private final Rect srcRect = new Rect();
    private final Rect bgSrcRect = new Rect();
    private final RectF cloudDst = new RectF();
    private final RectF bgDst = new RectF();

    private Bitmap cover;
    private boolean ready = false;
    private boolean landscape;
    private float titleSizePx;
    private float titleLineH;
    private float titleLeft;
    private float titleTop;
    private float gearSize;
    private int downTarget = 0; // 1=gear, 2=play, 3=add ISO
    private int navFocus = -1;  // gamepad/controller focus: same ids as downTarget
    private final RectF focusRect = new RectF();
    private int width, height;
    private boolean animating;
    private long animStart;

    private boolean cloudTransitioning() {
        float target = cloudTargetVisible ? 1f : 0f;
        return Math.abs(cloudPresence - target) > 0.001f;
    }

    private final Runnable animTick = new Runnable() {
        @Override public void run() {
            if (!animating) return;
            boolean hiddenIdle = cloudPresence <= 0.001f && !cloudTargetVisible
                    && pendingCloudAction == null;
            if (hiddenIdle) return; // clouds off-screen: stop burning frames
            invalidate();
            postDelayed(this, cloudTransitioning() ? 16 : 50);
        }
    };

    /** Slides the clouds off-screen, then runs the action (JOGAR/config). */
    private void dismissCloudsThen(Runnable action) {
        pendingCloudAction = action;
        cloudTargetVisible = false;
        if (animating) {
            removeCallbacks(animTick);
            post(animTick);
        }
    }

    /** Brings the clouds back in (after returning from settings/game). */
    public void showCloudsAgain() {
        if (pendingCloudAction != null && !cloudTargetVisible) return;
        if (!cloudTargetVisible || cloudPresence < 0.999f) {
            pendingCloudAction = null;
            cloudTargetVisible = true;
            if (animating) {
                removeCallbacks(animTick);
                post(animTick);
            } else {
                startAnimation();
            }
        }
    }

    public GameListView(Context context, Listener listener) {
        super(context);
        this.listener = listener;
        this.density = getResources().getDisplayMetrics().density;
        setClickable(true);
        setFocusable(true);
        gearPaint.setStyle(Paint.Style.STROKE);
        gearPaint.setStrokeCap(Paint.Cap.ROUND);
        borderPaint.setStyle(Paint.Style.STROKE);
        textPaint.setTypeface(Typeface.create("sans-serif-black", Typeface.BOLD));
        loadBackgroundAssets();
    }

    private Bitmap decodeAsset(AssetManager am, String name, int sample, boolean keepAlpha) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            try (InputStream in = am.open(name)) {
                BitmapFactory.Options o = new BitmapFactory.Options();
                o.inSampleSize = attempt == 0 ? sample : 1;
                o.inPreferredConfig = keepAlpha ? Bitmap.Config.ARGB_8888 : Bitmap.Config.RGB_565;
                Bitmap b = BitmapFactory.decodeStream(in, null, o);
                if (b != null) return b;
            } catch (Throwable ignored) {}
        }
        return null;
    }

    private void loadBackgroundAssets() {
        try {
            AssetManager am = getResources().getAssets();
            backgroundBitmap = decodeAsset(am, "fundo_app.png", 2, false);
            Bitmap[] loaded = new Bitmap[CLOUD_ASSETS.length];
            int count = 0;
            for (int i = 0; i < CLOUD_ASSETS.length; ++i) {
                Bitmap b = decodeAsset(am, CLOUD_ASSETS[i], 2, true);
                if (b != null) loaded[count++] = b;
            }
            cloudBitmaps = new Bitmap[count];
            System.arraycopy(loaded, 0, cloudBitmaps, 0, count);
            cloudPos = new float[count];
            cloudLane = new float[count];
            cloudScale = new float[count];
            cloudSpeed = new float[count];
            cloudSrc = new Rect[count];
            Random rnd = new Random(SystemClock.uptimeMillis() ^ 0x5A17C10DL);
            for (int i = 0; i < count; ++i) {
                cloudSrc[i] = new Rect(0, 0, cloudBitmaps[i].getWidth(), cloudBitmaps[i].getHeight());
                // Uniform 3-column x evenly-spaced vertical rows: every cloud
                // starts fully on-screen, covering the whole width and height
                // (no random clustering near the center/top).
                int col = (i * 2) % 3; // 0, 2, 1, 0, 2, 1 -> columns 20%, 80%, 50%
                float fx = 0.20f + col * 0.30f + (rnd.nextFloat() - 0.5f) * 0.05f;
                cloudPos[i] = Math.max(0.12f, Math.min(0.88f, fx));
                float fy = count <= 1 ? 0.5f
                        : 0.15f + (float) i * (0.70f / (count - 1));
                fy += (rnd.nextFloat() - 0.5f) * 0.05f;
                cloudLane[i] = Math.max(0.10f, Math.min(0.90f, fy));
                cloudScale[i] = 0.24f + rnd.nextFloat() * 0.12f;
                // Same wind direction, only slightly different speeds, so the
                // uniform distribution stays spread over the whole screen.
                float speedDp = 6f + rnd.nextFloat() * 5f;
                cloudSpeed[i] = speedDp;
            }
        } catch (Throwable ignored) {
            cloudBitmaps = new Bitmap[0];
        }
    }

    private void drawBackgroundAndClouds(Canvas c, long now) {
        if (backgroundBitmap != null && !backgroundBitmap.isRecycled()) {
            float bw = backgroundBitmap.getWidth(), bh = backgroundBitmap.getHeight();
            if (bw > 0 && bh > 0) {
                float scale = Math.max(width / bw, height / bh);
                int cropW = Math.min((int) bw, Math.max(1, Math.round(width / scale)));
                int cropH = Math.min((int) bh, Math.max(1, Math.round(height / scale)));
                int cx = ((int) bw - cropW) / 2, cy = ((int) bh - cropH) / 2;
                bgSrcRect.set(cx, cy, cx + cropW, cy + cropH);
                bgDst.set(0, 0, width, height);
                bitmapPaint.setAlpha(255);
                c.drawBitmap(backgroundBitmap, bgSrcRect, bgDst, bitmapPaint);
            }
        } else {
            bgPaint.setShader(new LinearGradient(0, 0, 0, height, 0xFF2A1608, 0xFF130B05, Shader.TileMode.CLAMP));
            c.drawRect(0, 0, width, height, bgPaint);
            bgPaint.setShader(null);
        }
        // Subtle scrim for readability of the translucent cards over the orange pattern.
        bgPaint.setShader(new LinearGradient(0, 0, 0, height,
                0x1A000000, 0x55000000, Shader.TileMode.CLAMP));
        c.drawRect(0, 0, width, height, bgPaint);
        bgPaint.setShader(null);

        if (cloudBitmaps.length == 0) return;
        long nowMs = now > 0 ? now : SystemClock.uptimeMillis();
        if (lastAnimMs <= 0) lastAnimMs = nowMs;
        float dt = Math.min(0.12f, Math.max(0f, (nowMs - lastAnimMs) / 1000f));
        lastAnimMs = nowMs;

        final float targetPresence = cloudTargetVisible ? 1f : 0f;
        if (cloudPresence != targetPresence) {
            float rate = cloudTargetVisible ? (1f / 0.55f) : (1f / 0.35f);
            if (cloudPresence < targetPresence)
                cloudPresence = Math.min(targetPresence, cloudPresence + dt * rate);
            else
                cloudPresence = Math.max(targetPresence, cloudPresence - dt * rate);
            if (!cloudTargetVisible && cloudPresence <= 0.0001f) {
                cloudPresence = 0f;
                if (pendingCloudAction != null) {
                    Runnable action = pendingCloudAction;
                    pendingCloudAction = null;
                    post(action);
                }
            }
        }
        if (cloudPresence <= 0.001f) return;

        final float minDim = Math.min(width, height);
        final int alpha = Math.max(0, Math.min(225, Math.round(225f * cloudPresence)));
        final float exitOffset = (1f - cloudPresence) * (width + dp(40f));
        for (int i = 0; i < cloudBitmaps.length; ++i) {
            Bitmap b = cloudBitmaps[i];
            if (b == null || b.isRecycled()) continue;
            float cw = Math.max(dp(48f), minDim * cloudScale[i]);
            float ch = cw * b.getHeight() / Math.max(1f, b.getWidth());
            float halfFrac = cw / Math.max(2f, width * 2f);
            if (dt > 0f && width > 0) {
                cloudPos[i] += (cloudSpeed[i] * density * dt) / width;
                float wrapSpan = 1f + halfFrac * 2f;
                if (cloudPos[i] > 1f + halfFrac) cloudPos[i] -= wrapSpan;
                else if (cloudPos[i] < -halfFrac) cloudPos[i] += wrapSpan;
            }
            float x = cloudPos[i] * width - cw * 0.5f + exitOffset;
            float lane = Math.max(0f, Math.min(1f, cloudLane[i]));
            float y = lane * height - ch * 0.5f;
            y = Math.max(0f, Math.min(Math.max(0f, height - ch), y));
            cloudDst.set(x, y, x + cw, y + ch);
            // Explicit upright source rect: the PNGs already match the
            // orientation of the original fundo_app_nuvens sheet.
            Rect src = (cloudSrc.length > i && cloudSrc[i] != null)
                    ? cloudSrc[i] : new Rect(0, 0, b.getWidth(), b.getHeight());
            bitmapPaint.setAlpha(alpha);
            c.drawBitmap(b, src, cloudDst, bitmapPaint);
        }
        bitmapPaint.setAlpha(255);
    }

    private float dp(float v) { return v * density; }

    private void startAnimation() {
        if (animating) return;
        animating = true;
        animStart = SystemClock.uptimeMillis();
        removeCallbacks(animTick);
        lastAnimMs = SystemClock.uptimeMillis();
        postDelayed(animTick, 50);
    }

    private void stopAnimation() {
        animating = false;
        removeCallbacks(animTick);
    }

    @Override
    protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        startAnimation();
    }

    @Override
    protected void onDetachedFromWindow() {
        stopAnimation();
        super.onDetachedFromWindow();
    }

    @Override
    protected void onWindowVisibilityChanged(int visibility) {
        super.onWindowVisibilityChanged(visibility);
        if (visibility == VISIBLE) startAnimation();
        else stopAnimation();
    }

    public void setCover(Bitmap bitmap) {
        Bitmap faded = bitmap == null ? null : fadeCoverEdges(bitmap);
        if (this.cover != null && this.cover != faded) {
            try { this.cover.recycle(); } catch (Throwable ignored) {}
        }
        this.cover = faded;
        invalidate();
    }

    /** Soft transparency fade around the cover borders (blends into the card). */
    private Bitmap fadeCoverEdges(Bitmap src) {
        if (src == null) return null;
        try {
            int w = src.getWidth(), h = src.getHeight();
            if (w <= 0 || h <= 0) return src;
            Bitmap out = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
            Canvas c = new Canvas(out);
            c.drawBitmap(src, 0, 0, null);
            Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
            p.setXfermode(new PorterDuffXfermode(PorterDuff.Mode.DST_IN));
            float ex = Math.min(w * 0.20f, Math.max(dp(10f), w * 0.085f));
            float ey = Math.min(h * 0.20f, Math.max(dp(10f), h * 0.065f));
            float fx = ex / Math.max(1f, w);
            float fy = ey / Math.max(1f, h);
            p.setShader(new LinearGradient(0, 0, w, 0,
                    new int[]{0x00FFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0x00FFFFFF},
                    new float[]{0f, fx, 1f - fx, 1f}, Shader.TileMode.CLAMP));
            c.drawRect(0, 0, w, h, p);
            p.setShader(new LinearGradient(0, 0, 0, h,
                    new int[]{0x00FFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0x00FFFFFF},
                    new float[]{0f, fy, 1f - fy, 1f}, Shader.TileMode.CLAMP));
            c.drawRect(0, 0, w, h, p);
            p.setShader(null);
            p.setXfermode(null);
            return out;
        } catch (Throwable ignored) {
            return src;
        }
    }

    private float updateButtonAnimation() {
        long now = SystemClock.uptimeMillis();
        if (lastButtonAnimMs == 0L) lastButtonAnimMs = now;
        float dt = Math.min(0.05f, Math.max(0f, (now - lastButtonAnimMs) / 1000f));
        lastButtonAnimMs = now;
        float target = downTarget != 0 ? 0.93f : 1f;
        if (buttonScale != target) {
            float k = Math.min(1f, dt * 20f);
            buttonScale += (target - buttonScale) * k;
            if (Math.abs(buttonScale - target) < 0.002f) buttonScale = target;
            else postInvalidateOnAnimation();
        }
        return buttonScale;
    }

    private void drawScaledRoundRect(Canvas c, RectF rect, float radius, float scale, Paint paint) {
        if (scale == 1f) {
            c.drawRoundRect(rect, radius, radius, paint);
            return;
        }
        int save = c.save();
        c.scale(scale, scale, rect.centerX(), rect.centerY());
        c.drawRoundRect(rect, radius, radius, paint);
        c.restoreToCount(save);
    }

    public void setGameReady(boolean ready) {
        if (this.ready == ready) return;
        this.ready = ready;
        layoutRects();
        invalidate();
    }

    public boolean isGameReady() { return ready; }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        width = w;
        height = h;
        layoutRects();
    }

    private float fitTitleSize(float availW, float preferredPx) {
        float size = Math.max(dp(12), preferredPx);
        textPaint.setTextSize(size);
        textPaint.setTypeface(Typeface.create("sans-serif-black", Typeface.BOLD));
        float widest = Math.max(textPaint.measureText(TITLE_LINE_1), textPaint.measureText(TITLE_LINE_2));
        if (widest > availW && widest > 0f) size *= availW / widest;
        return Math.max(dp(11), size);
    }

    private float titleWidthPx() {
        textPaint.setTypeface(Typeface.create("sans-serif-black", Typeface.BOLD));
        textPaint.setTextSize(titleSizePx);
        return Math.max(textPaint.measureText(TITLE_LINE_1), textPaint.measureText(TITLE_LINE_2));
    }

    private void layoutEmpty() {
        final float margin = dp(14);
        float panelW = Math.min(width - margin * 2f, dp(430));
        float panelH = Math.min(dp(248), Math.max(dp(150), height - margin * 2f));
        float left = (width - panelW) * 0.5f;
        float top = (height - panelH) * 0.5f;
        emptyPanel.set(left, top, left + panelW, top + panelH);
        float buttonW = Math.min(panelW - dp(44), dp(240));
        float buttonH = Math.min(dp(50), panelH * 0.24f);
        float buttonLeft = emptyPanel.centerX() - buttonW * 0.5f;
        addIsoRect.set(buttonLeft, emptyPanel.bottom - dp(20) - buttonH,
                buttonLeft + buttonW, emptyPanel.bottom - dp(20));
        float gear = dp(42);
        topGearRect.set(width - margin - gear, margin, width - margin, margin + gear);
    }

    private void layoutRects() {
        if (width <= 0 || height <= 0) return;
        landscape = width > height * 1.12f;
        textPaint.setTypeface(Typeface.create("sans-serif-black", Typeface.BOLD));

        if (!ready) {
            layoutEmpty();
            card.setEmpty();
            coverRect.setEmpty();
            gearRect.setEmpty();
            playRect.setEmpty();
            return;
        }
        addIsoRect.setEmpty();
        topGearRect.setEmpty();

        if (!landscape) {
            // Portrait: medium thumbnail on top, title + gear, play button below.
            final float screenMargin = dp(14);
            final float cardPad = dp(18);
            float maxCardW = Math.min(width - screenMargin * 2f, dp(360));
            float innerW = Math.max(dp(120), maxCardW - cardPad * 2f);

            float thumbW = Math.max(dp(102), Math.min(dp(150), innerW * 0.46f));
            gearSize = Math.max(dp(32), Math.min(dp(44), innerW * 0.13f));
            float prefTitle = Math.max(dp(15), Math.min(dp(22), innerW * 0.075f));
            titleSizePx = fitTitleSize(Math.max(dp(60), innerW - gearSize - dp(10)), prefTitle);
            titleLineH = titleSizePx * 1.20f;
            float titleBlockH = titleLineH * 2f;

            float playH = Math.max(dp(42), Math.min(dp(52), height * 0.07f));
            float thumbGap = dp(12);
            float playGap = dp(14);
            float overhead = cardPad * 2f + thumbGap + titleBlockH + playGap + playH;
            float maxThumbH = height - screenMargin * 2f - overhead;
            float thumbH = thumbW * 1.5f;
            if (maxThumbH > 0f && thumbH > maxThumbH) {
                thumbH = maxThumbH;
                thumbW = thumbH / 1.5f;
                if (thumbW < dp(84)) {
                    thumbW = dp(84);
                    thumbH = thumbW * 1.5f;
                }
            }
            float cardW = innerW + cardPad * 2f;
            float cardH = thumbH + overhead;
            float left = (width - cardW) * 0.5f;
            float top = Math.max(dp(6), (height - cardH) * 0.5f);
            card.set(left, top, left + cardW, top + cardH);

            float coverLeft = card.left + (cardW - thumbW) * 0.5f;
            coverRect.set(coverLeft, card.top + cardPad,
                    coverLeft + thumbW, card.top + cardPad + thumbH);

            float innerRight = card.right - cardPad;
            // Game title on the LEFT, settings gear centered on the RIGHT edge.
            titleLeft = card.left + cardPad;
            titleTop = coverRect.bottom + thumbGap;
            titleSizePx = fitTitleSize(Math.max(dp(60), innerRight - gearSize - dp(12) - titleLeft), prefTitle);
            titleLineH = titleSizePx * 1.20f;
            titleBlockH = titleLineH * 2f;
            float gearLeft = innerRight - gearSize;
            float gearCenterY = titleTop + titleBlockH * 0.5f;
            gearRect.set(gearLeft, gearCenterY - gearSize * 0.5f,
                    gearLeft + gearSize, gearCenterY + gearSize * 0.5f);
            playRect.set(card.left + cardPad, titleTop + titleBlockH + playGap,
                    innerRight, titleTop + titleBlockH + playGap + playH);
        } else {
            // Landscape: medium thumbnail on the left, title + gear and play button on the right.
            final float screenMargin = dp(14);
            final float cardPad = dp(16);
            final float gap = dp(24);
            float maxCardW = Math.min(width - screenMargin * 2f, dp(560));
            float maxCardH = Math.min(height - screenMargin * 2f, dp(252));
            float thumbH = Math.min(Math.max(dp(120), maxCardH - cardPad * 2f), dp(204));
            float thumbW = thumbH / 1.5f;
            float infoW = Math.min(maxCardW - cardPad * 2f - gap - thumbW, dp(330));
            float minInfoW = dp(180);
            if (infoW < minInfoW) {
                infoW = minInfoW;
                thumbW = Math.max(dp(84), maxCardW - cardPad * 2f - gap - infoW);
                thumbH = thumbW * 1.5f;
            }
            float cardH = Math.max(thumbH + cardPad * 2f, Math.min(maxCardH, dp(232)));
            if (cardH > height - screenMargin * 2f) cardH = height - screenMargin * 2f;
            if (thumbH > cardH - cardPad * 2f) {
                thumbH = Math.max(dp(84), cardH - cardPad * 2f);
                thumbW = thumbH / 1.5f;
            }
            float cardW = cardPad * 2f + thumbW + gap + infoW;
            if (cardW > maxCardW) {
                cardW = maxCardW;
                infoW = Math.max(dp(140), cardW - cardPad * 2f - gap - thumbW);
            }
            float left = (width - cardW) * 0.5f;
            float top = (height - cardH) * 0.5f;
            card.set(left, top, left + cardW, top + cardH);

            coverRect.set(card.left + cardPad, card.top + cardPad,
                    card.left + cardPad + thumbW, card.top + cardPad + thumbH);
            float infoLeft = coverRect.right + gap;
            float infoRight = card.right - cardPad;
            float actualInfoW = infoRight - infoLeft;
            float infoTop = card.top + cardPad;
            float infoH = cardH - cardPad * 2f;

            gearSize = Math.max(dp(32), Math.min(dp(42), cardH * 0.17f));
            float prefTitle = Math.max(dp(15), Math.min(dp(22), cardH * 0.09f));
            // Game title on the LEFT, settings gear centered on the RIGHT edge.
            titleLeft = infoLeft;
            titleSizePx = fitTitleSize(Math.max(dp(60), actualInfoW - gearSize - dp(14)), prefTitle);
            titleLineH = titleSizePx * 1.20f;
            float titleBlockH = titleLineH * 2f;
            float playH = Math.max(dp(40), Math.min(dp(50), cardH * 0.20f));
            float stackH = titleBlockH + dp(12) + playH;
            float stackTop = infoTop + Math.max(0, (infoH - stackH) * 0.5f);

            titleTop = stackTop;
            float gearLeft = infoRight - gearSize;
            float gearCenterY = stackTop + stackH * 0.5f;
            gearRect.set(gearLeft, gearCenterY - gearSize * 0.5f,
                    gearLeft + gearSize, gearCenterY + gearSize * 0.5f);
            float playW = Math.min(actualInfoW, dp(210));
            playRect.set(infoLeft, titleTop + titleBlockH + dp(12),
                    infoLeft + playW, titleTop + titleBlockH + dp(12) + playH);
        }
        float coverCorner = Math.min(dp(16), Math.min(coverRect.width(), coverRect.height()) * 0.06f);
        coverClip.reset();
        coverClip.addRoundRect(coverRect, coverCorner, coverCorner, Path.Direction.CW);
    }

    private void drawPlayReticle(Canvas c, RectF rect, float radius) {
        int save = c.save();
        Path clip = new Path();
        clip.addRoundRect(rect, radius, radius, Path.Direction.CW);
        c.clipPath(clip);
        final float step = dp(11f);
        reticlePaint.setStyle(Paint.Style.STROKE);
        reticlePaint.setStrokeWidth(dp(0.75f));
        reticlePaint.setColor(0x26FFFFFF);
        for (float x = rect.left + step * 0.5f; x < rect.right; x += step)
            c.drawLine(x, rect.top, x, rect.bottom, reticlePaint);
        for (float y = rect.top + step * 0.5f; y < rect.bottom; y += step)
            c.drawLine(rect.left, y, rect.right, y, reticlePaint);
        // Reticle rings + crosshair centered behind the JOGAR label.
        final float cx = rect.centerX(), cy = rect.centerY();
        final float base = Math.min(rect.width(), rect.height());
        reticlePaint.setStrokeWidth(dp(1.0f));
        reticlePaint.setColor(0x38FFFFFF);
        for (float mul : new float[]{0.22f, 0.44f, 0.72f})
            c.drawCircle(cx, cy, base * mul, reticlePaint);
        reticlePaint.setColor(0x5CFFFFFF);
        final float arm = Math.max(rect.width() * 0.34f, base * 0.60f);
        final float gapPx = base * 0.53f;
        c.drawLine(cx - arm, cy, cx - gapPx, cy, reticlePaint);
        c.drawLine(cx + gapPx, cy, cx + arm, cy, reticlePaint);
        c.drawLine(cx, cy - base * 0.46f, cx, cy - base * 0.28f, reticlePaint);
        c.drawLine(cx, cy + base * 0.28f, cx, cy + base * 0.46f, reticlePaint);
        reticlePaint.setStyle(Paint.Style.FILL);
        reticlePaint.setColor(0x70FFFFFF);
        c.drawCircle(cx, cy, dp(1.7f), reticlePaint);
        c.restoreToCount(save);
    }

    /** Controller navigation: D-pad moves focus, A confirms, Start opens settings. */
    public boolean handleGamepadAction(int action) {
        if (!ready) {
            if (action == GamepadUiInput.ACTION_MENU) {
                navFocus = -1;
                invalidate();
                dismissCloudsThen(() -> listener.onOpenGameSettings());
                return true;
            }
            if (action == GamepadUiInput.ACTION_CONFIRM) {
                int target = navFocus <= 0 ? 3 : navFocus;
                if (target == 1) dismissCloudsThen(() -> listener.onOpenGameSettings());
                else dismissCloudsThen(() -> listener.onAddIso());
                return true;
            }
            if (action == GamepadUiInput.ACTION_BACK) {
                boolean hadFocus = navFocus != -1;
                navFocus = -1;
                invalidate();
                return hadFocus;
            }
            if (action == GamepadUiInput.ACTION_LEFT || action == GamepadUiInput.ACTION_RIGHT
                    || action == GamepadUiInput.ACTION_UP || action == GamepadUiInput.ACTION_DOWN) {
                navFocus = navFocus <= 0 ? 3 : (navFocus == 3 ? 1 : 3);
                invalidate();
                return true;
            }
            return false;
        }
        if (action == GamepadUiInput.ACTION_MENU) {
            navFocus = -1;
            invalidate();
            dismissCloudsThen(() -> listener.onOpenGameSettings());
            return true;
        }
        if (action == GamepadUiInput.ACTION_CONFIRM) {
            int target = navFocus <= 0 ? 2 : navFocus;
            if (target == 2) dismissCloudsThen(() -> listener.onPlayGame());
            else dismissCloudsThen(() -> listener.onOpenGameSettings());
            return true;
        }
        if (action == GamepadUiInput.ACTION_BACK) {
            boolean hadFocus = navFocus != -1;
            navFocus = -1;
            invalidate();
            return hadFocus;
        }
        if (action == GamepadUiInput.ACTION_LEFT || action == GamepadUiInput.ACTION_RIGHT
                || action == GamepadUiInput.ACTION_UP || action == GamepadUiInput.ACTION_DOWN) {
            navFocus = navFocus <= 0 ? 2 : (navFocus == 2 ? 1 : 2);
            invalidate();
            return true;
        }
        return false;
    }

    public void clearGamepadFocus() {
        if (navFocus != -1) {
            navFocus = -1;
            invalidate();
        }
    }

    private void drawGamepadFocus(Canvas c) {
        if (navFocus < 0) return;
        RectF target = null;
        float baseRadius = dp(16f);
        if (ready) {
            if (navFocus == 2) { target = playRect; baseRadius = Math.min(dp(16), playRect.height() * 0.30f); }
            else if (navFocus == 1) { target = gearRect; baseRadius = gearSize * 0.28f; }
        } else {
            if (navFocus == 3) { target = addIsoRect; baseRadius = Math.min(dp(16), addIsoRect.height() * 0.30f); }
            else if (navFocus == 1) { target = topGearRect; baseRadius = topGearRect.width() * 0.28f; }
        }
        if (target == null || target.isEmpty()) return;
        float grow = dp(4f);
        focusRect.set(target.left - grow, target.top - grow, target.right + grow, target.bottom + grow);
        borderPaint.setStyle(Paint.Style.STROKE);
        borderPaint.setStrokeWidth(dp(5.5f));
        borderPaint.setColor(0x66FFA94D);
        c.drawRoundRect(focusRect, baseRadius + grow, baseRadius + grow, borderPaint);
        borderPaint.setStrokeWidth(dp(2.2f));
        borderPaint.setColor(0xF2FFFFFF);
        c.drawRoundRect(focusRect, baseRadius + grow, baseRadius + grow, borderPaint);
    }

    private void drawGear(Canvas c, float cx, float cy, float radius, int color) {
        final float root = radius * 0.66f;
        final float tip = radius;
        final double step = Math.PI * 2.0 / 8.0;
        Path gear = new Path();
        boolean first = true;
        for (int i = 0; i < 8; ++i) {
            double a = i * step;
            double[] angles = {a - step * 0.50, a - step * 0.23, a - step * 0.15,
                    a + step * 0.15, a + step * 0.23};
            float[] radii = {root, root, tip, tip, root};
            for (int j = 0; j < angles.length; ++j) {
                float x = cx + (float) Math.cos(angles[j]) * radii[j];
                float y = cy + (float) Math.sin(angles[j]) * radii[j];
                if (first) { gear.moveTo(x, y); first = false; }
                else gear.lineTo(x, y);
            }
        }
        gear.close();
        gear.setFillType(Path.FillType.EVEN_ODD);
        gear.addCircle(cx, cy, radius * 0.27f, Path.Direction.CCW);
        gearFillPaint.setStyle(Paint.Style.FILL);
        gearFillPaint.setColor(color);
        c.drawPath(gear, gearFillPaint);
    }

    private void drawCoverPlaceholder(Canvas c) {
        float radius = Math.min(dp(16), Math.min(coverRect.width(), coverRect.height()) * 0.06f);
        panelPaint.setShader(new LinearGradient(coverRect.left, coverRect.top, coverRect.right, coverRect.bottom,
                0xFF1B2333, 0xFF0C1018, Shader.TileMode.CLAMP));
        c.drawRoundRect(coverRect, radius, radius, panelPaint);
        panelPaint.setShader(null);

        float cx = coverRect.centerX(), cy = coverRect.centerY();
        float frameW = Math.min(coverRect.width() * 0.44f, dp(120));
        float frameH = frameW * 0.72f;
        RectF frame = new RectF(cx - frameW * 0.5f, cy - frameH * 0.5f,
                cx + frameW * 0.5f, cy + frameH * 0.5f);
        borderPaint.setColor(0x55FFFFFF);
        borderPaint.setStrokeWidth(dp(1.6f));
        c.drawRoundRect(frame, dp(8), dp(8), borderPaint);
        Paint glyph = new Paint(Paint.ANTI_ALIAS_FLAG);
        glyph.setStyle(Paint.Style.FILL);
        glyph.setColor(0x55FFFFFF);
        c.drawCircle(frame.left + frame.width() * 0.28f, frame.top + frame.height() * 0.32f, frameW * 0.075f, glyph);
        Path mountain = new Path();
        mountain.moveTo(frame.left + frame.width() * 0.12f, frame.bottom - frame.height() * 0.16f);
        mountain.lineTo(frame.left + frame.width() * 0.42f, frame.top + frame.height() * 0.46f);
        mountain.lineTo(frame.left + frame.width() * 0.60f, frame.bottom - frame.height() * 0.30f);
        mountain.lineTo(frame.left + frame.width() * 0.76f, frame.top + frame.height() * 0.52f);
        mountain.lineTo(frame.right - frame.width() * 0.10f, frame.bottom - frame.height() * 0.16f);
        mountain.close();
        c.drawPath(mountain, glyph);
    }

    private void drawCover(Canvas c) {
        if (cover == null || cover.isRecycled()) {
            drawCoverPlaceholder(c);
            return;
        }
        int bw = cover.getWidth(), bh = cover.getHeight();
        float viewAspect = coverRect.width() / Math.max(1f, coverRect.height());
        float bmpAspect = bw / (float) Math.max(1, bh);
        if (bmpAspect > viewAspect) {
            int cropW = Math.round(bh * viewAspect);
            int x = (bw - cropW) / 2;
            srcRect.set(x, 0, x + cropW, bh);
        } else {
            int cropH = Math.round(bw / viewAspect);
            int y = (bh - cropH) / 2;
            srcRect.set(0, y, bw, y + cropH);
        }
        int save = c.save();
        c.clipPath(coverClip);
        c.drawBitmap(cover, srcRect, coverRect, bitmapPaint);
        c.restoreToCount(save);
        float radius = Math.min(dp(16), Math.min(coverRect.width(), coverRect.height()) * 0.06f);
        borderPaint.setColor(0x33FFFFFF);
        borderPaint.setStrokeWidth(dp(1));
        c.drawRoundRect(coverRect, radius, radius, borderPaint);
    }

    private void drawEmptyState(Canvas c) {
        float cardRadius = dp(24);
        bgPaint.setShader(null);
        bgPaint.setColor(0x55000000);
        c.drawRoundRect(new RectF(emptyPanel.left + dp(3), emptyPanel.top + dp(5),
                emptyPanel.right + dp(3), emptyPanel.bottom + dp(5)), cardRadius, cardRadius, bgPaint);
        panelPaint.setShader(new LinearGradient(0, emptyPanel.top, 0, emptyPanel.bottom,
                0xE6181C25, 0xE60D1017, Shader.TileMode.CLAMP));
        c.drawRoundRect(emptyPanel, cardRadius, cardRadius, panelPaint);
        panelPaint.setShader(null);
        borderPaint.setColor(0x3DFFFFFF);
        borderPaint.setStrokeWidth(dp(1.2f));
        c.drawRoundRect(emptyPanel, cardRadius, cardRadius, borderPaint);

        // Plus icon in a soft circle.
        float iconCy = emptyPanel.top + dp(46);
        float iconR = Math.min(dp(24), emptyPanel.height() * 0.10f);
        borderPaint.setColor(0x66FFA94D);
        borderPaint.setStrokeWidth(dp(1.8f));
        c.drawCircle(emptyPanel.centerX(), iconCy, iconR, borderPaint);
        strokePlus(c, emptyPanel.centerX(), iconCy, iconR * 0.46f, dp(2.2f), 0xFFFFC078);

        textPaint.setTextAlign(Paint.Align.CENTER);
        textPaint.setTypeface(Typeface.create("sans-serif-black", Typeface.BOLD));
        textPaint.setColor(0xF5FFFFFF);
        float headingSize = dp(15.5f);
        String heading = "Nenhum jogo preparado";
        float avail = emptyPanel.width() - dp(32);
        textPaint.setTextSize(headingSize);
        float hw = textPaint.measureText(heading);
        if (hw > avail && avail > 0) headingSize *= avail / hw;
        textPaint.setTextSize(headingSize);
        Paint.FontMetrics hfm = textPaint.getFontMetrics();
        float headingY = emptyPanel.top + emptyPanel.height() * 0.44f;
        c.drawText(heading, emptyPanel.centerX(), headingY - (hfm.ascent + hfm.descent) * 0.5f, textPaint);

        textPaint.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        textPaint.setColor(0xA6FFFFFF);
        float subSize = dp(10.8f);
        String sub1 = "Selecione a imagem ISO do jogo";
        String sub2 = "para preparar neste aparelho.";
        textPaint.setTextSize(subSize);
        float subW = Math.max(textPaint.measureText(sub1), textPaint.measureText(sub2)) + dp(12);
        if (subW > avail && avail > 0) subSize = Math.max(dp(8.5f), subSize * avail / subW);
        textPaint.setTextSize(subSize);
        float subY = emptyPanel.top + emptyPanel.height() * 0.57f;
        c.drawText(sub1, emptyPanel.centerX(), subY, textPaint);
        c.drawText(sub2, emptyPanel.centerX(), subY + dp(16), textPaint);

        // Add ISO button.
        accentPaint.setShader(new LinearGradient(addIsoRect.left, addIsoRect.top, addIsoRect.right, addIsoRect.bottom,
                0xFFFFB45E, 0xFFD97A22, Shader.TileMode.CLAMP));
        float playRadius = Math.min(dp(16), addIsoRect.height() * 0.30f);
        drawScaledRoundRect(c, addIsoRect, playRadius, buttonScale, accentPaint);
        accentPaint.setShader(null);
        if (downTarget == 3) {
            bgPaint.setColor(0x22000000);
            c.drawRoundRect(addIsoRect, playRadius, playRadius, bgPaint);
        }
        textPaint.setTypeface(Typeface.create("sans-serif-black", Typeface.BOLD));
        textPaint.setColor(0xFF201006);
        float btnTextSize = Math.max(dp(12.5f), addIsoRect.height() * 0.28f);
        String btnText = "ADICIONAR ISO";
        textPaint.setTextSize(btnTextSize);
        float btw = textPaint.measureText(btnText);
        float maxBtnText = addIsoRect.width() - dp(20);
        if (btw > maxBtnText && maxBtnText > 0) btnTextSize *= maxBtnText / btw;
        textPaint.setTextSize(btnTextSize);
        Paint.FontMetrics bfm = textPaint.getFontMetrics();
        c.drawText(btnText, addIsoRect.centerX(), addIsoRect.centerY() - (bfm.ascent + bfm.descent) * 0.5f, textPaint);
        textPaint.setTextAlign(Paint.Align.LEFT);

        // Top-right settings gear (only in empty state; in the game card it sits next to the title).
        bgPaint.setColor(0x22FFFFFF);
        drawScaledRoundRect(c, topGearRect, topGearRect.width() * 0.28f, buttonScale, bgPaint);
        borderPaint.setColor(0x55FFA94D);
        borderPaint.setStrokeWidth(dp(1.2f));
        int gsave = c.save();
        c.scale(buttonScale, buttonScale, topGearRect.centerX(), topGearRect.centerY());
        c.drawRoundRect(topGearRect, topGearRect.width() * 0.28f, topGearRect.width() * 0.28f, borderPaint);
        drawGear(c, topGearRect.centerX(), topGearRect.centerY(), dp(11), 0xFFFFC078);
        c.restoreToCount(gsave);
        if (downTarget == 1) {
            bgPaint.setColor(0x22000000);
            c.drawRoundRect(topGearRect, topGearRect.width() * 0.28f, topGearRect.width() * 0.28f, bgPaint);
        }
    }

    private void strokePlus(Canvas c, float cx, float cy, float arm, float stroke, int color) {
        Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        p.setStyle(Paint.Style.STROKE);
        p.setStrokeCap(Paint.Cap.ROUND);
        p.setStrokeWidth(stroke);
        p.setColor(color);
        c.drawLine(cx - arm, cy, cx + arm, cy, p);
        c.drawLine(cx, cy - arm, cx, cy + arm, p);
    }

    @Override
    protected void onDraw(Canvas c) {
        super.onDraw(c);
        if (width <= 28 * density || height <= 28 * density) return;
        if (ready && card.isEmpty()) layoutRects();
        if (!ready && emptyPanel.isEmpty()) layoutRects();

        long now = SystemClock.uptimeMillis();
        updateButtonAnimation();
        drawBackgroundAndClouds(c, now);

        if (!ready) {
            drawEmptyState(c);
            drawGamepadFocus(c);
            return;
        }

        final float cardRadius = dp(landscape ? 22 : 24);
        float shadowOffset = dp(5);
        bgPaint.setColor(0x55000000);
        c.drawRoundRect(new RectF(card.left + shadowOffset * 0.6f, card.top + shadowOffset,
                card.right + shadowOffset * 0.6f, card.bottom + shadowOffset), cardRadius, cardRadius, bgPaint);
        panelPaint.setShader(new LinearGradient(0, card.top, 0, card.bottom, 0xEE181C25, 0xEE0D1017, Shader.TileMode.CLAMP));
        c.drawRoundRect(card, cardRadius, cardRadius, panelPaint);
        panelPaint.setShader(null);
        borderPaint.setColor(0x3DFFFFFF);
        borderPaint.setStrokeWidth(dp(1.2f));
        c.drawRoundRect(card, cardRadius, cardRadius, borderPaint);

        drawCover(c);

        textPaint.setTextAlign(Paint.Align.LEFT);
        textPaint.setTypeface(Typeface.create("sans-serif-black", Typeface.BOLD));
        textPaint.setColor(0xF5FFFFFF);
        textPaint.setTextSize(titleSizePx);
        Paint.FontMetrics tfm = textPaint.getFontMetrics();
        float baseline1 = titleTop + titleLineH * 0.5f - (tfm.ascent + tfm.descent) * 0.5f;
        float baseline2 = titleTop + titleLineH * 1.5f - (tfm.ascent + tfm.descent) * 0.5f;
        c.drawText(TITLE_LINE_1, titleLeft, baseline1, textPaint);
        c.drawText(TITLE_LINE_2, titleLeft, baseline2, textPaint);

        float gearRadiusPx = dp(landscape ? 11 : 12);
        bgPaint.setColor(0x22FFFFFF);
        drawScaledRoundRect(c, gearRect, gearSize * 0.28f, buttonScale, bgPaint);
        borderPaint.setColor(0x55FFA94D);
        borderPaint.setStrokeWidth(dp(1.2f));
        int gsave = c.save();
        c.scale(buttonScale, buttonScale, gearRect.centerX(), gearRect.centerY());
        c.drawRoundRect(gearRect, gearSize * 0.28f, gearSize * 0.28f, borderPaint);
        drawGear(c, gearRect.centerX(), gearRect.centerY(), gearRadiusPx, 0xFFFFC078);
        c.restoreToCount(gsave);

        accentPaint.setShader(new LinearGradient(playRect.left, playRect.top, playRect.right, playRect.bottom,
                0xFFFFB45E, 0xFFD97A22, Shader.TileMode.CLAMP));
        float playRadius = Math.min(dp(16), playRect.height() * 0.30f);
        drawScaledRoundRect(c, playRect, playRadius, buttonScale, accentPaint);
        accentPaint.setShader(null);
        if (buttonScale != 1f) {
            int psave = c.save();
            c.scale(buttonScale, buttonScale, playRect.centerX(), playRect.centerY());
            drawPlayReticle(c, playRect, playRadius);
            c.restoreToCount(psave);
        } else {
            drawPlayReticle(c, playRect, playRadius);
        }
        if (downTarget == 2) {
            bgPaint.setColor(0x22000000);
            c.drawRoundRect(playRect, playRadius, playRadius, bgPaint);
        }
        textPaint.setColor(0xFF201006);
        textPaint.setTextSize(Math.max(dp(14), playRect.height() * 0.29f));
        textPaint.setTypeface(Typeface.create("sans-serif-black", Typeface.BOLD));
        textPaint.setTextAlign(Paint.Align.CENTER);
        Paint.FontMetrics pfm = textPaint.getFontMetrics();
        c.drawText("JOGAR", playRect.centerX(), playRect.centerY() - (pfm.ascent + pfm.descent) * 0.5f, textPaint);
        textPaint.setTextAlign(Paint.Align.LEFT);
        if (downTarget == 1) {
            bgPaint.setColor(0x22000000);
            c.drawRoundRect(gearRect, gearSize * 0.18f, gearSize * 0.18f, bgPaint);
        }
        drawGamepadFocus(c);
    }

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        final float x = e.getX(), y = e.getY();
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                if (navFocus != -1) { navFocus = -1; }
                if (!ready) {
                    downTarget = addIsoRect.contains(x, y) ? 3 : topGearRect.contains(x, y) ? 1 : 0;
                } else {
                    downTarget = gearRect.contains(x, y) ? 1 : playRect.contains(x, y) ? 2 : 0;
                }
                if (downTarget != 0) {
                    lastButtonAnimMs = SystemClock.uptimeMillis();
                    postInvalidateOnAnimation();
                }
                return true;
            case MotionEvent.ACTION_UP: {
                int target = downTarget;
                downTarget = 0;
                lastButtonAnimMs = SystemClock.uptimeMillis();
                postInvalidateOnAnimation();
                if (!ready) {
                    if (target == 3 && addIsoRect.contains(x, y)) listener.onAddIso();
                    else if (target == 1 && topGearRect.contains(x, y))
                        dismissCloudsThen(() -> listener.onOpenGameSettings());
                } else {
                    if (target == 1 && gearRect.contains(x, y))
                        dismissCloudsThen(() -> listener.onOpenGameSettings());
                    else if (target == 2 && playRect.contains(x, y))
                        dismissCloudsThen(() -> listener.onPlayGame());
                }
                return true;
            }
            case MotionEvent.ACTION_CANCEL:
                downTarget = 0;
                lastButtonAnimMs = SystemClock.uptimeMillis();
                postInvalidateOnAnimation();
                return true;
        }
        return true;
    }
}
