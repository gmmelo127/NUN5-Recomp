package com.nun5.recomp;

import android.app.Activity;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.provider.OpenableColumns;
import android.widget.Toast;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.ArrayList;

/** Imports a PS2 memory card (8 MB) or project/PCSX2/ARMSX2-compatible save state. */
final class Ps2SaveImporter {
    private Ps2SaveImporter() {}

    static void openPicker(Activity activity, int requestCode) {
        try {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
            i.addCategory(Intent.CATEGORY_OPENABLE);
            i.setType("*/*");
            i.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
            activity.startActivityForResult(i, requestCode);
        } catch (Throwable t) {
            Toast.makeText(activity, "Não foi possível abrir o seletor de arquivos", Toast.LENGTH_SHORT).show();
        }
    }

    static void importResult(Activity activity, Intent data) {
        if (data == null) return;
        final ArrayList<Uri> uris = new ArrayList<>();
        if (data.getClipData() != null) {
            for (int i = 0; i < data.getClipData().getItemCount(); ++i)
                uris.add(data.getClipData().getItemAt(i).getUri());
        } else if (data.getData() != null) uris.add(data.getData());
        if (uris.isEmpty()) return;
        Toast.makeText(activity, "Importando save...", Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            int cards = 0, states = 0, rejected = 0;
            File dir = GameStorage.getGameDir(activity);
            if (dir != null) dir.mkdirs();
            File statesDir = new File(dir, "states");
            statesDir.mkdirs();
            for (Uri uri : uris) {
                String name = "save";
                long size = -1;
                Cursor c = null;
                try {
                    c = activity.getContentResolver().query(uri,
                            new String[]{OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE}, null, null, null);
                    if (c != null && c.moveToFirst()) {
                        int ni = c.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                        int si = c.getColumnIndex(OpenableColumns.SIZE);
                        if (ni >= 0) name = c.getString(ni);
                        if (si >= 0 && !c.isNull(si)) size = c.getLong(si);
                    }
                } catch (Throwable ignored) {
                } finally { if (c != null) c.close(); }
                if (name == null || name.isEmpty()) name = "save";
                name = new File(name).getName();
                String lower = name.toLowerCase();
                File tmp = new File(dir, ".ps2save.import");
                boolean copied = false;
                try (InputStream in = activity.getContentResolver().openInputStream(uri);
                     FileOutputStream out = new FileOutputStream(tmp)) {
                    if (in == null) throw new IOException("stream");
                    byte[] buf = new byte[1 << 20];
                    int n;
                    long total = 0;
                    while ((n = in.read(buf)) > 0) { out.write(buf, 0, n); total += n; }
                    out.getFD().sync();
                    if (size < 0) size = total;
                    copied = true;
                } catch (Throwable ignored) {
                    tmp.delete();
                }
                if (!copied) { ++rejected; continue; }
                if (size >= 4L * 1024 * 1024 && size <= 16L * 1024 * 1024 && !lower.endsWith(".p2s")) {
                    File dst = new File(dir, "memcard.ps2");
                    if (dst.exists()) dst.delete();
                    if (tmp.renameTo(dst)) ++cards; else { tmp.delete(); ++rejected; }
                } else if (size >= 20L * 1024 * 1024 && lower.endsWith(".ps2")) {
                    File dst = new File(statesDir, "naruto.ps2");
                    if (dst.exists()) dst.delete();
                    if (tmp.renameTo(dst)) ++states; else { tmp.delete(); ++rejected; }
                } else {
                    tmp.delete();
                    ++rejected;
                }
            }
            final int fc = cards, fs = states, fr = rejected;
            activity.runOnUiThread(() -> {
                String msg;
                if (fc > 0 && fs > 0) msg = "Memory Card e save state importados";
                else if (fc > 0) msg = "Memory Card importado";
                else if (fs > 0) msg = "Save state importado. Use Carregar estado no menu do jogo.";
                else msg = "Arquivo incompatível. Use Memory Card PS2 (8 MB) ou save state do projeto.";
                if (fr > 0 && (fc + fs) > 0) msg += " (" + fr + " ignorado(s))";
                Toast.makeText(activity, msg, Toast.LENGTH_LONG).show();
            });
        }).start();
    }
}
