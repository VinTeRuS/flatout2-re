package com.flatout2re.game;

import android.Manifest;
import android.app.Activity;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.provider.Settings;
import android.system.ErrnoException;
import android.system.Os;
import android.util.TypedValue;
import android.view.Gravity;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;

/**
 * Launcher: finds the game files and starts GameActivity, or explains where to put them. The game can live in the
 * app's own folder (Android/data/com.flatout2re.game/files/game, which file managers often cannot open on Android 11+)
 * or in /sdcard/FlatOut 2, which needs "all files access" (storage permission before Android 11).
 */
public class SetupActivity extends Activity {
    /** Shown on the setup screen and in the in-game settings panel. */
    // The native library checks CREDIT (GameActivity hands it over): a build without it does not start.
    static final String CREDIT = "FlatOut 2 Android port by VinTeRuS";
    static final String CREDIT_URL = "Telegram: @vinterusports";
    static final String SUPPORT_URL = "https://t.me/vinterusports";

    /** Opens the author's Telegram channel in the browser. */
    static void openSupport(android.content.Context context) {
        try {
            context.startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(SUPPORT_URL))
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
        } catch (Exception ignored) {
            // no browser
        }
    }

    private static final String EXE = "fo2a.bfs";
    private static final int REQUEST_STORAGE = 1;

    private File appGame() {
        File base = getExternalFilesDir(null);  // also creates Android/data/<package>/files
        return base == null ? null : new File(base, "game");
    }

    private static File sharedGame() {
        return new File(Environment.getExternalStorageDirectory(), "FlatOut 2");
    }

    private boolean hasSharedAccess() {
        if (Build.VERSION.SDK_INT >= 30) return Environment.isExternalStorageManager();
        return checkSelfPermission(Manifest.permission.READ_EXTERNAL_STORAGE) == PackageManager.PERMISSION_GRANTED;
    }

    @Override
    protected void onResume() {
        super.onResume();
        RoomLink.initLang(this);
        check();  // also after coming back from the permission screen
    }

    /**
     * Files the game needs from the GOG install folder: the .bfs archives and the filesystem and patch folders.
     */
    // extra/d3dx9_30.dll: Microsoft's D3DX (DirectX 9.0c, Oct 2006) from the PC's C:\Windows\SysWOW64 (or System32 on
    // 32-bit Windows); the GOG install puts it there, the game folder does not have it.
    private static final String D3DX = "extra/d3dx9_30.dll";
    private static final String[] REQUIRED = {"fo2a.bfs", "fo2b.bfs", "fo2c.bfs", "patch1.bfs", "filesystem", "patch", D3DX};

    /** `rel` under `dir`, each path component matched ignoring case (as the game does on Windows); null if absent. */
    private static File find(File dir, String rel) {
        File cur = dir;
        for (String part : rel.split("/")) {
            String[] names = cur == null ? null : cur.list();
            File next = null;
            if (names != null) {
                for (String n : names) {
                    if (n.equalsIgnoreCase(part)) {
                        next = new File(cur, n);
                        break;
                    }
                }
            }
            if (next == null) return null;
            cur = next;
        }
        return cur;
    }

    /** The required files missing from `dir`. */
    private static java.util.List<String> missing(File dir) {
        java.util.List<String> out = new java.util.ArrayList<>();
        // the host opens it by its exact lower-case name: fix "Extra/D3DX9_30.DLL" and the like
        File d3dx = find(dir, D3DX), want = new File(new File(dir, "extra"), "d3dx9_30.dll");
        if (d3dx != null && !d3dx.equals(want)) {
            want.getParentFile().mkdirs();
            d3dx.renameTo(want);
        }
        for (String r : REQUIRED) if (find(dir, r) == null) out.add(r);
        return out;
    }

    private void check() {
        File app = appGame();
        if (app != null) app.mkdirs();
        File shared = sharedGame();
        if (hasSharedAccess()) shared.mkdirs();
        File found = null;
        if (app != null && find(app, EXE) != null) found = app;
        else if (hasSharedAccess() && find(shared, EXE) != null) found = shared;
        if (found == null) {
            showHelp(app, shared, null);
            return;
        }
        java.util.List<String> lack = missing(found);
        if (!lack.isEmpty()) {
            showHelp(app, shared, found.getAbsolutePath() + " is missing: " + String.join(", ", lack));
            return;
        }
        File shared2 = found == app ? null : shared;
        if (crashedLastTime()) {
            new android.app.AlertDialog.Builder(this)
                    .setTitle(RoomLink.tr("The game crashed last time", "Игра в прошлый раз вылетела"))
                    .setMessage(RoomLink.tr("Send the logs to the developer? They help to fix the crash.",
                            "Отправить логи разработчику? По ним можно найти причину."))
                    .setPositiveButton(RoomLink.tr("Send logs", "Отправить логи"), (d, w) -> LogSender.send(this))
                    .setNegativeButton(RoomLink.tr("Play", "Играть"), (d, w) -> launch(shared2))
                    .setCancelable(false)
                    .show();
            return;
        }
        launch(shared2);
    }

    /** True once after the game's process died of a crash (Android 11+ keeps the exit reasons). */
    private boolean crashedLastTime() {
        if (android.os.Build.VERSION.SDK_INT < 30) return false;
        try {
            android.app.ActivityManager am = (android.app.ActivityManager) getSystemService(ACTIVITY_SERVICE);
            java.util.List<android.app.ApplicationExitInfo> exits = am.getHistoricalProcessExitReasons(null, 0, 1);
            if (exits.isEmpty()) return false;
            android.app.ApplicationExitInfo last = exits.get(0);
            int r = last.getReason();
            if (r != android.app.ApplicationExitInfo.REASON_CRASH && r != android.app.ApplicationExitInfo.REASON_CRASH_NATIVE
                    && r != android.app.ApplicationExitInfo.REASON_ANR) return false;
            android.content.SharedPreferences p = getSharedPreferences("controls", MODE_PRIVATE);
            if (p.getLong("crash_seen", 0) >= last.getTimestamp()) return false;  // asked about this one already
            p.edit().putLong("crash_seen", last.getTimestamp()).apply();
            return true;
        } catch (Exception e) {
            return false;
        }
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
    }

    private void launch(File gameDir) {
        Intent game = new Intent(this, GameActivity.class);
        String code = RoomLink.extractCode(getIntent().getDataString());  // flatout2re://join/CODE
        if (code != null) game.putExtra("join", code);
        if (GameActivity.running) {  // the game is already up: only hand over the invite
            startActivity(game);
            finish();
            return;
        }
        try {
            if (gameDir == null) Os.unsetenv("FO2RE_GAME");
            else Os.setenv("FO2RE_GAME", gameDir.getAbsolutePath(), true);
        } catch (ErrnoException ignored) {
            // the native side falls back to the app folder
        }
        // "GPU-драйвер: Встроенный" ignores a driver in files/driver/ without deleting it
        boolean own = getSharedPreferences("controls", MODE_PRIVATE).getInt("gpu_driver", 1) != 0;
        File driver = own ? installCustomDriver() : null;
        try {
            if (driver == null) Os.unsetenv("FO2RE_CUSTOM_DRIVER");
            else Os.setenv("FO2RE_CUSTOM_DRIVER", driver.getAbsolutePath(), true);
        } catch (ErrnoException ignored) {
            // the bundled drivers are used
        }
        startActivity(game);
        finish();
    }

    /**
     * A user-supplied Vulkan driver (an Adreno driver .so, e.g. a Turnip build made for emulators) in
     * Android/data/com.flatout2re.game/files/driver/: copied into the app's private storage, where the linker may load
     * it from (not from shared storage). Returns the private copy, or null when there is none (the copy is removed
     * when the user removes the driver).
     */
    private File installCustomDriver() {
        File base = getExternalFilesDir(null);
        File[] found = base == null ? null : new File(base, "driver").listFiles((d, name) -> name.endsWith(".so"));
        File dest = new File(new File(getFilesDir(), "driver"), "libvulkan_custom.so");
        if (found == null || found.length == 0) {
            dest.delete();
            return null;
        }
        File src = found[0];
        if (dest.exists() && dest.length() == src.length() && dest.lastModified() >= src.lastModified()) return dest;
        dest.getParentFile().mkdirs();
        try (InputStream in = new FileInputStream(src); OutputStream out = new FileOutputStream(dest)) {
            byte[] buf = new byte[1 << 16];
            for (int n; (n = in.read(buf)) > 0;) out.write(buf, 0, n);
        } catch (IOException e) {
            dest.delete();
            return null;
        }
        return dest;
    }

    private void requestAccess() {
        if (Build.VERSION.SDK_INT >= 30) {
            try {
                startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                        Uri.parse("package:" + getPackageName())));
            } catch (Exception e) {
                startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
            }
        } else {
            requestPermissions(new String[] {Manifest.permission.READ_EXTERNAL_STORAGE}, REQUEST_STORAGE);
        }
    }

    @Override
    public void onRequestPermissionsResult(int code, String[] permissions, int[] results) {
        check();
    }

    private int dp(float v) {
        return (int) TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics());
    }

    private TextView text(String s, float sp, boolean bold) {
        TextView t = new TextView(this);
        t.setText(s);
        t.setTextColor(Color.rgb(230, 230, 230));
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        if (bold) t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setPadding(0, 0, 0, dp(12));
        return t;
    }

    private Button button(String label, Runnable action) {
        Button b = new Button(this);
        b.setText(label);
        b.setAllCaps(false);
        b.setOnClickListener(v -> action.run());
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        lp.setMargins(0, 0, dp(12), 0);
        b.setLayoutParams(lp);
        return b;
    }

    private void showHelp(File app, File shared, String problem) {
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setPadding(dp(32), dp(24), dp(32), dp(24));
        col.addView(text(problem == null ? "Game files not found" : "Some game files are missing", 22, true));
        if (problem != null) {
            TextView p = text(problem, 15, true);
            p.setTextColor(Color.rgb(255, 120, 100));
            col.addView(p);
        }
        col.addView(text("Copy the whole installed FlatOut 2 folder from the PC (GOG; the one with fo2a.bfs, fo2b.bfs, "
                + "fo2c.bfs, patch1.bfs and the filesystem and patch folders) to one of these places. Also make a "
                + "folder named extra in it and copy d3dx9_30.dll there from the PC's C:\\Windows\\SysWOW64 (on 32-bit "
                + "Windows: System32; it comes with DirectX 9.0c):", 15, false));
        col.addView(text("1. " + (app != null ? app.getAbsolutePath() : "Android/data/" + getPackageName()
                + "/files/game") + "\n   The folder exists now. On Android 11+ most file managers cannot open "
                + "Android/data; copy from a PC over USB, or use option 2.", 14, false));
        String access = hasSharedAccess() ? "access granted" : "needs file access: tap the button below";
        col.addView(text("2. " + shared.getAbsolutePath() + "\n   Any file manager can open it (" + access + ").",
                14, false));
        col.addView(text("Then tap Check again.", 15, false));

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.START);
        row.addView(button("Check again", this::check));
        if (!hasSharedAccess()) row.addView(button("Allow file access", this::requestAccess));
        row.addView(button("Exit", this::finish));
        row.addView(button("Telegram", () -> openSupport(this)));
        col.addView(row);
        TextView credit = text(CREDIT + " \u00b7 " + CREDIT_URL, 12, false);
        credit.setTextColor(Color.rgb(150, 150, 150));
        credit.setPadding(0, dp(24), 0, 0);
        col.addView(credit);

        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(Color.rgb(18, 18, 18));
        scroll.addView(col);
        setContentView(scroll);
    }
}
