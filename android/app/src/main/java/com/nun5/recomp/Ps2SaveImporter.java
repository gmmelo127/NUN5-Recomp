package com.nun5.recomp;

import android.app.Activity;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.provider.OpenableColumns;
import android.widget.Toast;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.Locale;

/**
 * Imports PS2 saves into the project memory card:
 * - standalone saves .psu (EMS/uLaunchELF), .cbs (CodeBreaker) and .max
 *   (Action Replay MAX) are inserted/replaced directly in memcard.ps2 by the
 *   shared native importer (Bunshin64/ps2save core);
 * - full PS2 memory card images (8 MiB raw or 8,650,752 bytes PCSX2 ECC) are
 *   copied to memcard.ps2;
 * - project save states (.ps2, >= 20 MB) go to states/naruto.ps2.
 */
final class Ps2SaveImporter {
    private static boolean nativeTried;
    private static boolean nativeOk;

    private Ps2SaveImporter() {}

    private static native String nativeImport(String inputPath, String cardPath);

    private static synchronized boolean ensureNative() {
        if (!nativeTried) {
            nativeTried = true;
            try {
                System.loadLibrary("ps2save");
                nativeOk = true;
            } catch (Throwable t) {
                nativeOk = false;
            }
        }
        return nativeOk;
    }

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

    private static void backupCard(File card) {
        if (!card.isFile()) return;
        File backup = new File(card.getParentFile(), card.getName() + ".bak");
        if (backup.exists()) return;
        try (FileInputStream in = new FileInputStream(card);
             FileOutputStream out = new FileOutputStream(backup)) {
            byte[] buf = new byte[1 << 16];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
        } catch (Throwable ignored) {
        }
    }

    static void importResult(final Activity activity, Intent data) {
        if (data == null) return;
        final ArrayList<Uri> uris = new ArrayList<>();
        if (data.getClipData() != null) {
            for (int i = 0; i < data.getClipData().getItemCount(); ++i)
                uris.add(data.getClipData().getItemAt(i).getUri());
        } else if (data.getData() != null) uris.add(data.getData());
        if (uris.isEmpty()) return;
        Toast.makeText(activity, "Importando save...", Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            int cards = 0, states = 0, saves = 0, rejected = 0;
            String lastError = null;
            StringBuilder imported = new StringBuilder();
            File dir = GameStorage.getGameDir(activity);
            if (dir != null) dir.mkdirs();
            File statesDir = new File(dir, "states");
            statesDir.mkdirs();
            File cardFile = new File(dir, "memcard.ps2");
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
                } finally {
                    if (c != null) c.close();
                }
                if (name == null || name.isEmpty()) name = "save";
                name = new File(name).getName();
                String lower = name.toLowerCase(Locale.ROOT);
                File tmp = new File(dir, ".ps2save.import");
                boolean copied = false;
                try (InputStream in = activity.getContentResolver().openInputStream(uri);
                     FileOutputStream out = new FileOutputStream(tmp)) {
                    if (in == null) throw new IOException("stream");
                    byte[] buf = new byte[1 << 20];
                    int n;
                    long total = 0;
                    while ((n = in.read(buf)) > 0) {
                        out.write(buf, 0, n);
                        total += n;
                    }
                    out.getFD().sync();
                    if (size < 0) size = total;
                    copied = true;
                } catch (Throwable ignored) {
                    tmp.delete();
                }
                if (!copied) {
                    ++rejected;
                    continue;
                }

                final boolean standalone = lower.endsWith(".psu") || lower.endsWith(".cbs") || lower.endsWith(".max");
                if (standalone) {
                    if (!ensureNative()) {
                        lastError = "importador nativo indisponível";
                        tmp.delete();
                        ++rejected;
                        continue;
                    }
                    String result = null;
                    try {
                        result = nativeImport(tmp.getAbsolutePath(), cardFile.getAbsolutePath());
                    } catch (Throwable t) {
                        lastError = t.getMessage() != null ? t.getMessage() : "falha no importador";
                    }
                    tmp.delete();
                    if (result != null && result.startsWith("OK\n")) {
                        String[] parts = result.split("\n", -1);
                        String saveName = parts.length > 1 && !parts[1].isEmpty() ? parts[1] : name;
                        ++saves;
                        if (imported.length() > 0) imported.append(", ");
                        if (imported.length() < 80) imported.append(saveName);
                    } else {
                        if (result != null) {
                            int nl = result.indexOf('\n');
                            lastError = nl >= 0 ? result.substring(nl + 1) : result;
                        } else if (lastError == null) {
                            lastError = "formato de save inválido";
                        }
                        ++rejected;
                    }
                } else if (size == 8388608L || size == 8650752L) {
                    // Complete PS2 memory card image (8 MiB raw or PCSX2 ECC layout).
                    backupCard(cardFile);
                    if (cardFile.exists()) cardFile.delete();
                    if (tmp.renameTo(cardFile)) ++cards;
                    else {
                        tmp.delete();
                        ++rejected;
                    }
                } else if (size >= 20L * 1024 * 1024 && lower.endsWith(".ps2")) {
                    File dst = new File(statesDir, "naruto.ps2");
                    if (dst.exists()) dst.delete();
                    if (tmp.renameTo(dst)) ++states;
                    else {
                        tmp.delete();
                        ++rejected;
                    }
                } else {
                    tmp.delete();
                    ++rejected;
                }
            }
            final int fc = cards, fs = states, fsv = saves, fr = rejected;
            final String names = imported.toString();
            final String err = lastError;
            activity.runOnUiThread(() -> {
                StringBuilder msg = new StringBuilder();
                if (fsv > 0) {
                    msg.append(fsv == 1 ? "Save importado para o Memory Card" : fsv + " saves importados para o Memory Card");
                    if (!names.isEmpty()) msg.append(": ").append(names);
                    msg.append(". Abra ou reinicie o jogo para carregar.");
                }
                if (fc > 0) {
                    if (msg.length() > 0) msg.append(" ");
                    msg.append("Memory Card importado. Abra ou reinicie o jogo para usar.");
                }
                if (fs > 0) {
                    if (msg.length() > 0) msg.append(" ");
                    msg.append("Save state importado. Use Carregar estado no menu do jogo.");
                }
                if (msg.length() == 0) {
                    msg.append("Arquivo incompatível. Use .psu/.cbs/.max, Memory Card PS2 (8 MB) ou save state do projeto.");
                }
                if (fr > 0) {
                    msg.append(" (").append(fr).append(" ignorado(s)");
                    if (err != null && !err.isEmpty()) msg.append(": ").append(err);
                    msg.append(")");
                }
                Toast.makeText(activity, msg.toString(), Toast.LENGTH_LONG).show();
            });
        }).start();
    }
}
