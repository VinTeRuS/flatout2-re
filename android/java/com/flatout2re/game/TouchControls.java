package com.flatout2re.game;

import android.app.Activity;
import android.app.AlarmManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Bitmap;
import android.graphics.BlurMaskFilter;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.hardware.input.InputManager;
import android.os.Build;
import android.view.HapticFeedbackConstants;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.View;
import android.view.WindowManager;

import org.libsdl.app.SDLActivity;

import java.io.File;
import java.io.FileWriter;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * On-screen controls for a racing game. Everything goes into SDL as real keyboard input (the game's menus and
 * driving both use only the keyboard).
 *
 * The layout follows the game by itself: nativeUiActive() reads the game's "UI overlay active" flag (0x8e5df4).
 *  - Menu (also the in-race pause menu): a D-pad (arrows auto-repeat while held), OK (Enter) and BACK (Esc).
 *    A swipe on empty screen sends one arrow tap.
 *  - Race: buttons in the black bars beside the 16:9 picture. Left: big steer buttons (a thumb slides between them),
 *    PAUSE / RESET / LOOK above. Right: GAS / BRAKE / NITRO / HANDBRAKE (sliding switches too), CAM on top.
 *    With "Steering: tilt" the accelerometer presses the steering keys and the steer buttons hide.
 * The gear opens the settings panel; from there the layout editor lets the player drag every button.
 */
public class TouchControls extends View implements SensorEventListener, InputManager.InputDeviceListener {
    // Performance counters and the frame limiter of the native host.
    static native float nativeFps();
    static native float nativeFrameMs();
    static native int nativeMemoryMiB();
    static native void nativeSetFpsLimit(int fps);
    // True while the game shows a menu (and before the exe is running).
    static native boolean nativeUiActive();
    static native boolean nativePadActive();  // the game has its pad device (dinput.cpp)
    static native boolean nativePadAnalog();  // ... and drives with it (otherwise through keys until a restart)
    // FlatOut 2 colours in the shared hexagon / bracket-corner style: hazard yellow on black, orange when pressed.
    private static final int ACCENT = 0xffffc20e, ACCENT_DIM = 0xff7a5a08, ORANGE = 0xfff7941d, INK = 0xff0b0b0b,
            LABEL = 0xffffeab0;
    private static final int UI_POLL_MS = 100, REPEAT_FIRST_MS = 350, REPEAT_MS = 110;
    private static final float SWIPE_MIN_DP = 48;
    private static final long SWIPE_MAX_MS = 600;

    /*
     * KEY MAP: the one place that decides which keyboard key each on-screen button sends (Android keycode, SDL maps
     * it to a scancode). Verified against the game's controls screen. Game defaults: Up throttle, Down brake /
     * reverse, Left / Right steer, A / Z gear up / down, Ctrl nitro, Space handbrake, C camera, R reset,
     * L player list, PageDown look back, Esc pause / back, Enter OK.
     */
    static final int K_LEFT = KeyEvent.KEYCODE_DPAD_LEFT, K_RIGHT = KeyEvent.KEYCODE_DPAD_RIGHT,
            K_UP = KeyEvent.KEYCODE_DPAD_UP, K_DOWN = KeyEvent.KEYCODE_DPAD_DOWN,
            K_GAS = K_UP, K_BRAKE = K_DOWN,
            K_HANDBRAKE = KeyEvent.KEYCODE_SPACE, K_NITRO = KeyEvent.KEYCODE_CTRL_LEFT,
            K_RESET = KeyEvent.KEYCODE_R, K_LOOK = KeyEvent.KEYCODE_PAGE_DOWN, K_CAM = KeyEvent.KEYCODE_C,
            K_PAUSE = KeyEvent.KEYCODE_ESCAPE, K_OK = KeyEvent.KEYCODE_ENTER;

    private static final int NO_ARROW = 0, A_UP = 1, A_DOWN = 2, A_LEFT = 3, A_RIGHT = 4;

    /**
     * A round button sending one key. Its default place is a dp offset from a corner (right/bottom when the flags
     * say so), scaled with the buttons; the layout editor replaces it with a position in fractions of the view.
     */
    private static final class Button {
        final String id, label;  // id: preference / cache name
        final int keycode, arrow;
        final boolean menu;      // belongs to the menu layout (else the race layout)
        final boolean slide;     // a held pointer moving onto another sliding button switches to it
        final boolean repeat;    // auto-repeats while held (menu arrows)
        final boolean fromRight, fromBottom;
        final float dx, dy, sizeDp;
        final float fx, fy;      // fy: race height as a fraction of the view
        float customX = -1, customY = -1;
        float size = 1;  // the layout editor's per-button size factor
        float cx, cy, r;
        int pointer = -1;
        Runnable repeater;

        Button(String id, String label, int keycode, int arrow, boolean menu, boolean slide, boolean repeat,
                boolean fromRight, float dx, boolean fromBottom, float dy, float sizeDp, float fx, float fy) {
            this.id = id;
            this.label = label;
            this.keycode = keycode;
            this.arrow = arrow;
            this.menu = menu;
            this.slide = slide;
            this.repeat = repeat;
            this.fromRight = fromRight;
            this.dx = dx;
            this.fromBottom = fromBottom;
            this.dy = dy;
            this.sizeDp = sizeDp;
            this.fx = fx;
            this.fy = fy;
        }

        float dist2(float x, float y) {
            float ddx = x - cx, ddy = y - cy;
            return ddx * ddx + ddy * ddy;
        }

        boolean hit(float x, float y) {
            return dist2(x, y) <= r * r * 1.25f;
        }
    }

    /** A race button in a side column: fromRight picks the column, off moves it inwards (dp), fy is its height. */
    private static Button race(String id, String label, int key, int arrow, boolean slide, boolean fromRight,
            float off, float fy, float size) {
        return new Button(id, label, key, arrow, false, slide, false, fromRight, off, false, 0, size, 0, fy);
    }

    private static Button menuArrow(String id, int key, int arrow, float dx, float dy) {
        return new Button(id, "", key, arrow, true, false, true, false, dx, true, dy, 34, -1, -1);
    }

    // Race layout: the game draws 16:9 in the middle of a wide phone, so the buttons live in the black side bars
    // (and the corners next to them), off the car and the HUD. Left: PAUSE / RESET, the two big steering
    // buttons at the bottom. Right: CAM / LOOK, NITRO over GAS in the corner, HAND over BRAKE beside them.
    private final Button[] buttons = {
        race("S_LEFT", "", K_LEFT, A_LEFT, true, false, 0, 0.78f, 48),
        race("S_RIGHT", "", K_RIGHT, A_RIGHT, true, false, 114, 0.78f, 48),
        race("GAS", "GAS", K_GAS, NO_ARROW, true, true, 0, 0.80f, 50),
        race("BRAKE", "BRAKE", K_BRAKE, NO_ARROW, true, true, 120, 0.84f, 40),
        race("NITRO", "N2O", K_NITRO, NO_ARROW, true, true, 0, 0.48f, 32),
        race("HAND", "HAND", K_HANDBRAKE, NO_ARROW, true, true, 118, 0.56f, 32),
        race("CAM", "CAM", K_CAM, NO_ARROW, false, true, 0, 0.10f, 21),
        race("LOOK", "LOOK", K_LOOK, NO_ARROW, false, true, 0, 0.30f, 21),
        race("PAUSE", "II", K_PAUSE, NO_ARROW, false, false, 0, 0.10f, 21),
        race("RESET", "RESET", K_RESET, NO_ARROW, false, false, 0, 0.36f, 21),
        menuArrow("M_UP", K_UP, A_UP, 130, 182),
        menuArrow("M_DOWN", K_DOWN, A_DOWN, 130, 38),
        menuArrow("M_LEFT", K_LEFT, A_LEFT, 58, 110),
        menuArrow("M_RIGHT", K_RIGHT, A_RIGHT, 202, 110),
        new Button("M_OK", "OK", K_OK, NO_ARROW, true, false, false, true, 100, true, 110, 60, -1, -1),
        new Button("M_BACK", "BACK", K_PAUSE, NO_ARROW, true, false, false, true, 230, true, 80, 44, -1, -1),
    };

    // ---- settings ----
    private final SharedPreferences prefs;
    private float opacity, scale;
    private boolean vibrate, showFps, tilt;

    private static final class Setting {
        final String label, key;     // key: preference name; engine settings also go to fo2re.ini
        final String[] names;
        final int[] values;
        final boolean engine;        // read by the engine at start: needs a restart
        int index;

        Setting(String label, String key, String[] names, int[] values, boolean engine) {
            this.label = label;
            this.key = key;
            this.names = names;
            this.values = values;
            this.engine = engine;
        }

        int value() {
            return values[index];
        }
    }

    // Order matters: the S_* indices below name the ones the controls read.
    private final Setting[] settings = {
        new Setting(RoomLink.tr("Resolution", "Разрешение"), "render_height", new String[] {"540p", "720p", "900p", "1080p", "1440p", "1600p", "1800p", RoomLink.tr("Native", "Родное")},
                new int[] {540, 720, 900, 1080, 1440, 1600, 1800, 0}, true),
        new Setting(RoomLink.tr("Textures", "Текстуры"), "texture_skip_mips", new String[] {RoomLink.tr("Full", "Полные"),
                RoomLink.tr("Medium", "Средние"), RoomLink.tr("Low", "Низкие")}, new int[] {0, 1, 2}, true),
        new Setting(RoomLink.tr("FPS limit", "Лимит FPS"), "fps_limit", new String[] {RoomLink.tr("None", "Нет"), "30", "45", "60", "90", "100", "120", "144"},
                new int[] {0, 30, 45, 60, 90, 100, 120, 144}, true),
        new Setting(RoomLink.tr("Battery saver", "Экономия батареи"), "battery_saver", new String[] {RoomLink.tr("Off", "Выкл"), RoomLink.tr("On", "Вкл")}, new int[] {0, 1}, true),
        new Setting(RoomLink.tr("Screen", "Экран"), "render_max_aspect", new String[] {RoomLink.tr("Full", "Весь"), "16:9"},
                new int[] {0, 1}, true),
        new Setting(RoomLink.tr("GPU driver", "GPU-драйвер"), "gpu_driver", new String[] {RoomLink.tr("Built-in", "Встроенный"),
                RoomLink.tr("Own", "Свой")}, new int[] {0, 1}, false),
        new Setting(RoomLink.tr("Steering", "Руль"), "ui_tilt", new String[] {RoomLink.tr("Buttons", "Кнопки"), RoomLink.tr("Tilt", "Наклон")}, new int[] {0, 1}, false),
        new Setting(RoomLink.tr("Opacity", "Прозрачность"), "ui_alpha", new String[] {"30%", "45%", "60%", "80%", "100%"},
                new int[] {30, 45, 60, 80, 100}, false),
        new Setting(RoomLink.tr("Button size", "Размер кнопок"), "ui_scale", new String[] {"80%", "100%", "120%", "140%"},
                new int[] {80, 100, 120, 140}, false),
        new Setting(RoomLink.tr("Vibration", "Вибрация"), "ui_vibrate", new String[] {RoomLink.tr("Off", "Выкл"), RoomLink.tr("On", "Вкл")}, new int[] {0, 1}, false),
        new Setting(RoomLink.tr("Show FPS", "Показывать FPS"), "ui_fps", new String[] {RoomLink.tr("Off", "Выкл"), RoomLink.tr("On", "Вкл")}, new int[] {0, 1}, false),
        new Setting(RoomLink.tr("Language", "Язык"), "ui_lang", new String[] {"Русский", "English"}, new int[] {0, 1}, false),
        // DXVK: auto (2.x, or 1.10 / 1.9 where the driver needs it), the Vulkan 1.1 build, or 2.x always
        new Setting(RoomLink.tr("Renderer", "Рендер"), "dxvk_version", new String[] {RoomLink.tr("Auto", "Авто"),
                RoomLink.tr("For older GPUs", "Для старых GPU"), RoomLink.tr("Standard", "Стандартный")},
                new int[] {0, 19, 2}, true),
        new Setting(RoomLink.tr("MSAA (test)", "MSAA (тест)"), "hd_msaa",
                new String[] {RoomLink.tr("Off", "Выкл"), "2×", "4×"}, new int[] {0, 2, 4}, true),
        new Setting(RoomLink.tr("Anisotropy", "Анизотропия"), "hd_af",
                new String[] {RoomLink.tr("Game", "Игра"), "4×", "8×", "16×"}, new int[] {0, 4, 8, 16}, true),
        new Setting(RoomLink.tr("Mip bias (DXVK 2)", "LOD (DXVK 2)"), "hd_bias",
                new String[] {"0", "-0.25", "-0.5", "-0.75"}, new int[] {0, -25, -50, -75}, true),
    };
    private static final int S_MSAA = 13, S_AF = 14, S_BIAS = 15;
    // The panel's tabs (as in the other ports) and the settings (indices above) each shows, in order.
    private static final String[][] TAB_NAMES = {{"Graphics", "Графика"}, {"Controls", "Управление"},
            {"Interface", "Интерфейс"}, {"System", "Система"}};
    private static final int[][] TABS = {{0, 4, 2, 3, 1, S_MSAA, S_AF, S_BIAS}, {6, 9}, {11, 10, 7, 8}, {12, 5}};
    private int panelTab = 0;
    private final RectF[] tabRects = new RectF[TABS.length];
    private static final int S_FILL = 4, S_TILT = 6, S_OPACITY = 7, S_SCALE = 8, S_VIBRATE = 9, S_FPS = 10, S_LANG = 11;
    // -1: from the phone's language (ui_lang)
    private static final int[] DEFAULTS = {1, 2, 0, 0, 0, 1, 0, 3, 1, 1, 0, -1, 0, 0, 0, 0};
    private boolean panelOpen = false, restartNeeded = false;
    private final RectF logsRect = new RectF();  // "Send logs" in the settings panel header
    private final RectF panel = new RectF(), restartRect = new RectF(), closeRect = new RectF(),
            layoutRect = new RectF();

    // ---- layout editor ----
    private boolean editing = false;
    private final RectF doneRect = new RectF(), resetRect = new RectF();
    private final RectF smallerRect = new RectF(), biggerRect = new RectF();
    private final RectF supportRect = new RectF();  // the Telegram link in the settings panel
    private Button selected;          // the button the size buttons act on
    private Button dragButton;
    private int dragPointer = -1;
    private float dragDx, dragDy;
    private final List<RectF> leftArrows = new ArrayList<>(), rightArrows = new ArrayList<>();

    // ---- drawing ----
    private final float density;
    private final Path arrow = new Path();
    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG), edge = new Paint(Paint.ANTI_ALIAS_FLAG),
            glow = new Paint(Paint.ANTI_ALIAS_FLAG), text = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Path path = new Path();
    private boolean uiActive = true;  // the game shows a menu (polled from the host)
    private boolean padConnected;     // a pad drives the game: the buttons step aside
    private boolean padAttached;      // a real game controller is attached
    private boolean padHintShown;
    private final RectF gearRect = new RectF();
    private int gearPointer = -1;
    private final Map<Integer, Button> pointerButton = new HashMap<>();

    // menu swipe: the pointer, where and when it went down
    private int swipePointer = -1;
    private float swipeX, swipeY;
    private long swipeTime;

    // layout editor: which of the two layouts is shown
    private boolean editMenu = false;
    private final RectF setRect = new RectF();

    // tilt steering: the keys the accelerometer currently holds
    private boolean tiltLeft, tiltRight;

    public TouchControls(Context context) {
        super(context);
        density = context.getResources().getDisplayMetrics().density;
        prefs = context.getSharedPreferences("controls", Context.MODE_PRIVATE);
        for (int i = 0; i < settings.length; i++) {
            Setting s = settings[i];
            s.index = Math.max(0, Math.min(s.values.length - 1, prefs.getInt(s.key, DEFAULTS[i] >= 0 ? DEFAULTS[i] : RoomLink.ru() ? 0 : 1)));
        }
        for (Button b : buttons) {
            if (!b.repeat) continue;
            // Auto-repeat: a key up + down pair, like a keyboard's typematic repeat.
            b.repeater = new Runnable() {
                @Override
                public void run() {
                    if (b.pointer < 0) return;
                    key(b.keycode, false);
                    key(b.keycode, true);
                    postDelayed(this, REPEAT_MS);
                }
            };
        }
        loadLayout();
        applyUiSettings();
        text.setTypeface(Typeface.create("sans-serif-condensed", Typeface.BOLD));
        text.setLetterSpacing(0.08f);
        glow.setStyle(Paint.Style.STROKE);
        glow.setMaskFilter(new BlurMaskFilter(6 * density, BlurMaskFilter.Blur.NORMAL));
        text.setTextAlign(Paint.Align.CENTER);
        edge.setStyle(Paint.Style.STROKE);
        setHapticFeedbackEnabled(true);
        InputManager im = (InputManager) context.getSystemService(Context.INPUT_SERVICE);
        if (im != null) {
            im.registerInputDeviceListener(this, null);
            padAttached = findGamepad(im);
        }
        // Follow the game's menu flag, and refresh the performance overlay twice a second.
        postDelayed(new Runnable() {
            int ticks;

            @Override
            public void run() {
                pollUiMode();
                if (showFps && ++ticks % 5 == 0) invalidate();
                postDelayed(this, UI_POLL_MS);
            }
        }, UI_POLL_MS);
    }

    private void pollUiMode() {
        updatePadMode();
        boolean ui;
        try {
            ui = nativeUiActive();
        } catch (UnsatisfiedLinkError e) {
            ui = true;
        }
        if (ui == uiActive || editing) return;
        releaseAll();  // keys held in one layout must not stay down in the other
        uiActive = ui;
        placeGear(getWidth());
        invalidate();
    }

    // ---- tilt steering ----
    private void updateTiltListener() {
        SensorManager sm = (SensorManager) getContext().getSystemService(Context.SENSOR_SERVICE);
        if (sm == null) return;
        sm.unregisterListener(this);
        if (tilt && isAttachedToWindow()) {
            Sensor acc = sm.getDefaultSensor(Sensor.TYPE_ACCELEROMETER);
            if (acc != null) sm.registerListener(this, acc, SensorManager.SENSOR_DELAY_GAME);
        } else {
            setTilt(false, false);
        }
    }

    private void setTilt(boolean left, boolean right) {
        if (left != tiltLeft) key(K_LEFT, tiltLeft = left);
        if (right != tiltRight) key(K_RIGHT, tiltRight = right);
    }

    @Override
    public void onSensorChanged(SensorEvent ev) {
        if (uiActive || editing || panelOpen || padConnected) {
            setTilt(false, false);
            return;
        }
        // In landscape the screen's horizontal axis is the device's y axis, flipped between the two landscapes.
        // Positive = the right edge of the screen is lower = steer right (untested on a phone).
        int rot = ((WindowManager) getContext().getSystemService(Context.WINDOW_SERVICE)).getDefaultDisplay()
                .getRotation();
        float t = rot == Surface.ROTATION_270 ? -ev.values[1] : ev.values[1];
        final float on = 1.8f, off = 1.2f;  // m/s^2 (about 10 and 7 degrees): press / release thresholds
        setTilt(t < -(tiltLeft ? off : on), t > (tiltRight ? off : on));
    }

    @Override
    public void onAccuracyChanged(Sensor s, int accuracy) {
    }

    // Shapes are rendered once into bitmaps and then only blitted.
    private final Map<String, Bitmap> cache = new HashMap<>();
    private final Paint blit = new Paint(Paint.FILTER_BITMAP_FLAG);

    private interface Painter {
        void paint(Canvas c, float cx, float cy);
    }

    private Bitmap cached(String key, float halfSize, Painter painter) {
        Bitmap b = cache.get(key);
        if (b == null) {
            int n = (int) Math.ceil(halfSize * 2);
            b = Bitmap.createBitmap(n, n, Bitmap.Config.ARGB_8888);
            float saved = opacity;
            opacity = 1f;  // opacity is applied when blitting
            painter.paint(new Canvas(b), n / 2f, n / 2f);
            opacity = saved;
            cache.put(key, b);
        }
        return b;
    }

    private void applyUiSettings() {
        cache.clear();
        opacity = settings[S_OPACITY].value() / 100f;
        scale = settings[S_SCALE].value() / 100f;
        vibrate = settings[S_VIBRATE].value() != 0;
        showFps = settings[S_FPS].value() != 0;
        tilt = settings[S_TILT].value() != 0;
        layoutButtons(getWidth(), getHeight());
        if (isAttachedToWindow()) updateTiltListener();
    }

    private void loadLayout() {
        for (Button b : buttons) {
            b.customX = prefs.getFloat("ui5pos" + b.id + "x", -1);
            b.customY = prefs.getFloat("ui5pos" + b.id + "y", -1);
            b.size = prefs.getFloat("ui5size" + b.id, 1);
        }
    }

    private void saveLayout() {
        int w = Math.max(1, getWidth()), h = Math.max(1, getHeight());
        SharedPreferences.Editor ed = prefs.edit();
        for (Button b : buttons) {
            ed.putFloat("ui5size" + b.id, b.size);
            if (b.customX >= 0) ed.putFloat("ui5pos" + b.id + "x", b.cx / w).putFloat("ui5pos" + b.id + "y", b.cy / h);
        }
        ed.apply();
    }

    private void resetLayout() {
        SharedPreferences.Editor ed = prefs.edit();
        for (Button b : buttons) {
            b.customX = b.customY = -1;
            b.size = 1;
            ed.remove("ui5pos" + b.id + "x").remove("ui5pos" + b.id + "y").remove("ui5size" + b.id);
        }
        selected = null;
        ed.apply();
        layoutButtons(getWidth(), getHeight());
    }

    // ---- layout ----
    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        layoutButtons(w, h);
    }

    private void layoutButtons(int w, int h) {
        final float u = density * scale;
        // the black bars beside the game's 16:9 picture; no bars (or narrow ones): a column hugging the edge
        final float bar = settings[S_FILL].value() == 0 ? 0 : Math.max(0, (w - Math.min(w, h * 16f / 9f)) / 2);
        for (Button b : buttons) {
            b.r = b.sizeDp * u * b.size;
            if (b.customX >= 0) {
                b.cx = b.customX * w;
                b.cy = b.customY * h;
            } else {
                if (!b.menu) {
                    float col = Math.max(bar / 2, b.r + 8 * density) + b.dx * u;
                    b.cx = b.fromRight ? w - col : col;
                    b.cy = b.fy * h;
                } else {
                    b.cx = b.fromRight ? w - b.dx * u : b.dx * u;
                    b.cy = b.fromBottom ? h - b.dy * u : b.dy * u;
                }
            }
        }
        placeGear(w);
        float pw = Math.min(w * 0.92f, 760 * density), ph = Math.min(h * 0.94f, 400 * density);
        panel.set((w - pw) / 2, (h - ph) / 2, (w + pw) / 2, (h + ph) / 2);
    }

    /** The gear: top centre in a race (the corners hold the game's POSITION and LAP), top right in the menus. */
    private void placeGear(int w) {
        float cx = uiActive ? w - 36 * density : w * 0.5f;
        gearRect.set(cx - 22 * density, 12 * density, cx + 22 * density, 56 * density);
    }

    // ---- input to SDL ----
    private void key(int keycode, boolean down) {
        if (down) SDLActivity.onNativeKeyDown(keycode);
        else SDLActivity.onNativeKeyUp(keycode);
    }

    private void buzz() {
        if (vibrate) performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
    }

    private void press(Button b, int pointer) {
        b.pointer = pointer;
        pointerButton.put(pointer, b);
        buzz();
        key(b.keycode, true);
        if (b.repeat) postDelayed(b.repeater, REPEAT_FIRST_MS);
    }

    private void release(Button b) {
        pointerButton.remove(b.pointer);
        b.pointer = -1;
        if (b.repeat) removeCallbacks(b.repeater);
        key(b.keycode, false);
    }

    /** One tap of a key (menu swipes): the key goes up a moment later so the game sees it held for a frame. */
    private void tapKey(int keycode) {
        key(keycode, true);
        postDelayed(() -> key(keycode, false), 60);
    }


    private void releaseAll() {
        for (Button b : buttons) if (b.pointer >= 0) release(b);
        setTilt(false, false);
        swipePointer = -1;
    }

    private boolean visible(Button b) {
        return !padConnected && b.menu == uiActive && !(tilt && (b.keycode == K_LEFT || b.keycode == K_RIGHT) && !b.menu);
    }

    /** The visible free button nearest to the point (the D-pad's hit areas overlap a little). */
    private Button findButton(float x, float y, boolean slideOnly) {
        Button best = null;
        for (Button b : buttons) {
            if (!visible(b) || b.pointer >= 0 || (slideOnly && !b.slide) || !b.hit(x, y)) continue;
            if (best == null || b.dist2(x, y) < best.dist2(x, y)) best = b;
        }
        return best;
    }

    // ---- layout editor ----
    private void startEditing() {
        releaseAll();
        panelOpen = false;
        editMenu = uiActive;  // start with the layout the player is looking at
        editing = true;
    }

    private void editTouch(MotionEvent e, int action, int id, float x, float y) {
        switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN:
                if (dragPointer >= 0) break;
                if (doneRect.contains(x, y)) {
                    saveLayout();
                    editing = false;
                    buzz();
                    break;
                }
                if (resetRect.contains(x, y)) {
                    resetLayout();
                    buzz();
                    break;
                }
                if (setRect.contains(x, y)) {
                    editMenu = !editMenu;
                    selected = null;
                    buzz();
                    break;
                }
                if (selected != null && (smallerRect.contains(x, y) || biggerRect.contains(x, y))) {
                    selected.size = Math.max(0.6f, Math.min(2f, selected.size + (biggerRect.contains(x, y) ? 0.1f : -0.1f)));
                    layoutButtons(getWidth(), getHeight());
                    buzz();
                    break;
                }
                for (Button b : buttons) {
                    if (visibleInEditor(b) && b.hit(x, y)) {
                        dragButton = b;
                        dragDx = b.cx - x;
                        dragDy = b.cy - y;
                        break;
                    }
                }
                if (dragButton != null) {
                    dragPointer = id;
                    selected = dragButton;
                    buzz();
                }
                break;
            case MotionEvent.ACTION_MOVE: {
                int i = e.findPointerIndex(dragPointer);
                if (i < 0 || dragButton == null) break;
                float w = getWidth(), h = getHeight();
                dragButton.cx = Math.max(0, Math.min(w, e.getX(i) + dragDx));
                dragButton.cy = Math.max(0, Math.min(h, e.getY(i) + dragDy));
                dragButton.customX = dragButton.cx / w;
                dragButton.customY = dragButton.cy / h;
                break;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP:
            case MotionEvent.ACTION_CANCEL:
                if (action == MotionEvent.ACTION_CANCEL || id == dragPointer) {
                    dragPointer = -1;
                    dragButton = null;
                }
                break;
            default:
                break;
        }
    }

    /** The editor shows one layout at a time, whatever the game is doing. */
    private boolean visibleInEditor(Button b) {
        return b.menu == editMenu;
    }

    // ---- touch ----
    @Override
    public boolean onTouchEvent(MotionEvent e) {
        int action = e.getActionMasked();
        int index = e.getActionIndex();
        int id = e.getPointerId(index);
        float x = e.getX(index), y = e.getY(index);
        if (panelOpen) {
            if (action == MotionEvent.ACTION_UP) panelTap(x, y);
            invalidate();
            return true;
        }
        if (editing) {
            editTouch(e, action, id, x, y);
            invalidate();
            return true;
        }
        switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN: {
                if (gearRect.contains(x, y)) {
                    gearPointer = id;
                    break;
                }
                Button hit = findButton(x, y, false);
                if (hit != null) {
                    press(hit, id);
                } else if (uiActive) {
                    if (swipePointer < 0) {  // maybe a swipe: decided when the finger lifts
                        swipePointer = id;
                        swipeX = x;
                        swipeY = y;
                        swipeTime = e.getEventTime();
                    }
                }
                break;
            }
            case MotionEvent.ACTION_MOVE:
                for (int i = 0; i < e.getPointerCount(); i++) {
                    int pid = e.getPointerId(i);
                    Button held = pointerButton.get(pid);
                    if (held != null && held.slide) {
                        // Thumbs drift: move onto another cluster button to switch, off all of them to keep the last.
                        Button next = findButton(e.getX(i), e.getY(i), true);
                        if (next != null && next != held) {
                            release(held);
                            press(next, pid);
                        }
                    }
                }
                break;
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP:
                if (id == gearPointer) {
                    gearPointer = -1;
                    if (gearRect.contains(x, y)) {
                        releaseAll();
                        panelOpen = true;
                        buzz();
                    }
                } else if (pointerButton.containsKey(id)) {
                    release(pointerButton.get(id));
                } else if (id == swipePointer) {
                    swipePointer = -1;
                    float mx = x - swipeX, my = y - swipeY, min = SWIPE_MIN_DP * density;
                    if (uiActive && e.getEventTime() - swipeTime <= SWIPE_MAX_MS && mx * mx + my * my > min * min) {
                        if (Math.abs(mx) > Math.abs(my)) tapKey(mx < 0 ? K_LEFT : K_RIGHT);
                        else tapKey(my < 0 ? K_UP : K_DOWN);
                        buzz();
                    }
                }
                break;
            case MotionEvent.ACTION_CANCEL:
                releaseAll();
                gearPointer = -1;
                break;
            default:
                break;
        }
        invalidate();
        return true;
    }

    // ---- settings panel ----
    private void panelTap(float x, float y) {
        if (closeRect.contains(x, y) || !panel.contains(x, y)) {
            panelOpen = false;
            return;
        }
        if (restartNeeded && restartRect.contains(x, y)) {
            restartApp();
            return;
        }
        if (layoutRect.contains(x, y)) {
            startEditing();
            return;
        }
        for (int t = 0; t < tabRects.length; t++) {
            if (tabRects[t] != null && tabRects[t].contains(x, y)) {
                panelTab = t;
                buzz();
                return;
            }
        }
        if (logsRect.contains(x, y)) {
            LogSender.send(getContext());
            return;
        }
        if (supportRect.contains(x, y)) {
            SetupActivity.openSupport(getContext());
            return;
        }
        for (int i = 0; i < settings.length; i++) {
            int delta = leftArrows.get(i).contains(x, y) ? -1 : rightArrows.get(i).contains(x, y) ? 1 : 0;
            if (delta == 0) continue;
            Setting s = settings[i];
            s.index = (s.index + delta + s.values.length) % s.values.length;
            prefs.edit().putInt(s.key, s.index).apply();
            buzz();
            if (s.key.equals("fps_limit")) nativeSetFpsLimit(s.value());  // applies right away
            else if (s.engine || s.key.equals("ui_lang") || s.key.equals("gpu_driver")) restartNeeded = true;
            if (s.engine) writeEngineSettings();
            applyUiSettings();
            return;
        }
    }

    /** Rewrites the engine keys in fo2re.ini (next to game/), keeping every other line. */
    private void writeEngineSettings() {
        File dir = getContext().getExternalFilesDir(null);
        if (dir == null) return;
        File ini = new File(dir, "fo2re.ini");
        StringBuilder out = new StringBuilder();
        String baseConfig = "";
        try {
            if (ini.exists()) {
                for (String line : new String(Files.readAllBytes(ini.toPath()), StandardCharsets.UTF_8).split("\n")) {
                    String k = line.split("=", 2)[0].trim();
                    if (k.equalsIgnoreCase("dxvk_config")) {
                        if (line.endsWith(" # FO2-HD")) continue;
                        baseConfig = line.substring(line.indexOf('=') + 1).split("[#;]", -1)[0].trim();
                    }
                    boolean ours = false;
                    for (Setting s : settings) ours |= s.engine && s.key.equals(k);
                    if (!ours && !line.trim().isEmpty()) out.append(line).append('\n');
                }
            }
            for (Setting s : settings) {
                if (s.engine && !s.key.startsWith("hd_"))
                    out.append(s.key).append(" = ").append(s.value()).append('\n');
            }
            // The engine uses the last dxvk_config entry. Keep the original line intact
            // so returning all three overrides to default restores the user's config.
            out.append(HdOptions.line(baseConfig, settings[S_MSAA].value(),
                    settings[S_AF].value(), settings[S_BIAS].value()));
            try (FileWriter w = new FileWriter(ini)) {
                w.write(out.toString());
            }
        } catch (Exception ignored) {
            // settings stay in effect for the UI; the engine keeps its previous values
        }
    }

    private void restartApp() {
        Context ctx = getContext();
        Intent intent = new Intent(ctx, GameActivity.class);
        PendingIntent pi = PendingIntent.getActivity(ctx, 0, intent,
                PendingIntent.FLAG_CANCEL_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        AlarmManager am = (AlarmManager) ctx.getSystemService(Context.ALARM_SERVICE);
        if (am != null) am.set(AlarmManager.RTC, System.currentTimeMillis() + 400, pi);
        if (ctx instanceof Activity) ((Activity) ctx).finishAffinity();
        System.exit(0);
    }

    // ---- drawing ----
    private int alpha(int color, float a) {
        return Color.argb(Math.round(Color.alpha(color) * a * opacity), Color.red(color), Color.green(color),
                Color.blue(color));
    }

    private void hexagon(float cx, float cy, float r) {
        path.reset();
        for (int i = 0; i < 6; i++) {
            double a = Math.PI / 3 * i + Math.PI / 6;
            float px = cx + (float) Math.cos(a) * r, py = cy + (float) Math.sin(a) * r;
            if (i == 0) path.moveTo(px, py);
            else path.lineTo(px, py);
        }
        path.close();
    }

    /** Bracket corners around a rectangle. */
    private void brackets(Canvas c, RectF r, float len, Paint p) {
        c.drawLine(r.left, r.top, r.left + len, r.top, p);
        c.drawLine(r.left, r.top, r.left, r.top + len, p);
        c.drawLine(r.right, r.top, r.right - len, r.top, p);
        c.drawLine(r.right, r.top, r.right, r.top + len, p);
        c.drawLine(r.left, r.bottom, r.left + len, r.bottom, p);
        c.drawLine(r.left, r.bottom, r.left, r.bottom - len, p);
        c.drawLine(r.right, r.bottom, r.right - len, r.bottom, p);
        c.drawLine(r.right, r.bottom, r.right, r.bottom - len, p);
    }

    private void drawButton(Canvas c, Button b) {
        final boolean down = b.pointer >= 0;
        Bitmap bmp = cached(b.id + (down ? ":1:" : ":0:") + b.r, b.r + 12 * density,
                (cc, x, y) -> paintButton(cc, b, x, y, down));
        blit.setAlpha(Math.round(255 * opacity));
        c.drawBitmap(bmp, b.cx - bmp.getWidth() / 2f, b.cy - bmp.getHeight() / 2f, blit);
    }

    /** An octagon "bolt": a solid hazard-yellow ring with notches around a dark core; orange when pressed. */
    private void paintButton(Canvas c, Button b, float bx, float by, boolean down) {
        final int ring = down ? ORANGE : ACCENT;
        fill.setStyle(Paint.Style.FILL);
        octagon(bx, by, b.r);
        fill.setColor(alpha(ring, 0.92f));
        c.drawPath(path, fill);
        octagon(bx, by, b.r * 0.84f);
        fill.setColor(alpha(down ? 0xeb281400 : 0xe10e0e0e, 1f));
        c.drawPath(path, fill);
        edge.setStrokeWidth(1.6f * density);
        edge.setColor(alpha(0xff0e0e0e, 1f));
        for (int i = 0; i < 8; i++) {  // notches across the ring
            float cs = (float) Math.cos(Math.PI / 4 * i), sn = (float) Math.sin(Math.PI / 4 * i);
            c.drawLine(bx + cs * b.r * 0.84f, by + sn * b.r * 0.84f, bx + cs * b.r * 0.97f, by + sn * b.r * 0.97f, edge);
        }
        if (b.arrow != NO_ARROW) {
            fill.setColor(alpha(ring, 1f));
            drawArrow(c, bx, by, b.r * 0.40f, b.arrow);
            return;
        }
        text.setTextSize(b.r * (b.label.length() > 3 ? 0.30f : 0.38f));
        text.setColor(alpha(ring, 1f));
        c.drawText(b.label, bx, by + text.getTextSize() * 0.36f, text);
    }

    private void octagon(float cx, float cy, float r) {
        path.reset();
        for (int i = 0; i < 8; i++) {
            double a = Math.PI / 4 * i + Math.PI / 8;
            float px = cx + (float) Math.cos(a) * r, py = cy + (float) Math.sin(a) * r;
            if (i == 0) path.moveTo(px, py);
            else path.lineTo(px, py);
        }
        path.close();
    }

    /** A filled triangle (drawn, not a font glyph, so it looks the same on every device). */
    private void drawArrow(Canvas c, float x, float y, float s, int dir) {
        arrow.rewind();
        switch (dir) {
            case A_UP:
                arrow.moveTo(x, y - s);
                arrow.lineTo(x - s, y + s * 0.7f);
                arrow.lineTo(x + s, y + s * 0.7f);
                break;
            case A_DOWN:
                arrow.moveTo(x, y + s);
                arrow.lineTo(x - s, y - s * 0.7f);
                arrow.lineTo(x + s, y - s * 0.7f);
                break;
            case A_LEFT:
                arrow.moveTo(x - s, y);
                arrow.lineTo(x + s * 0.7f, y - s);
                arrow.lineTo(x + s * 0.7f, y + s);
                break;
            default:
                arrow.moveTo(x + s, y);
                arrow.lineTo(x - s * 0.7f, y - s);
                arrow.lineTo(x - s * 0.7f, y + s);
                break;
        }
        arrow.close();
        c.drawPath(arrow, fill);
    }


    /** A bracket-cornered plate with a label (settings panel and editor). */
    private void drawPill(Canvas c, RectF r, String label, boolean active) {
        fill.setStyle(Paint.Style.FILL);
        fill.setColor(alpha(active ? 0xc0f7941d : 0xa00b0b0b, 1f));
        c.drawRect(r, fill);
        edge.setStrokeWidth(1.5f * density);
        edge.setColor(alpha(ACCENT, 1f));
        brackets(c, r, 9 * density, edge);
        text.setTextSize(14 * density);
        text.setColor(alpha(LABEL, 1f));
        c.drawText(label, r.centerX(), r.centerY() + 5 * density, text);
    }

    private void drawGear(Canvas c) {
        float cx = gearRect.centerX(), cy = gearRect.centerY(), r = gearRect.width() * 0.32f;
        edge.setStrokeWidth(2.2f * density);
        edge.setColor(alpha(ACCENT, 1f));
        for (int i = 0; i < 8; i++) {
            double a = Math.PI / 4 * i;
            c.drawLine(cx + (float) Math.cos(a) * r, cy + (float) Math.sin(a) * r,
                    cx + (float) Math.cos(a) * r * 1.35f, cy + (float) Math.sin(a) * r * 1.35f, edge);
        }
        c.drawCircle(cx, cy, r, edge);
        c.drawCircle(cx, cy, r * 0.4f, edge);
    }

    private void drawPerf(Canvas c) {
        float fps, ms;
        int mem;
        try {
            fps = nativeFps();
            ms = nativeFrameMs();
            mem = nativeMemoryMiB();
        } catch (UnsatisfiedLinkError e) {
            return;
        }
        String line = String.format("%.0f FPS  %.1f MS  %d MB", fps, ms, mem);
        text.setTextSize(13 * density);
        text.setColor(fps >= 50 ? 0xff7dff7a : fps >= 28 ? 0xffffd060 : 0xffff5a4a);
        c.drawText(line, getWidth() / 2f, 78 * density, text);
    }

    private void drawPanel(Canvas c) {
        c.drawColor(0x99000000);
        fill.setStyle(Paint.Style.FILL);
        fill.setColor(0xf00b0b0b);
        c.drawRect(panel, fill);
        edge.setStrokeWidth(3 * density);
        edge.setColor(0x60ffc20e);
        c.drawRect(panel, edge);
        edge.setStrokeWidth(2 * density);
        edge.setColor(ACCENT);
        brackets(c, panel, 22 * density, edge);
        float pad = 22 * density;
        text.setTextSize(20 * density);
        text.setColor(ACCENT);
        c.drawText(RoomLink.tr("SETTINGS", "НАСТРОЙКИ"), panel.centerX(), panel.top + 36 * density, text);
        text.setTextSize(11 * density);
        text.setColor(0xffa09880);
        text.setTextAlign(Paint.Align.LEFT);
        c.drawText(SetupActivity.CREDIT, panel.left + pad, panel.top + 34 * density, text);
        text.setTextAlign(Paint.Align.RIGHT);
        text.setColor(0xffffc04d);
        String support = "Telegram: @vinterusports";
        c.drawText(support, panel.right - pad, panel.top + 34 * density, text);
        float sw = text.measureText(support);
        supportRect.set(panel.right - pad - sw - 8 * density, panel.top + 14 * density, panel.right - pad + 8 * density,
                panel.top + 44 * density);
        String logs = RoomLink.tr("Send logs", "Отправить логи");
        float lx = panel.right - pad - sw - 28 * density;
        c.drawText(logs, lx, panel.top + 34 * density, text);
        logsRect.set(lx - text.measureText(logs) - 8 * density, panel.top + 14 * density, lx + 8 * density,
                panel.top + 44 * density);
        text.setTextAlign(Paint.Align.CENTER);
        // tabs
        text.setTextAlign(Paint.Align.CENTER);
        text.setTextSize(14 * density);
        float tabTop = panel.top + 50 * density, tabH = 32 * density;
        float tabW = (panel.width() - pad * 2) / TABS.length;
        for (int t = 0; t < TABS.length; t++) {
            RectF r = new RectF(panel.left + pad + t * tabW, tabTop, panel.left + pad + (t + 1) * tabW, tabTop + tabH);
            tabRects[t] = r;
            boolean on = t == panelTab;
            text.setColor(on ? ACCENT : 0xff8a7a50);
            c.drawText(RoomLink.tr(TAB_NAMES[t][0], TAB_NAMES[t][1]), r.centerX(), r.centerY() + 5 * density, text);
            edge.setStrokeWidth((on ? 2.5f : 0.6f) * density);
            edge.setColor(on ? ACCENT : 0x40ffc20e);
            c.drawLine(r.left + 4 * density, r.bottom, r.right - 4 * density, r.bottom, edge);
        }
        // the tab's settings in two columns
        int[] shown = TABS[panelTab];
        int rows = Math.max(2, (shown.length + 1) / 2);
        float top = tabTop + tabH + 8 * density;
        float rowH = Math.min(52 * density, (panel.bottom - 70 * density - top) / rows);
        float colW = (panel.width() - pad * 3) / 2;
        leftArrows.clear();
        rightArrows.clear();
        for (int i = 0; i < settings.length; i++) {
            leftArrows.add(new RectF());
            rightArrows.add(new RectF());
        }
        float rowTextSize = Math.min(15 * density, rowH * 0.42f);
        for (int k = 0; k < shown.length; k++) {
            int i = shown[k];
            Setting s = settings[i];
            float colLeft = panel.left + pad + (k / rows) * (colW + pad), colRight = colLeft + colW;
            float y = top + rowH * (k % rows) + rowH / 2;
            text.setTextAlign(Paint.Align.LEFT);
            text.setColor(0xfff0e4c8);
            String label = s.label + (s.engine && !s.key.equals("fps_limit") ? " *" : "");
            text.setTextSize(rowTextSize);
            float available = colW - 126 * density;
            if (available > 0 && text.measureText(label) > available)
                text.setTextSize(rowTextSize * available / text.measureText(label));
            c.drawText(label, colLeft, y + 5 * density, text);
            text.setTextSize(rowTextSize);
            float vx = colRight - 62 * density;
            RectF l = new RectF(vx - 64 * density, y - rowH / 2, vx - 32 * density, y + rowH / 2);
            RectF r = new RectF(vx + 32 * density, y - rowH / 2, vx + 64 * density, y + rowH / 2);
            leftArrows.set(i, l);
            rightArrows.set(i, r);
            text.setTextAlign(Paint.Align.CENTER);
            text.setColor(ACCENT);
            c.drawText("\u2039", l.centerX(), y + 6 * density, text);
            c.drawText("\u203a", r.centerX(), y + 6 * density, text);
            text.setColor(0xffffffff);
            c.drawText(s.names[s.index], vx, y + 5 * density, text);
            edge.setStrokeWidth(0.6f * density);
            edge.setColor(0x40ffc20e);
            c.drawLine(colLeft, y + rowH / 2, colRight, y + rowH / 2, edge);
        }
        text.setTextAlign(Paint.Align.CENTER);
        float by = panel.bottom - 36 * density, pillW = 120 * density, gap = 10 * density;
        float cx = panel.centerX();
        layoutRect.set(cx - pillW - gap * 0.5f, by - 18 * density, cx - gap * 0.5f, by + 18 * density);
        drawPill(c, layoutRect, RoomLink.tr("LAYOUT", "РАСКЛАДКА"), false);
        closeRect.set(cx + pillW + gap * 1.5f, by - 18 * density, cx + pillW * 2f + gap * 1.5f, by + 18 * density);
        drawPill(c, closeRect, RoomLink.tr("CLOSE", "ЗАКРЫТЬ"), false);
        restartRect.set(cx + gap * 0.5f, by - 18 * density, cx + pillW + gap * 0.5f, by + 18 * density);
        if (restartNeeded) {
            drawPill(c, restartRect, RoomLink.tr("RESTART", "ПЕРЕЗАПУСК"), true);
        } else {
            text.setTextSize(11 * density);
            text.setColor(0xffa09880);
            c.drawText(RoomLink.tr("* after restart", "* после перезапуска"), restartRect.centerX(), by + 4 * density, text);
        }
    }

    private void drawEditor(Canvas c) {
        c.drawColor(0x66000000);
        for (Button b : buttons) {
            if (visibleInEditor(b)) drawButton(c, b);
        }
        float cx = getWidth() * 0.38f, top = 16 * density;  // left of centre: clear of the buttons on the top right
        text.setTextSize(15 * density);
        text.setColor(LABEL);
        c.drawText(RoomLink.tr("Drag the buttons, tap one to resize it", "Перетащите кнопки, нажмите для размера"), cx, top + 70 * density, text);
        resetRect.set(cx - 162 * density, top, cx - 12 * density, top + 38 * density);
        doneRect.set(cx + 12 * density, top, cx + 162 * density, top + 38 * density);
        setRect.set(cx - 332 * density, top, cx - 182 * density, top + 38 * density);
        drawPill(c, setRect, editMenu ? RoomLink.tr("MENU", "МЕНЮ") : RoomLink.tr("RACE", "ГОНКА"), false);
        drawPill(c, resetRect, RoomLink.tr("RESET", "СБРОС"), false);
        drawPill(c, doneRect, RoomLink.tr("DONE", "ГОТОВО"), true);
        if (selected != null) {
            edge.setStrokeWidth(2.5f * density);
            edge.setColor(0xffffffff);
            hexagon(selected.cx, selected.cy, selected.r + 6 * density);
            c.drawPath(path, edge);
            float y = top + 96 * density;
            smallerRect.set(cx - 150 * density, y, cx - 60 * density, y + 38 * density);
            biggerRect.set(cx + 60 * density, y, cx + 150 * density, y + 38 * density);
            drawPill(c, smallerRect, "−", false);
            drawPill(c, biggerRect, "+", false);
            text.setTextSize(15 * density);
            text.setColor(LABEL);
            c.drawText((selected.label.isEmpty() ? selected.id : selected.label) + "  " + Math.round(selected.size * 100) + "%", cx, y + 25 * density, text);
        } else {
            smallerRect.setEmpty();
            biggerRect.setEmpty();
        }
    }

    // ---- gamepads ----
    // A real controller has gamepad buttons and a stick (joystick axes). Phones list built-in devices that claim
    // SOURCE_GAMEPAD too (Xiaomi: fingerprint sensor, side keys); those have no joystick axes, and on Android 10+
    // they are not external. The host drives the game from the pad (dinput.cpp), the touch buttons hide meanwhile.
    private static boolean findGamepad(InputManager im) {
        for (int id : im.getInputDeviceIds()) {
            InputDevice d = im.getInputDevice(id);
            if (d == null || d.isVirtual()) continue;
            int sources = d.getSources();
            if ((sources & InputDevice.SOURCE_GAMEPAD) != InputDevice.SOURCE_GAMEPAD
                    || (sources & InputDevice.SOURCE_JOYSTICK) != InputDevice.SOURCE_JOYSTICK) continue;
            if (d.getMotionRange(MotionEvent.AXIS_X, InputDevice.SOURCE_JOYSTICK) == null
                    || d.getMotionRange(MotionEvent.AXIS_Y, InputDevice.SOURCE_JOYSTICK) == null) continue;
            if (Build.VERSION.SDK_INT >= 29 && !d.isExternal()) continue;
            return true;
        }
        return false;
    }

    private void updatePads() {
        InputManager im = (InputManager) getContext().getSystemService(Context.INPUT_SERVICE);
        padAttached = im != null && findGamepad(im);
        updatePadMode();
    }

    // The game reads its controller choice once, when it starts: a pad attached later plays through keys (digital
    // steering) until the next start.
    private void updatePadMode() {
        boolean active, analog;
        try {
            active = nativePadActive();
            analog = nativePadAnalog();
        } catch (UnsatisfiedLinkError e) {
            active = analog = false;
        }
        boolean pad = padAttached && active;
        if (pad && !analog && !padHintShown) {
            padHintShown = true;
            android.widget.Toast.makeText(getContext(), RoomLink.ru()
                    ? "Геймпад подключён. Аналоговый руль и вибрация — после перезапуска игры"
                    : "Gamepad connected. Analog steering and rumble after a restart of the game",
                    android.widget.Toast.LENGTH_LONG).show();
        }
        if (pad == padConnected) return;
        releaseAll();
        padConnected = pad;
        invalidate();
    }

    @Override public void onInputDeviceAdded(int id) { updatePads(); }
    @Override public void onInputDeviceRemoved(int id) { updatePads(); }
    @Override public void onInputDeviceChanged(int id) { updatePads(); }

    @Override
    protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        updateTiltListener();
    }

    @Override
    protected void onDetachedFromWindow() {
        releaseAll();
        ((SensorManager) getContext().getSystemService(Context.SENSOR_SERVICE)).unregisterListener(this);
        InputManager im = (InputManager) getContext().getSystemService(Context.INPUT_SERVICE);
        if (im != null) im.unregisterInputDeviceListener(this);
        super.onDetachedFromWindow();
    }

    @Override
    protected void onDraw(Canvas canvas) {
        if (editing) {
            drawEditor(canvas);
            return;
        }
        drawGear(canvas);
        if (showFps) drawPerf(canvas);
        for (Button b : buttons) {
            if (visible(b)) drawButton(canvas, b);
        }
        if (panelOpen) drawPanel(canvas);
    }
}
