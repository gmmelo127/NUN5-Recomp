package com.nun5.recomp;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ContentResolver;
import android.net.Uri;
import android.os.ParcelFileDescriptor;

import java.io.Closeable;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.nio.channels.FileChannel;
import java.util.Locale;

/**
 * Android UI flow for the optional Japanese ISO CCS animation patch:
 * explains the effect and storage requirement, asks for confirmation, checks
 * free space, streams the overlay to a temporary DATA.CVM and swaps it in
 * atomically while showing progress.
 */
final class NtscCcsRunner {
    private NtscCcsRunner() {}

    static void confirmAndRun(final Activity activity, final Uri jpUri, final Runnable onFinished) {
        if (activity == null || jpUri == null) return;
        final File palIso = new File(GameStorage.getGameDir(activity), GameStorage.ISO_NAME);
        if (!palIso.isFile()) {
            new AlertDialog.Builder(activity)
                    .setTitle("ISO do jogo ausente")
                    .setMessage("Adicione primeiro a ISO do jogo (PAL) para poder aplicar o patch de animações CCS.")
                    .setPositiveButton("OK", null)
                    .show();
            return;
        }
        String required = "cerca de 1,7 GB";
        String message = "Este patch usa a ISO japonesa (Narutimate Accel 2) para substituir "
                + "somente as animações CCS dos ultimate jutsus pelas versões de 30 fps.\n\n"
                + "O restante do jogo (PAL) permanece original, com seus menus, textos e texturas. "
                + "A ISO original e o andamento do jogo não são modificados.\n\n"
                + "Será criado um overlay de aproximadamente 785 MB em "
                + "Documents/NUN Recomp/ntsc_data (gravado como arquivo temporário antes de substituir o anterior).\n\n"
                + "Espaço livre necessário no armazenamento: " + required + ".";
        new AlertDialog.Builder(activity)
                .setTitle("Adicionar ISO japonesa (animações CCS)")
                .setMessage(message)
                .setNegativeButton("Cancelar", null)
                .setPositiveButton("Continuar", (d, w) -> {
                    File gameDir = GameStorage.getGameDir(activity);
                    long usable = gameDir.getUsableSpace();
                    if (usable > 0 && usable < NtscCcsPatcher.REQUIRED_FREE_BYTES) {
                        new AlertDialog.Builder(activity)
                                .setTitle("Espaço livre insuficiente")
                                .setMessage("O patch precisa de " + required + " de espaço livre.\n"
                                        + "Disponível agora: " + formatGb(usable) + ".\n\n"
                                        + "Libere espaço no armazenamento e tente novamente.")
                                .setPositiveButton("OK", null)
                                .show();
                        return;
                    }
                    runPatch(activity, jpUri, palIso, onFinished);
                })
                .show();
    }

    private static String formatGb(long bytes) {
        return String.format(Locale.getDefault(), "%.1f GB", bytes / (1024.0 * 1024.0 * 1024.0));
    }

    private static void runPatch(final Activity activity, final Uri jpUri, final File palIso,
                                 final Runnable onFinished) {
        final AlertDialog dialog = new AlertDialog.Builder(activity)
                .setTitle("Aplicando patch CCS...")
                .setMessage("Preparando...")
                .setCancelable(false)
                .create();
        dialog.show();
        final String[] lastDetail = {"Concluído"};
        new Thread(() -> {
            Throwable failure = null;
            try {
                ContentResolver cr = activity.getContentResolver();
                ParcelFileDescriptor pfd = cr.openFileDescriptor(jpUri, "r");
                if (pfd == null) throw new IOException("Não foi possível abrir a ISO japonesa selecionada.");
                FileInputStream fis = new FileInputStream(pfd.getFileDescriptor());
                FileChannel ch = fis.getChannel();
                long size = pfd.getStatSize();
                if (size <= 0) {
                    try { size = ch.size(); } catch (Throwable ignored) {}
                }
                if (size <= 0) {
                    try { fis.close(); } catch (Throwable ignored) {}
                    try { pfd.close(); } catch (Throwable ignored) {}
                    throw new IOException("A ISO japonesa selecionada está vazia ou não permite leitura direta.");
                }
                Closeable extra = () -> {
                    try { fis.close(); } catch (Throwable ignored) {}
                    try { pfd.close(); } catch (Throwable ignored) {}
                };
                try (NtscCcsPatcher.Source pal = NtscCcsPatcher.openFile(palIso);
                     NtscCcsPatcher.Source jp = new NtscCcsPatcher.Source(ch, size, extra)) {
                    File outDir = GameStorage.getNtscDir(activity);
                    NtscCcsPatcher.build(pal, jp, outDir, (percent, detail) -> {
                        if (detail != null && !detail.isEmpty()) lastDetail[0] = detail;
                        final String text = (percent >= 0 ? percent + "% — " : "") +
                                (detail == null ? "" : detail);
                        activity.runOnUiThread(() -> {
                            try {
                                if (dialog.isShowing()) dialog.setMessage(text);
                            } catch (Throwable ignored) {}
                        });
                    });
                }
            } catch (Throwable t) {
                failure = t;
            }
            final Throwable error = failure;
            activity.runOnUiThread(() -> {
                try { if (dialog.isShowing()) dialog.dismiss(); } catch (Throwable ignored) {}
                if (error == null) {
                    String detail = lastDetail[0];
                    new AlertDialog.Builder(activity)
                            .setTitle("Patch CCS aplicado")
                            .setMessage("As animações dos ultimate jutsus foram atualizadas para 30 fps "
                                    + "usando a ISO japonesa; o restante do jogo PAL permanece inalterado.\n\n"
                                    + detail + "\n\n"
                                    + "Reinicie o jogo (volte à lista e abra JOGAR novamente) para ativar o overlay.")
                            .setPositiveButton("OK", (d, w) -> {
                                if (onFinished != null) onFinished.run();
                            })
                            .show();
                } else {
                    String msg = error.getMessage();
                    if (msg == null || msg.isEmpty()) msg = error.toString();
                    if (msg.toLowerCase(Locale.ROOT).contains("channel") ||
                            msg.toLowerCase(Locale.ROOT).contains("seek") ||
                            msg.toLowerCase(Locale.ROOT).contains("fim inesperado")) {
                        msg += "\n\nDica: copie a ISO japonesa para o armazenamento local e selecione o arquivo diretamente.";
                    }
                    new AlertDialog.Builder(activity)
                            .setTitle("Falha no patch CCS")
                            .setMessage("Não foi possível gerar o overlay:\n\n" + msg)
                            .setPositiveButton("OK", (d, w) -> {
                                if (onFinished != null) onFinished.run();
                            })
                            .show();
                }
            });
        }, "ntsc-ccs-patch").start();
    }
}
