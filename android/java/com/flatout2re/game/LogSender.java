package com.flatout2re.game;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Context;
import android.content.Intent;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.Build;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;
import android.widget.Toast;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

/** "Send logs": zips everything needed to debug a report and opens the share sheet (Telegram, mail, ...). Also the
 *  provider that hands the zip to the receiving app (no androidx here, so no FileProvider). */
public class LogSender extends ContentProvider {
    static final String AUTHORITY = "com.flatout2re.game.logs";
    static final String ZIP = "flatout2-logs.zip";

    static void send(Context ctx) {
        Toast.makeText(ctx, RoomLink.tr("Collecting logs...", "Собираю логи..."), Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            try {
                File zip = collect(ctx);
                Intent share = new Intent(Intent.ACTION_SEND)
                        .setType("application/zip")
                        .putExtra(Intent.EXTRA_STREAM, Uri.parse("content://" + AUTHORITY + "/" + ZIP))
                        .putExtra(Intent.EXTRA_SUBJECT, "FlatOut 2 Android logs")
                        .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                share.setClipData(android.content.ClipData.newRawUri(ZIP, share.getParcelableExtra(Intent.EXTRA_STREAM)));
                Intent chooser = Intent.createChooser(share, RoomLink.tr("Send logs", "Отправить логи")).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                        | Intent.FLAG_GRANT_READ_URI_PERMISSION);
                new android.os.Handler(android.os.Looper.getMainLooper()).post(() -> {
                    try { ctx.startActivity(chooser); }
                    catch (Exception e) { Toast.makeText(ctx, RoomLink.tr("Logs: ", "Логи: ") + e, Toast.LENGTH_LONG).show(); }
                });
            } catch (Exception e) {
                new android.os.Handler(android.os.Looper.getMainLooper()).post(() ->
                        Toast.makeText(ctx, RoomLink.tr("Could not collect the logs: ", "Не удалось собрать логи: ") + e + (e.getCause() != null ? " / " + e.getCause() : ""), Toast.LENGTH_LONG).show());
            }
        }).start();
    }

    static File collect(Context ctx) throws Exception {
        File base = ctx.getExternalFilesDir(null);
        File out = new File(ctx.getCacheDir(), ZIP);
        try (ZipOutputStream z = new ZipOutputStream(new FileOutputStream(out))) {
            // the host's logs (this and the previous run), DXVK's log, the port's and the game's settings
            java.util.List<String> all = new java.util.ArrayList<>(java.util.Arrays.asList(
                    "fo2-native.log", "fo2-native.prev.log", "fo2re.ini", "game/Savegame/options.cfg"));
            String[] names = base == null ? null : base.list();
            if (names != null) for (String n : names) if (n.endsWith("_d3d9.log")) all.add(n);
            for (String f : all) {
                File src = new File(base, f);
                if (!src.isFile() || !src.canRead()) continue;
                try (InputStream in = new FileInputStream(src)) {
                    z.putNextEntry(new ZipEntry(src.getName()));
                    copy(in, z);
                    z.closeEntry();
                } catch (Exception e) { android.util.Log.w("flatout2re", "logs: " + f + ": " + e); }
            }
            // The app's own logcat (this and the previous, maybe crashed, process): crash backtraces live there.
            try {
                Process p = Runtime.getRuntime().exec(new String[] {"logcat", "-d", "-v", "threadtime", "-t", "40000"});
                z.putNextEntry(new ZipEntry("logcat.txt"));
                try (InputStream in = p.getInputStream()) { copy(in, z); }
                z.closeEntry();
            } catch (Exception e) { android.util.Log.w("flatout2re", "logs: logcat: " + e); }
            String dev = Build.MANUFACTURER + " " + Build.MODEL + ", Android " + Build.VERSION.RELEASE + " (API "
                    + Build.VERSION.SDK_INT + "), " + (Build.VERSION.SDK_INT >= 31 ? Build.SOC_MODEL : Build.HARDWARE) + ", " + Build.SUPPORTED_ABIS[0] + "\n"
                    + "app " + ctx.getPackageManager().getPackageInfo(ctx.getPackageName(), 0).versionName + "\n"
                    + heat(ctx);
            z.putNextEntry(new ZipEntry("device.txt"));
            z.write(dev.getBytes("UTF-8"));
            z.closeEntry();
        }
        return out;
    }

    // Throttling explains most fps swings: thermal status (0 none .. 6 shutdown), battery temperature and charging.
    private static String heat(android.content.Context ctx) {
        StringBuilder s = new StringBuilder();
        try {
            if (Build.VERSION.SDK_INT >= 29)
                s.append("thermal status ").append(((android.os.PowerManager) ctx.getSystemService(android.content.Context.POWER_SERVICE)).getCurrentThermalStatus()).append("\n");
            android.content.Intent b = ctx.registerReceiver(null, new android.content.IntentFilter(android.content.Intent.ACTION_BATTERY_CHANGED));
            if (b != null) s.append("battery ").append(b.getIntExtra("temperature", 0) / 10f).append(" C, ")
                    .append(b.getIntExtra("level", -1)).append("%, plugged ").append(b.getIntExtra("plugged", 0)).append("\n");
        } catch (Exception e) { s.append("heat: ").append(e).append("\n"); }
        return s.toString();
    }

    private static void copy(InputStream in, OutputStream out) throws java.io.IOException {
        byte[] buf = new byte[65536];
        for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
    }

    private File file() { return new File(getContext().getCacheDir(), ZIP); }

    @Override public boolean onCreate() { return true; }
    @Override public String getType(Uri uri) { return "application/zip"; }
    @Override public ParcelFileDescriptor openFile(Uri uri, String mode) throws java.io.FileNotFoundException {
        if (!ZIP.equals(uri.getLastPathSegment())) throw new java.io.FileNotFoundException(uri.toString());
        return ParcelFileDescriptor.open(file(), ParcelFileDescriptor.MODE_READ_ONLY);
    }
    @Override public Cursor query(Uri uri, String[] proj, String sel, String[] args, String order) {
        MatrixCursor c = new MatrixCursor(new String[] {OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE});
        c.addRow(new Object[] {ZIP, file().length()});
        return c;
    }
    @Override public Uri insert(Uri uri, ContentValues v) { return null; }
    @Override public int delete(Uri uri, String s, String[] a) { return 0; }
    @Override public int update(Uri uri, ContentValues v, String s, String[] a) { return 0; }
}
