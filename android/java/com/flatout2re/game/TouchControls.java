package com.flatout2re.game;

import android.app.Activity;
import android.app.AlarmManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Bitmap;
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
import android.view.HapticFeedbackConstants;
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
 *  - Race: one steering zone on the left (finger left / right of its centre = steer left / right), GAS / BRAKE /
 *    NITRO / HANDBRAKE on the right (a thumb sliding between them switches), PAUSE / RESET / CAM / LOOK on top.
 *    With "Steering: tilt" the accelerometer presses the steering keys instead of the zone.
 * The gear opens the settings panel; from there the layout editor lets the player drag every button.
 */
public class TouchControls extends View implements SensorEventListener {
    // Performance counters and the frame limiter of the native host.
    static native float nativeFps();
    static native float nativeFrameMs();
    static native int nativeMemoryMiB();
    static native void nativeSetFpsLimit(int fps);
    // True while the game shows a menu (and before the exe is running).
    static native boolean nativeUiActive();
    // The controls drawn by the native host with the game's own art (overlay.cpp): 1 ready, 0 unavailable (the
    // player's archives lack the art), -1 not tried yet. Then Java draws the controls itself.
    static native int nativeOverlayState();
    // View size, then `count` controls of 8 floats: kind, id, cx, cy, hw, hh, pressed, alpha (see overlay.cpp).
    static native void nativeOverlay(float[] data, int count);
    // The frame's place in the window when it is pillarboxed: x, y, w, h; false when it fills the window.
    static native boolean nativePresentRect(int[] out);

    private static final int INK = 0xff0b0b0b, EDGE = 0xffffffff, ACCENT = 0xffff8a1f;
    private static final int UI_POLL_MS = 100, REPEAT_FIRST_MS = 350, REPEAT_MS = 110;
    private static final float SWIPE_MIN_DP = 48;
    private static final long SWIPE_MAX_MS = 600;
    // Steering zone: the left part of the screen below the top strip; a dead band around its centre presses nothing.
    private static final float ZONE_W = 0.42f, ZONE_TOP = 0.18f, DEAD_BAND = 0.06f;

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
        float customX = -1, customY = -1;
        float size = 1;  // the layout editor's per-button size factor
        float cx, cy, r;
        int pointer = -1;
        Runnable repeater;

        Button(String id, String label, int keycode, int arrow, boolean menu, boolean slide, boolean repeat,
                boolean fromRight, float dx, boolean fromBottom, float dy, float sizeDp) {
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
        }

        float dist2(float x, float y) {
            float ddx = x - cx, ddy = y - cy;
            return ddx * ddx + ddy * ddy;
        }

        boolean hit(float x, float y) {
            return dist2(x, y) <= r * r * 1.25f;
        }
    }

    private static Button race(String id, String label, int key, boolean slide, boolean fromRight, float dx,
            boolean fromBottom, float dy, float size) {
        return new Button(id, label, key, NO_ARROW, false, slide, false, fromRight, dx, fromBottom, dy, size);
    }

    private static Button menuArrow(String id, int key, int arrow, float dx, float dy) {
        return new Button(id, "", key, arrow, true, false, true, false, dx, true, dy, 34);
    }

    // Offsets are in button units (dp * the size setting). Race: GAS big in the corner, BRAKE left of it (a bit
    // lower), NITRO above GAS, HAND above BRAKE; radii 70 / 56 / 44 leave a gap between neighbours. Top edge, left
    // of the gear: PAUSE / RESET / CAM / LOOK. Menu: D-pad bottom-left, OK big and BACK bottom-right.
    private final Button[] buttons = {
        race("GAS", "GAS", K_GAS, true, true, 80, true, 80, 70),
        race("BRAKE", "BRAKE", K_BRAKE, true, true, 205, true, 62, 56),
        race("NITRO", "NITRO", K_NITRO, true, true, 80, true, 196, 44),
        race("HAND", "HAND", K_HANDBRAKE, true, true, 205, true, 168, 44),
        race("PAUSE", "PAUSE", K_PAUSE, false, true, 100, false, 33, 24),
        race("RESET", "RESET", K_RESET, false, true, 160, false, 33, 24),
        race("CAM", "CAM", K_CAM, false, true, 220, false, 33, 24),
        race("LOOK", "LOOK", K_LOOK, false, true, 280, false, 33, 24),
        menuArrow("M_UP", K_UP, A_UP, 130, 182),
        menuArrow("M_DOWN", K_DOWN, A_DOWN, 130, 38),
        menuArrow("M_LEFT", K_LEFT, A_LEFT, 58, 110),
        menuArrow("M_RIGHT", K_RIGHT, A_RIGHT, 202, 110),
        new Button("M_OK", "OK", K_OK, NO_ARROW, true, false, false, true, 100, true, 110, 60),
        new Button("M_BACK", "BACK", K_PAUSE, NO_ARROW, true, false, false, true, 230, true, 80, 44),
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

    private final Setting[] settings = {
        new Setting(RoomLink.tr("Resolution", "Разрешение"), "render_height", new String[] {"540p", "720p", "900p", "1080p"},
                new int[] {540, 720, 900, 1080}, true),
        new Setting(RoomLink.tr("FPS limit", "Лимит FPS"), "fps_limit", new String[] {"30", "60"}, new int[] {30, 60}, true),
        new Setting(RoomLink.tr("Steering", "Руль"), "ui_tilt", new String[] {RoomLink.tr("Buttons", "Кнопки"), RoomLink.tr("Tilt", "Наклон")}, new int[] {0, 1}, false),
        new Setting(RoomLink.tr("Opacity", "Прозрачность"), "ui_opacity", new String[] {"30%", "45%", "60%", "80%", "100%"},
                new int[] {30, 45, 60, 80, 100}, false),
        new Setting(RoomLink.tr("Button size", "Размер кнопок"), "ui_scale", new String[] {"80%", "100%", "120%", "140%"},
                new int[] {80, 100, 120, 140}, false),
        new Setting(RoomLink.tr("Vibration", "Вибрация"), "ui_vibrate", new String[] {RoomLink.tr("Off", "Выкл"), RoomLink.tr("On", "Вкл")}, new int[] {0, 1}, false),
        new Setting(RoomLink.tr("Show FPS", "Показывать FPS"), "ui_fps", new String[] {RoomLink.tr("Off", "Выкл"), RoomLink.tr("On", "Вкл")}, new int[] {0, 1}, false),
    };
    private static final int[] DEFAULTS = {1, 1, 0, 1, 2, 1, 0};
    private boolean panelOpen = false, restartNeeded = false;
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
            text = new Paint(Paint.ANTI_ALIAS_FLAG);
    private boolean uiActive = true;  // the game shows a menu (polled from the host)
    private boolean nativeDraw = false;  // the native host draws the controls (see nativeOverlayState)
    private boolean overlayHidden = true;  // the native list is empty (editor / settings panel open)
    private final float[] overlayBuf = new float[2 + 32 * 8];
    private final int[] presentRect = new int[4];
    private boolean barred;  // the frame is pillarboxed: native controls must stay inside presentRect
    private static final String[] OVERLAY_LABELS = {"GAS", "BRAKE", "NITRO", "HAND", "PAUSE", "RESET", "CAM", "LOOK"};
    private final RectF gearRect = new RectF(), steerZone = new RectF();
    private int gearPointer = -1;
    private final Map<Integer, Button> pointerButton = new HashMap<>();

    // steering zone: the one pointer steering, and the key it holds (K_LEFT, K_RIGHT or 0)
    private int steerPointer = -1, steerKey = 0;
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
            s.index = Math.max(0, Math.min(s.values.length - 1, prefs.getInt(s.key, DEFAULTS[i])));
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
        text.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD));
        text.setTextAlign(Paint.Align.CENTER);
        edge.setStyle(Paint.Style.STROKE);
        setHapticFeedbackEnabled(true);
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

    private void pollOverlay() {
        if (nativeDraw) return;
        try {
            if (nativeOverlayState() != 1) return;
            barred = nativePresentRect(presentRect);
        } catch (UnsatisfiedLinkError e) {
            return;
        }
        nativeDraw = true;
        layoutButtons(getWidth(), getHeight());
        invalidate();
    }

    private void pollUiMode() {
        pollOverlay();
        boolean ui;
        try {
            ui = nativeUiActive();
        } catch (UnsatisfiedLinkError e) {
            ui = true;
        }
        if (ui == uiActive || editing) return;
        releaseAll();  // keys held in one layout must not stay down in the other
        uiActive = ui;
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
        if (uiActive || editing || panelOpen) {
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
        opacity = settings[3].value() / 100f;
        scale = settings[4].value() / 100f;
        vibrate = settings[5].value() != 0;
        showFps = settings[6].value() != 0;
        tilt = settings[2].value() != 0;
        layoutButtons(getWidth(), getHeight());
        if (isAttachedToWindow()) updateTiltListener();
    }

    private void loadLayout() {
        for (Button b : buttons) {
            b.customX = prefs.getFloat("ui2pos" + b.id + "x", -1);
            b.customY = prefs.getFloat("ui2pos" + b.id + "y", -1);
            b.size = prefs.getFloat("ui2size" + b.id, 1);
        }
    }

    private void saveLayout() {
        int w = Math.max(1, getWidth()), h = Math.max(1, getHeight());
        SharedPreferences.Editor ed = prefs.edit();
        for (Button b : buttons) {
            ed.putFloat("ui2size" + b.id, b.size);
            if (b.customX >= 0) ed.putFloat("ui2pos" + b.id + "x", b.cx / w).putFloat("ui2pos" + b.id + "y", b.cy / h);
        }
        ed.apply();
    }

    private void resetLayout() {
        SharedPreferences.Editor ed = prefs.edit();
        for (Button b : buttons) {
            b.customX = b.customY = -1;
            b.size = 1;
            ed.remove("ui2pos" + b.id + "x").remove("ui2pos" + b.id + "y").remove("ui2size" + b.id);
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
        for (Button b : buttons) {
            b.r = b.sizeDp * u * b.size;
            if (b.customX >= 0) {
                b.cx = b.customX * w;
                b.cy = b.customY * h;
            } else {
                b.cx = b.fromRight ? w - b.dx * u : b.dx * u;
                b.cy = b.fromBottom ? h - b.dy * u : b.dy * u;
            }
        }
        steerZone.set(0, h * ZONE_TOP, w * ZONE_W, h);
        if (nativeDraw && barred) {
            // The game's frame is narrower than the window and the native controls are part of the frame: keep
            // everything inside it.
            final float l = presentRect[0], t = presentRect[1], rr = l + presentRect[2], bb = t + presentRect[3];
            for (Button b : buttons) {
                b.cx = Math.max(l + b.r, Math.min(rr - b.r, b.cx));
                b.cy = Math.max(t + b.r, Math.min(bb - b.r, b.cy));
            }
            steerZone.set(l, Math.max(t, h * ZONE_TOP), l + presentRect[2] * ZONE_W, bb);
        }
        gearRect.set(w - 58 * density, 12 * density, w - 14 * density, 56 * density);
        float pw = Math.min(w * 0.92f, 760 * density), ph = Math.min(h * 0.94f, 400 * density);
        panel.set((w - pw) / 2, (h - ph) / 2, (w + pw) / 2, (h + ph) / 2);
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

    /** Holds the steering key for dir (-1 left, 1 right, 0 none), releasing the previous one first. */
    private void setSteer(int dir) {
        int k = dir < 0 ? K_LEFT : dir > 0 ? K_RIGHT : 0;
        if (k == steerKey) return;
        if (steerKey != 0) key(steerKey, false);
        steerKey = k;
        if (k != 0) key(k, true);
    }

    /** Steer by which side of the zone's centre line x is on; the dead band around it presses nothing. */
    private void steerAt(float x) {
        float c = steerZone.centerX(), dead = steerZone.width() * DEAD_BAND;
        setSteer(x < c - dead ? -1 : x > c + dead ? 1 : 0);
    }

    private void releaseAll() {
        for (Button b : buttons) if (b.pointer >= 0) release(b);
        setTilt(false, false);
        setSteer(0);
        steerPointer = swipePointer = -1;
    }

    private boolean visible(Button b) {
        return b.menu == uiActive;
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
                } else if (!tilt && steerPointer < 0 && steerZone.contains(x, y)) {
                    steerPointer = id;
                    steerAt(x);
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
                    } else if (pid == steerPointer) {
                        steerAt(e.getX(i));  // keeps steering even when the finger leaves the zone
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
                } else if (id == steerPointer) {
                    steerPointer = -1;
                    setSteer(0);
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
            else if (s.engine) restartNeeded = true;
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
        try {
            if (ini.exists()) {
                for (String line : new String(Files.readAllBytes(ini.toPath()), StandardCharsets.UTF_8).split("\n")) {
                    String k = line.split("=", 2)[0].trim();
                    boolean ours = false;
                    for (Setting s : settings) ours |= s.engine && s.key.equals(k);
                    if (!ours && !line.trim().isEmpty()) out.append(line).append('\n');
                }
            }
            for (Setting s : settings) {
                if (s.engine) out.append(s.key).append(" = ").append(s.value()).append('\n');
            }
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

    private void drawButton(Canvas c, Button b) {
        final boolean down = b.pointer >= 0;
        Bitmap bmp = cached(b.id + (down ? ":1:" : ":0:") + b.r, b.r + 4 * density,
                (cc, x, y) -> paintButton(cc, b, x, y, down));
        blit.setAlpha(Math.round(255 * opacity));
        c.drawBitmap(bmp, b.cx - bmp.getWidth() / 2f, b.cy - bmp.getHeight() / 2f, blit);
    }

    /** Translucent disc with a thin white rim; orange when pressed. */
    private void paintButton(Canvas c, Button b, float bx, float by, boolean down) {
        fill.setStyle(Paint.Style.FILL);
        fill.setColor(down ? 0xd0ff8a1f : 0x90202020);
        c.drawCircle(bx, by, b.r, fill);
        edge.setStrokeWidth(2 * density);
        edge.setColor(down ? 0xffffffff : 0xc0ffffff);
        c.drawCircle(bx, by, b.r - density, edge);
        if (b.arrow != NO_ARROW) {
            fill.setColor(0xffffffff);
            drawArrow(c, bx, by, b.r * 0.42f, b.arrow);
            return;
        }
        text.setTextSize(Math.min(18 * density, b.r * (b.label.length() > 4 ? 0.32f : 0.42f)));
        text.setColor(0xffffffff);
        c.drawText(b.label, bx, by + text.getTextSize() * 0.36f, text);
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

    /** The steering zone as two big translucent pads with the dead band between them; the held side lights up. */
    private void drawSteerPads(Canvas c) {
        float mid = steerZone.centerX(), dead = steerZone.width() * DEAD_BAND, pad = 6 * density;
        float top = steerZone.top + pad, bottom = steerZone.bottom - pad;
        for (int side = -1; side <= 1; side += 2) {
            boolean left = side < 0, down = steerKey == (left ? K_LEFT : K_RIGHT);
            RectF r = left ? new RectF(steerZone.left + pad, top, mid - dead, bottom)
                    : new RectF(mid + dead, top, steerZone.right - pad, bottom);
            fill.setStyle(Paint.Style.FILL);
            fill.setColor(alpha(down ? 0xd0ff8a1f : 0x70202020, 0.8f));
            c.drawRoundRect(r, 28 * density, 28 * density, fill);
            edge.setStrokeWidth(2 * density);
            edge.setColor(alpha(0xc0ffffff, 0.8f));
            c.drawRoundRect(r, 28 * density, 28 * density, edge);
            fill.setColor(alpha(0xffffffff, 0.9f));
            drawArrow(c, r.centerX(), r.centerY(), Math.min(r.width(), r.height()) * 0.18f, left ? A_LEFT : A_RIGHT);
        }
    }

    private void drawPill(Canvas c, RectF r, String label, boolean active) {
        fill.setStyle(Paint.Style.FILL);
        fill.setColor(alpha(active ? 0xd0ff8a1f : 0xa0202020, 1f));
        c.drawRoundRect(r, 10 * density, 10 * density, fill);
        edge.setStrokeWidth(1.5f * density);
        edge.setColor(alpha(EDGE, 1f));
        c.drawRoundRect(r, 10 * density, 10 * density, edge);
        text.setTextSize(14 * density);
        text.setColor(alpha(0xffffffff, 1f));
        c.drawText(label, r.centerX(), r.centerY() + 5 * density, text);
    }

    private void drawGear(Canvas c) {
        float cx = gearRect.centerX(), cy = gearRect.centerY(), r = gearRect.width() * 0.32f;
        edge.setStrokeWidth(2.2f * density);
        edge.setColor(alpha(EDGE, 1f));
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
        text.setTextAlign(Paint.Align.LEFT);
        text.setColor(fps >= 50 ? 0xff7dff7a : fps >= 28 ? 0xffffd060 : 0xffff5a4a);
        c.drawText(line, 16 * density, 74 * density, text);
        text.setTextAlign(Paint.Align.CENTER);
    }

    private void drawPanel(Canvas c) {
        c.drawColor(0x99000000);
        fill.setStyle(Paint.Style.FILL);
        fill.setColor(0xf00b0b0b);
        c.drawRoundRect(panel, 14 * density, 14 * density, fill);
        edge.setStrokeWidth(2 * density);
        edge.setColor(ACCENT);
        c.drawRoundRect(panel, 14 * density, 14 * density, edge);
        float pad = 22 * density;
        text.setTextSize(20 * density);
        text.setColor(ACCENT);
        c.drawText(RoomLink.tr("SETTINGS", "НАСТРОЙКИ"), panel.centerX(), panel.top + 36 * density, text);
        text.setTextSize(11 * density);
        text.setColor(0xffa0a0a0);
        text.setTextAlign(Paint.Align.LEFT);
        c.drawText(SetupActivity.CREDIT, panel.left + pad, panel.top + 34 * density, text);
        text.setTextAlign(Paint.Align.RIGHT);
        text.setColor(0xff5ab4ff);
        String support = "Telegram: @vinterusports";
        c.drawText(support, panel.right - pad, panel.top + 34 * density, text);
        float sw = text.measureText(support);
        supportRect.set(panel.right - pad - sw - 8 * density, panel.top + 14 * density, panel.right - pad + 8 * density,
                panel.top + 44 * density);
        text.setTextAlign(Paint.Align.CENTER);
        // two columns of settings
        int rows = (settings.length + 1) / 2;
        float rowH = (panel.height() - 116 * density) / rows;
        float colW = (panel.width() - pad * 3) / 2;
        float top = panel.top + 54 * density;
        leftArrows.clear();
        rightArrows.clear();
        text.setTextSize(Math.min(15 * density, rowH * 0.42f));
        for (int i = 0; i < settings.length; i++) {
            Setting s = settings[i];
            float colLeft = panel.left + pad + (i / rows) * (colW + pad), colRight = colLeft + colW;
            float y = top + rowH * (i % rows) + rowH / 2;
            text.setTextAlign(Paint.Align.LEFT);
            text.setColor(0xffe0e0e0);
            c.drawText(s.label + (s.engine && !s.key.equals("fps_limit") ? " *" : ""), colLeft, y + 5 * density, text);
            float vx = colRight - 62 * density;
            RectF l = new RectF(vx - 64 * density, y - rowH / 2, vx - 32 * density, y + rowH / 2);
            RectF r = new RectF(vx + 32 * density, y - rowH / 2, vx + 64 * density, y + rowH / 2);
            leftArrows.add(l);
            rightArrows.add(r);
            text.setTextAlign(Paint.Align.CENTER);
            text.setColor(ACCENT);
            c.drawText("<", l.centerX(), y + 6 * density, text);
            c.drawText(">", r.centerX(), y + 6 * density, text);
            text.setColor(0xffffffff);
            c.drawText(s.names[s.index], vx, y + 5 * density, text);
            edge.setStrokeWidth(0.6f * density);
            edge.setColor(0x40ffffff);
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
            text.setColor(0xffa0a0a0);
            c.drawText(RoomLink.tr("* after restart", "* после перезапуска"), restartRect.centerX(), by + 4 * density, text);
        }
    }

    private void drawEditor(Canvas c) {
        c.drawColor(0x66000000);
        if (!editMenu && !tilt) drawSteerPads(c);  // for context; the zone itself is fixed
        for (Button b : buttons) {
            if (visibleInEditor(b)) drawButton(c, b);
        }
        float cx = getWidth() * 0.38f, top = 16 * density;  // left of centre: clear of the buttons on the top right
        text.setTextSize(15 * density);
        text.setColor(0xffffffff);
        c.drawText(RoomLink.tr("Drag the buttons, tap one to resize it", "Перетащите кнопки, нажмите для размера"), cx, top + 70 * density, text);
        resetRect.set(cx - 162 * density, top, cx - 12 * density, top + 38 * density);
        doneRect.set(cx + 12 * density, top, cx + 162 * density, top + 38 * density);
        setRect.set(cx - 332 * density, top, cx - 182 * density, top + 38 * density);
        drawPill(c, setRect, editMenu ? "MENU" : "RACE", false);
        drawPill(c, resetRect, "RESET", false);
        drawPill(c, doneRect, "DONE", true);
        if (selected != null) {
            edge.setStrokeWidth(2.5f * density);
            edge.setColor(0xffffffff);
            c.drawCircle(selected.cx, selected.cy, selected.r + 6 * density, edge);
            float y = top + 96 * density;
            smallerRect.set(cx - 150 * density, y, cx - 60 * density, y + 38 * density);
            biggerRect.set(cx + 60 * density, y, cx + 150 * density, y + 38 * density);
            drawPill(c, smallerRect, "−", false);
            drawPill(c, biggerRect, "+", false);
            text.setTextSize(15 * density);
            text.setColor(0xffffffff);
            c.drawText((selected.label.isEmpty() ? selected.id : selected.label) + "  " + Math.round(selected.size * 100) + "%", cx, y + 25 * density, text);
        } else {
            smallerRect.setEmpty();
            biggerRect.setEmpty();
        }
    }

    @Override
    protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        updateTiltListener();
    }

    @Override
    protected void onDetachedFromWindow() {
        releaseAll();
        if (nativeDraw) nativeOverlay(overlayBuf, 0);
        ((SensorManager) getContext().getSystemService(Context.SENSOR_SERVICE)).unregisterListener(this);
        super.onDetachedFromWindow();
    }

    /** Hands the visible controls to the native host, which draws them with the game's art. */
    private void sendOverlay() {
        final float[] d = overlayBuf;
        int n = 0, o = 2;
        d[0] = getWidth();
        d[1] = getHeight();
        if (!uiActive && !tilt) {
            float mid = steerZone.centerX(), dead = steerZone.width() * DEAD_BAND, pad = 6 * density;
            float top = steerZone.top + pad, bottom = steerZone.bottom - pad;
            for (int side = 0; side < 2; side++) {
                float x0 = side == 0 ? steerZone.left + pad : mid + dead, x1 = side == 0 ? mid - dead : steerZone.right - pad;
                boolean down = steerKey == (side == 0 ? K_LEFT : K_RIGHT);
                o = put(d, o, 3, side, (x0 + x1) / 2, (top + bottom) / 2, (x1 - x0) / 2, (bottom - top) / 2, down);
                n++;
            }
        }
        for (Button b : buttons) {
            if (!visible(b)) continue;
            int kind = b.arrow != NO_ARROW ? 2 : b.menu ? 1 : 0, id = b.arrow;
            if (kind == 1) id = b.keycode == K_OK ? 0 : 1;
            if (kind == 0) id = Math.max(0, java.util.Arrays.asList(OVERLAY_LABELS).indexOf(b.label));
            o = put(d, o, kind, id, b.cx, b.cy, b.r, b.r, b.pointer >= 0);
            n++;
        }
        nativeOverlay(d, n);
        overlayHidden = n == 0;
    }

    private int put(float[] d, int o, int kind, int id, float cx, float cy, float hw, float hh, boolean down) {
        d[o] = kind;
        d[o + 1] = id;
        d[o + 2] = cx;
        d[o + 3] = cy;
        d[o + 4] = hw;
        d[o + 5] = hh;
        d[o + 6] = down ? 1 : 0;
        d[o + 7] = opacity;
        return o + 8;
    }

    @Override
    protected void onDraw(Canvas canvas) {
        if (nativeDraw && (editing || panelOpen)) {
            if (!overlayHidden) {
                nativeOverlay(overlayBuf, 0);
                overlayHidden = true;
            }
        }
        if (editing) {
            drawEditor(canvas);
            return;
        }
        drawGear(canvas);
        if (showFps) drawPerf(canvas);
        if (nativeDraw && !panelOpen) {
            sendOverlay();
        } else {
            if (!uiActive && !tilt) drawSteerPads(canvas);
            for (Button b : buttons) {
                if (visible(b)) drawButton(canvas, b);
            }
        }
        if (panelOpen) drawPanel(canvas);
    }
}
