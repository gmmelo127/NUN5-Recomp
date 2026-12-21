package com.nun5.recomp;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.view.Gravity;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Date;
import java.util.List;
import java.util.Locale;

/**
 * Menu de states salvos no celular (Documents/NUN Recomp/states) com imagem
 * em miniatura, data, tamanho e ações para salvar um novo estado, carregar ou
 * apagar. A miniatura é capturada da SurfaceView do jogo no momento do save.
 */
final class SaveStatesDialog {
    interface Listener {
        void onSaveNew();
        void onLoad(File stateFile);
    }

    private SaveStatesDialog() {}

    private static int dp(Context ctx, float v) {
        return Math.round(v * ctx.getResources().getDisplayMetrics().density);
    }

    static void show(final Activity activity, final boolean inGame, final Listener listener) {
        if (activity == null || activity.isFinishing()) return;
        final Context ctx = activity;
        if (!GameStorage.hasAccess(ctx)) {
            Toast.makeText(ctx, "Permita o acesso a Documents/NUN Recomp.", Toast.LENGTH_LONG).show();
            return;
        }
        final File dir = GameStorage.getStatesDir(ctx);
        if (!dir.isDirectory()) dir.mkdirs();
        File[] raw = dir.listFiles((d, name) -> name.toLowerCase(Locale.ROOT).endsWith(".ps2"));
        final List<File> files = new ArrayList<>();
        if (raw != null) files.addAll(Arrays.asList(raw));
        files.sort((a, b) -> Long.compare(b.lastModified(), a.lastModified()));

        final AlertDialog[] holder = new AlertDialog[1];
        LinearLayout root = new LinearLayout(ctx);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(ctx, 16), dp(ctx, 10), dp(ctx, 16), dp(ctx, 10));

        if (inGame) {
            Button saveNew = new Button(ctx);
            saveNew.setText("Salvar novo estado");
            saveNew.setAllCaps(false);
            saveNew.setOnClickListener(v -> {
                if (holder[0] != null) holder[0].dismiss();
                if (listener != null) listener.onSaveNew();
            });
            root.addView(saveNew, new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        } else {
            TextView info = new TextView(ctx);
            info.setText("Abra o jogo para salvar ou carregar um estado. Você pode visualizar e apagar os estados salvos aqui.");
            info.setTextSize(13f);
            info.setPadding(dp(ctx, 4), dp(ctx, 4), dp(ctx, 4), dp(ctx, 10));
            root.addView(info);
        }

        if (files.isEmpty()) {
            TextView empty = new TextView(ctx);
            empty.setText("Nenhum state salvo em Documents/NUN Recomp/states.");
            empty.setTextSize(14f);
            empty.setGravity(Gravity.CENTER);
            empty.setPadding(dp(ctx, 8), dp(ctx, 28), dp(ctx, 8), dp(ctx, 28));
            root.addView(empty);
        } else {
            SimpleDateFormat fmt = new SimpleDateFormat("dd/MM/yyyy HH:mm", Locale.getDefault());
            for (final File f : files) {
                LinearLayout card = new LinearLayout(ctx);
                card.setOrientation(LinearLayout.VERTICAL);
                card.setPadding(dp(ctx, 8), dp(ctx, 8), dp(ctx, 8), dp(ctx, 8));
                card.setBackgroundColor(0x18000000);

                LinearLayout top = new LinearLayout(ctx);
                top.setOrientation(LinearLayout.HORIZONTAL);
                ImageView thumb = new ImageView(ctx);
                int tw = dp(ctx, 132), th = dp(ctx, 74);
                LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(tw, th);
                thumb.setLayoutParams(tlp);
                thumb.setScaleType(ImageView.ScaleType.CENTER_CROP);
                thumb.setBackgroundColor(0xFF10141C);
                Bitmap bmp = decodeThumbnail(ctx, f);
                thumb.setImageBitmap(bmp != null ? bmp : placeholder(ctx));
                if (listener != null) {
                    final File state = f;
                    thumb.setOnClickListener(v -> {
                        if (holder[0] != null) holder[0].dismiss();
                        listener.onLoad(state);
                    });
                }
                top.addView(thumb);

                LinearLayout textCol = new LinearLayout(ctx);
                textCol.setOrientation(LinearLayout.VERTICAL);
                textCol.setPadding(dp(ctx, 12), 0, 0, 0);
                textCol.setLayoutParams(new LinearLayout.LayoutParams(
                        0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
                TextView title = new TextView(ctx);
                String label = f.getName().equalsIgnoreCase("naruto.ps2")
                        ? "Estado rápido"
                        : "Estado salvo " + fmt.format(new Date(f.lastModified()));
                title.setText(label);
                title.setTextSize(16f);
                title.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
                textCol.addView(title);
                TextView detail = new TextView(ctx);
                detail.setText(f.getName() + "  ·  " + fmt.format(new Date(f.lastModified()))
                        + "  ·  " + formatSize(f.length()));
                detail.setTextSize(12.5f);
                detail.setAlpha(0.8f);
                textCol.addView(detail);
                top.addView(textCol);
                card.addView(top);

                LinearLayout actions = new LinearLayout(ctx);
                actions.setOrientation(LinearLayout.HORIZONTAL);
                actions.setGravity(Gravity.END);
                actions.setPadding(0, dp(ctx, 6), 0, 0);
                if (listener != null) {
                    Button load = new Button(ctx);
                    load.setText("Carregar");
                    load.setAllCaps(false);
                    load.setTextSize(13f);
                    load.setPadding(dp(ctx, 12), dp(ctx, 4), dp(ctx, 12), dp(ctx, 4));
                    load.setMinimumHeight(0);
                    load.setMinimumWidth(0);
                    load.setOnClickListener(v -> {
                        if (holder[0] != null) holder[0].dismiss();
                        listener.onLoad(f);
                    });
                    actions.addView(load);
                }
                Button del = new Button(ctx);
                del.setText("Apagar");
                del.setAllCaps(false);
                del.setTextSize(13f);
                del.setPadding(dp(ctx, 12), dp(ctx, 4), dp(ctx, 12), dp(ctx, 4));
                del.setMinimumHeight(0);
                del.setMinimumWidth(0);
                del.setOnClickListener(v -> {
                    GameStorage.deleteStateFile(ctx, f);
                    if (holder[0] != null) holder[0].dismiss();
                    show(activity, inGame, listener);
                });
                actions.addView(del);
                card.addView(actions);

                LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                clp.bottomMargin = dp(ctx, 10);
                root.addView(card, clp);
            }
        }

        ScrollView scroll = new ScrollView(ctx);
        scroll.addView(root);
        AlertDialog dialog = new AlertDialog.Builder(activity)
                .setTitle("States salvos no celular")
                .setView(scroll)
                .setNegativeButton("Fechar", null)
                .create();
        holder[0] = dialog;
        dialog.show();
    }

    private static Bitmap decodeThumbnail(Context ctx, File stateFile) {
        try {
            File thumb = GameStorage.getStateThumbnailFile(ctx, stateFile);
            if (!thumb.isFile() || thumb.length() <= 0) return null;
            BitmapFactory.Options o = new BitmapFactory.Options();
            o.inSampleSize = 1;
            o.inPreferredConfig = Bitmap.Config.ARGB_8888;
            return BitmapFactory.decodeFile(thumb.getAbsolutePath(), o);
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static Bitmap placeholder(Context ctx) {
        int w = dp(ctx, 132), h = dp(ctx, 74);
        Bitmap bmp = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
        Canvas c = new Canvas(bmp);
        Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        p.setShader(new LinearGradient(0, 0, w, h, 0xFF263144, 0xFF10141C, Shader.TileMode.CLAMP));
        c.drawRect(0, 0, w, h, p);
        p.setShader(null);
        p.setColor(0x99FFFFFF);
        p.setTextSize(h * 0.17f);
        p.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
        p.setTextAlign(Paint.Align.CENTER);
        Paint.FontMetrics fm = p.getFontMetrics();
        c.drawText("SEM MINIATURA", w * 0.5f, h * 0.5f - (fm.ascent + fm.descent) * 0.5f, p);
        return bmp;
    }

    private static String formatSize(long bytes) {
        if (bytes < 1024L * 1024L) return String.format(Locale.getDefault(), "%.0f KB", bytes / 1024.0);
        return String.format(Locale.getDefault(), "%.1f MB", bytes / (1024.0 * 1024.0));
    }
}
