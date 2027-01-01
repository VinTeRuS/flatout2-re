package com.flatout2re.game;

import android.content.Context;
import android.os.Bundle;
import android.system.ErrnoException;
import android.system.Os;
import android.view.ViewGroup;
import android.view.Gravity;
import android.util.TypedValue;
import android.widget.FrameLayout;
import android.widget.TextView;
import android.widget.Toast;
import android.view.WindowManager;

import java.io.BufferedReader;
import java.io.FileReader;
import java.io.IOException;
import java.util.Arrays;
import java.util.List;

import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLSurface;

/** SDL's activity running the native port (libmain.so: the recompiled engine and its platform layer). */
public class GameActivity extends SDLActivity {
    /** True while this process hosts the game (a join link then must not touch the running game's files). */
    static volatile boolean running;

    @Override
    protected String[] getLibraries() {
        boolean v80 = new java.io.File(getApplicationInfo().nativeLibraryDir, "libmain_v80.so").exists();
        String dxvk = dxvkLibrary();
        if (!modernCpu() && v80) return new String[] {"SDL2", dxvk, "main_v80"};
        return new String[] {"SDL2", dxvk, "main"};
    }

    /**
     * DXVK 2.x needs Vulkan 1.3. Where the system driver has less (older Mali, PowerVR) the APK's libdxvk_d3d9_110.so
     * (DXVK 1.10.3) or libdxvk_d3d9_19.so (DXVK 1.9.2) is loaded instead; both are Vulkan 1.1 builds with the soname
     * libdxvk_d3d9.so, so libmain links to whichever is loaded. 1.10 comes first, 1.9 is the fallback after a 1.10 run
     * that crashed before frame 300 (dxvk110_failed, see vulkan_driver.cpp). Not on Adreno, where the bundled Turnip
     * brings Vulkan 1.3, nor with the user's own driver (PanVK, Turnip) from the launcher.
     */
    private String dxvkLibrary() {
        java.io.File libs = new java.io.File(getApplicationInfo().nativeLibraryDir);
        boolean has110 = new java.io.File(libs, "libdxvk_d3d9_110.so").exists();
        boolean has19 = new java.io.File(libs, "libdxvk_d3d9_19.so").exists();
        if (!has110 && !has19) return "dxvk_d3d9";
        // fo2re.ini (gear → System → Renderer): 0/auto (default), 110 or 1.10, 19 or 1.9, 2
        String forced = iniValue("dxvk_version");
        if (forced.equals("2")) return "dxvk_d3d9";
        java.io.File ext = getExternalFilesDir(null);
        boolean f110 = forced.equals("110") || forced.equals("1.10");
        boolean f19 = forced.equals("19") || forced.equals("1.9");
        // vulkan_driver.cpp leaves dxvk19_auto where ARM's driver is r38 or older (DXVK 2.x draws garbage there)
        boolean oldArm = ext != null && new java.io.File(ext, "dxvk19_auto").exists();
        if (!f110 && !f19 && !(oldArm && Os.getenv("FO2RE_CUSTOM_DRIVER") == null)) {
            // Adreno: Turnip brings Vulkan 1.3, unless it failed on this GPU (Adreno 5xx: Qualcomm's own 1.1 driver only)
            boolean turnipFailed = ext != null && new java.io.File(ext, "turnip_failed").exists();
            if ((new java.io.File("/dev/kgsl-3d0").exists() && !turnipFailed) || Os.getenv("FO2RE_CUSTOM_DRIVER") != null) return "dxvk_d3d9";
            android.content.pm.PackageManager pm = getPackageManager();
            // 0x403000 = Vulkan 1.3; a phone without the feature at all has no Vulkan the game could use anyway
            if (!pm.hasSystemFeature(android.content.pm.PackageManager.FEATURE_VULKAN_HARDWARE_VERSION, 0x401000)
                    || pm.hasSystemFeature(android.content.pm.PackageManager.FEATURE_VULKAN_HARDWARE_VERSION, 0x403000)) {
                return "dxvk_d3d9";
            }
        }
        // Vulkan 1.1-only drivers (Mali r2x, e.g. Kirin 820E): DXVK 1.10 crashes in vkCreateGraphicsPipelines, so 1.9 first
        boolean vk11only = !getPackageManager().hasSystemFeature(
                android.content.pm.PackageManager.FEATURE_VULKAN_HARDWARE_VERSION, 0x402000);
        boolean failed110 = (ext != null && new java.io.File(ext, "dxvk110_failed").exists()) || (vk11only && !f110);
        boolean use110 = has110 && !f19 && (f110 || !failed110 || !has19);
        if (!use110 && !has19) return "dxvk_d3d9";
        try {
            Os.setenv(use110 ? "FO2RE_DXVK110" : "FO2RE_DXVK19", "1", true);
        } catch (ErrnoException e) {
            return "dxvk_d3d9";
        }
        return use110 ? "dxvk_d3d9_110" : "dxvk_d3d9_19";
    }

    /** A value from fo2re.ini (the native side reads the same file), "" when unset. */
    private String iniValue(String key) {
        java.io.File dir = getExternalFilesDir(null);
        if (dir == null) return "";
        try (BufferedReader r = new BufferedReader(new FileReader(new java.io.File(dir, "fo2re.ini")))) {
            for (String line; (line = r.readLine()) != null;) {
                line = line.split("[#;]", 2)[0];
                int eq = line.indexOf('=');
                if (eq > 0 && line.substring(0, eq).trim().equals(key)) return line.substring(eq + 1).trim();
            }
        } catch (IOException e) {
            // no ini: defaults
        }
        return "";
    }

    /**
     * libmain.so is built for ARMv8.2 with RCpc (LDAPR keeps the emulated x86 memory ordering cheap) and LSE atomics;
     * older cores (Cortex-A53/A73, e.g. Snapdragon 6xx) get libmain_v80.so, built for ARMv8.0. Every core must have
     * both features: big.LITTLE phones list each core's features separately.
     */
    private static boolean modernCpu() {
        int cores = 0;
        try (BufferedReader r = new BufferedReader(new FileReader("/proc/cpuinfo"))) {
            for (String line; (line = r.readLine()) != null;) {
                if (!line.startsWith("Features")) continue;
                List<String> features = Arrays.asList(line.substring(line.indexOf(':') + 1).trim().split("\\s+"));
                if (!features.contains("atomics") || !features.contains("lrcpc")) return false;
                ++cores;
            }
        } catch (IOException e) {
            return false;
        }
        return cores > 0;
    }

    @Override
    protected SDLSurface createSDLSurface(Context context) {
        return new GameSurface(context);
    }

    /**
     * The engine runs once per process: a new start of the game gets a fresh process. SDL's onDestroy waits on the UI
     * thread for the game thread to return, which the engine's shutdown can make long enough for an ANR, so a
     * finishing activity ends the process before that.
     */
    @Override
    protected void onDestroy() {
        running = false;
        if (isFinishing()) android.os.Process.killProcess(android.os.Process.myPid());
        super.onDestroy();
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        RoomLink.initLang(this);  // before any controls text is built
        // The native side loads the bundled Vulkan driver (Turnip, on Adreno) from the extracted libraries.
        try {
            Os.setenv("SDL_TV_REMOTE_AS_JOYSTICK", "0", true);
            Os.setenv("FO2RE_NATIVE_LIB_DIR", getApplicationInfo().nativeLibraryDir, true);
            Os.setenv("FO2RE_CREDIT", SetupActivity.CREDIT, true);
            java.io.File files = getExternalFilesDir(null);
            if (files != null) Os.setenv("FO2RE_DATA_DIR", files.getAbsolutePath(), true);
        } catch (ErrnoException ignored) {
            // the system Vulkan driver is used
        }
        super.onCreate(savedInstanceState);
        running = true;
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);  // no dimming while playing
        // On-screen controls above SDL's surface; they feed SDL keyboard and mouse input.
        addContentView(new TouchControls(this), new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        // The author's credit: on start, and small in a corner for the whole game (it lets touches through).
        handleJoin(getIntent());
        Toast.makeText(this, SetupActivity.CREDIT, Toast.LENGTH_LONG).show();
        TextView mark = new TextView(this);
        mark.setText(SetupActivity.CREDIT);
        mark.setTextSize(TypedValue.COMPLEX_UNIT_SP, 8);
        mark.setTextColor(0x99ffffff);
        mark.setShadowLayer(3, 1, 1, 0xcc000000);
        mark.setClickable(false);
        mark.setFocusable(false);
        int pad = (int) (6 * getResources().getDisplayMetrics().density);
        mark.setPadding(pad, pad, pad, pad);
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        addContentView(mark, lp);
    }

    private void handleJoin(android.content.Intent i) {
        String code = i == null ? null : i.getStringExtra("join");
        if (code == null) return;
        i.removeExtra("join");
        // after the engine's libraries and the controls are up
        new android.os.Handler(android.os.Looper.getMainLooper()).postDelayed(() -> RoomLink.join(code), 1500);
    }

    @Override
    protected void onNewIntent(android.content.Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        handleJoin(intent);
    }

    @Override
    protected void onResume() {
        super.onResume();
    }

    @Override
    protected void onPause() {
        super.onPause();
    }

    @Override
    public void onBackPressed() {
        // the game's own menu / back, instead of leaving the app
        org.libsdl.app.SDLActivity.onNativeKeyDown(android.view.KeyEvent.KEYCODE_ESCAPE);
        org.libsdl.app.SDLActivity.onNativeKeyUp(android.view.KeyEvent.KEYCODE_ESCAPE);
    }
}
