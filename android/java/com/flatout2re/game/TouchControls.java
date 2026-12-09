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
 * On-screen controls for a racing game. Everything goes into SDL as real keyboard and mouse input.
 *
 * Modes (button in the top-left corner):
 *  - MENU: a touch is a left mouse click at that point (menus are mouse-driven), plus OK (Enter) and PAUSE (Esc);
 *  - GAME: steer left / right on the left, GAS / BRAKE / NITRO / HANDBRAKE on the right, PAUSE / RESET / BACK / CAM
 *    along the top. With "Steering: tilt" the accelerometer presses the steering keys instead of the left pads.
 * The gear opens the settings panel; from there the layout editor lets the player drag every control.
 */
public class TouchControls extends View implements SensorEventListener {
    // Performance counters and the frame limiter of the native host.
    static native float nativeFps();
    static native float nativeFrameMs();
    static native int nativeMemoryMiB();
    static native void nativeSetFpsLimit(int fps);

    private static final int MOUSE_LEFT = 1;
    private static final int INK = 0xff0b0b0b, EDGE = 0xffffffff, ACCENT = 0xffff8a1f;

    /*
     * KEY MAP: the one place that decides which keyboard key each on-screen button sends (Android keycode, SDL maps
     * it to a scancode). FlatOut 2 PC defaults from memory, NOT verified against the game's controls screen.
     *   STEER L/R  Left / Right arrow      GAS    Up arrow      BRAKE  Down arrow (also reverse)
     *   HANDBRAKE  Space                   NITRO  Left Ctrl     RESET  R (reset to track)
     *   BACK       Z (look back)           CAM    C             PAUSE  Esc      OK  Enter
     */
    static final int K_LEFT = KeyEvent.KEYCODE_DPAD_LEFT, K_RIGHT = KeyEvent.KEYCODE_DPAD_RIGHT,
            K_GAS = KeyEvent.KEYCODE_DPAD_UP, K_BRAKE = KeyEvent.KEYCODE_DPAD_DOWN,
            K_HANDBRAKE = KeyEvent.KEYCODE_SPACE, K_NITRO = KeyEvent.KEYCODE_CTRL_LEFT,
            K_RESET = KeyEvent.KEYCODE_R, K_LOOK = KeyEvent.KEYCODE_PAGE_DOWN, K_CAM = KeyEvent.KEYCODE_C,
            K_PAUSE = KeyEvent.KEYCODE_ESCAPE, K_OK = KeyEvent.KEYCODE_ENTER;

    private static final int ALWAYS = 0, GAME_ONLY = 1, MENU_ONLY = 2;

    /**
     * A round button sending one key. Its default place is a dp offset from a corner (right/bottom when the flags
     * say so), scaled with the buttons; the layout editor replaces it with a position in fractions of the view.
     */
    private static final class Button {
        final String label;
        final int keycode, when;
        final boolean fromRight, fromBottom, steer;
        final float dx, dy, sizeDp;
        float customX = -1, customY = -1;
        float size = 1;  // the layout editor's per-button size factor
        float cx, cy, r;
        int pointer = -1;

        Button(String label, int keycode, boolean fromRight, float dx, boolean fromBottom, float dy, float sizeDp,
                int when) {
            this.label = label;
            this.keycode = keycode;
            this.steer = keycode == K_LEFT || keycode == K_RIGHT;
            this.fromRight = fromRight;
            this.dx = dx;
            this.fromBottom = fromBottom;
            this.dy = dy;
            this.sizeDp = sizeDp;
            this.when = when;
        }

        boolean hit(float x, float y) {
            float dx = x - cx, dy = y - cy;
            return dx * dx + dy * dy <= r * r * 1.25f;
        }
    }

    // Left thumb: two big steering pads. Right thumb: GAS big in the corner, BRAKE beside it, NITRO and HANDBRAKE
    // above. Top edge, left of the gear: PAUSE / RESET / BACK / CAM (and OK in menus).
    private final Button[] buttons = {
        new Button("<", K_LEFT, false, 105, true, 105, 72, GAME_ONLY),
        new Button(">", K_RIGHT, false, 275, true, 105, 72, GAME_ONLY),
        new Button("GAS", K_GAS, true, 100, true, 115, 78, GAME_ONLY),
        new Button("BRAKE", K_BRAKE, true, 240, true, 70, 50, GAME_ONLY),
        new Button("NITRO", K_NITRO, true, 100, true, 265, 42, GAME_ONLY),
        new Button("HAND", K_HANDBRAKE, true, 240, true, 170, 42, GAME_ONLY),
        new Button("PAUSE", K_PAUSE, true, 100, false, 33, 24, ALWAYS),
        new Button("RESET", K_RESET, true, 160, false, 33, 24, GAME_ONLY),
        new Button("BACK", K_LOOK, true, 220, false, 33, 24, GAME_ONLY),
        new Button("CAM", K_CAM, true, 280, false, 33, 24, GAME_ONLY),
        new Button("OK", K_OK, true, 160, false, 33, 24, MENU_ONLY),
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
        new Setting("Разрешение", "render_height", new String[] {"540p", "720p", "900p", "1080p"},
                new int[] {540, 720, 900, 1080}, true),
        new Setting("Лимит FPS", "fps_limit", new String[] {"30", "60"}, new int[] {30, 60}, true),
        new Setting("Руль", "ui_tilt", new String[] {"Кнопки", "Наклон"}, new int[] {0, 1}, false),
        new Setting("Прозрачность", "ui_opacity", new String[] {"30%", "45%", "60%", "80%", "100%"},
                new int[] {30, 45, 60, 80, 100}, false),
        new Setting("Размер кнопок", "ui_scale", new String[] {"80%", "100%", "120%", "140%"},
                new int[] {80, 100, 120, 140}, false),
        new Setting("Вибрация", "ui_vibrate", new String[] {"Выкл", "Вкл"}, new int[] {0, 1}, false),
        new Setting("Показывать FPS", "ui_fps", new String[] {"Выкл", "Вкл"}, new int[] {0, 1}, false),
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
    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG), edge = new Paint(Paint.ANTI_ALIAS_FLAG),
            text = new Paint(Paint.ANTI_ALIAS_FLAG);
    private boolean gameMode = false;
    private final RectF modeRect = new RectF(), gearRect = new RectF();
    private int modePointer = -1, gearPointer = -1;

    // menu pointer
    private int lookPointer = -1;
    private float lookX, lookY, lastMouseX, lastMouseY;
    private int mouseState = 0;
    private final Map<Integer, Button> pointerButton = new HashMap<>();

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
        loadLayout();
        applyUiSettings();
        text.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD));
        text.setTextAlign(Paint.Align.CENTER);
        edge.setStyle(Paint.Style.STROKE);
        setHapticFeedbackEnabled(true);
        // Refresh the performance overlay twice a second.
        postDelayed(new Runnable() {
            @Override
            public void run() {
                if (showFps) invalidate();
                postDelayed(this, 500);
            }
        }, 500);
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
        if (!gameMode || editing || panelOpen) {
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
            b.customX = prefs.getFloat("fo2pos" + b.label + "x", -1);
            b.customY = prefs.getFloat("fo2pos" + b.label + "y", -1);
            b.size = prefs.getFloat("fo2size" + b.label, 1);
        }
    }

    private void saveLayout() {
        int w = Math.max(1, getWidth()), h = Math.max(1, getHeight());
        SharedPreferences.Editor ed = prefs.edit();
        for (Button b : buttons) {
            ed.putFloat("fo2size" + b.label, b.size);
            if (b.customX >= 0) ed.putFloat("fo2pos" + b.label + "x", b.cx / w).putFloat("fo2pos" + b.label + "y", b.cy / h);
        }
        ed.apply();
    }

    private void resetLayout() {
        SharedPreferences.Editor ed = prefs.edit();
        for (Button b : buttons) {
            b.customX = b.customY = -1;
            b.size = 1;
            ed.remove("fo2pos" + b.label + "x").remove("fo2pos" + b.label + "y").remove("fo2size" + b.label);
        }
        selected = null;
        ed.apply();
        layoutButtons(getWidth(), getHeight());
    }

    // ---- layout ----
    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        layoutButtons(w, h);
        lastMouseX = w / 2f;
        lastMouseY = h / 2f;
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
        modeRect.set(14 * density, 14 * density, 110 * density, 52 * density);
        gearRect.set(w - 58 * density, 12 * density, w - 14 * density, 56 * density);
        float pw = Math.min(w * 0.92f, 760 * density), ph = Math.min(h * 0.94f, 400 * density);
        panel.set((w - pw) / 2, (h - ph) / 2, (w + pw) / 2, (h + ph) / 2);
    }

    // ---- input to SDL ----
    private void key(int keycode, boolean down) {
        if (down) SDLActivity.onNativeKeyDown(keycode);
        else SDLActivity.onNativeKeyUp(keycode);
    }

    private void mouseButton(int bit, boolean down, float x, float y) {
        if (down) mouseState |= bit;
        else mouseState &= ~bit;
        lastMouseX = x;
        lastMouseY = y;
        SDLActivity.onNativeMouse(mouseState, down ? MotionEvent.ACTION_DOWN : MotionEvent.ACTION_UP, x, y, false);
    }

    private void mouseMoveTo(float x, float y) {
        lastMouseX = x;
        lastMouseY = y;
        SDLActivity.onNativeMouse(mouseState, MotionEvent.ACTION_MOVE, x, y, false);
    }

    private void buzz() {
        if (vibrate) performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
    }

    private void press(Button b, int pointer) {
        b.pointer = pointer;
        pointerButton.put(pointer, b);
        buzz();
        key(b.keycode, true);
    }

    private void release(Button b) {
        pointerButton.remove(b.pointer);
        b.pointer = -1;
        key(b.keycode, false);
    }

    private void releaseAll() {
        for (Button b : buttons) if (b.pointer >= 0) release(b);
        setTilt(false, false);
        if (lookPointer >= 0 && !gameMode) mouseButton(MOUSE_LEFT, false, lookX, lookY);
        lookPointer = -1;
    }

    private boolean visible(Button b) {
        if (b.steer && tilt) return false;
        return b.when == ALWAYS || (b.when == GAME_ONLY) == gameMode;
    }

    // ---- layout editor ----
    private void startEditing() {
        releaseAll();
        panelOpen = false;
        gameMode = true;  // the editor shows the driving buttons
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

    /** The editor shows every driving button (and PAUSE), whatever the steering mode. */
    private boolean visibleInEditor(Button b) {
        return b.when != MENU_ONLY;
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
                if (modeRect.contains(x, y)) {
                    modePointer = id;
                    break;
                }
                Button hit = null;
                for (Button b : buttons) {
                    if (visible(b) && b.pointer < 0 && b.hit(x, y)) {
                        hit = b;
                        break;
                    }
                }
                if (hit != null) {
                    press(hit, id);
                } else if (!gameMode && lookPointer < 0) {  // menu: a tap is a mouse click
                    lookPointer = id;
                    lookX = x;
                    lookY = y;
                    mouseMoveTo(x, y);
                    mouseButton(MOUSE_LEFT, true, x, y);
                }
                break;
            }
            case MotionEvent.ACTION_MOVE:
                for (int i = 0; i < e.getPointerCount(); i++) {
                    if (e.getPointerId(i) == lookPointer) {
                        lookX = e.getX(i);
                        lookY = e.getY(i);
                        mouseMoveTo(lookX, lookY);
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
                } else if (id == modePointer) {
                    modePointer = -1;
                    if (modeRect.contains(x, y)) {
                        releaseAll();
                        gameMode = !gameMode;
                        buzz();
                    }
                } else if (pointerButton.containsKey(id)) {
                    release(pointerButton.get(id));
                } else if (id == lookPointer) {
                    lookPointer = -1;
                    mouseButton(MOUSE_LEFT, false, x, y);
                }
                break;
            case MotionEvent.ACTION_CANCEL:
                releaseAll();
                modePointer = gearPointer = -1;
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
        Bitmap bmp = cached(b.label + (down ? ":1:" : ":0:") + b.r, b.r + 4 * density,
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
        text.setTextSize(Math.min(18 * density, b.r * (b.label.length() > 4 ? 0.32f : 0.42f)));
        text.setColor(0xffffffff);
        c.drawText(b.label, bx, by + text.getTextSize() * 0.36f, text);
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
        c.drawText("НАСТРОЙКИ", panel.centerX(), panel.top + 36 * density, text);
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
        float by = panel.bottom - 36 * density, pillW = 150 * density, gap = 12 * density;
        float cx = panel.centerX();
        layoutRect.set(cx - pillW * 1.5f - gap, by - 18 * density, cx - pillW * 0.5f - gap, by + 18 * density);
        drawPill(c, layoutRect, "РАСКЛАДКА", false);
        closeRect.set(cx + pillW * 0.5f + gap, by - 18 * density, cx + pillW * 1.5f + gap, by + 18 * density);
        drawPill(c, closeRect, "ЗАКРЫТЬ", false);
        restartRect.set(cx - pillW * 0.5f, by - 18 * density, cx + pillW * 0.5f, by + 18 * density);
        if (restartNeeded) {
            drawPill(c, restartRect, "RESTART", true);
        } else {
            text.setTextSize(11 * density);
            text.setColor(0xffa0a0a0);
            c.drawText("* применяется после перезапуска", restartRect.centerX(), by + 4 * density, text);
        }
    }

    private void drawEditor(Canvas c) {
        c.drawColor(0x66000000);
        for (Button b : buttons) {
            if (visibleInEditor(b)) drawButton(c, b);
        }
        float cx = getWidth() * 0.38f, top = 16 * density;  // left of centre: clear of the buttons on the top right
        text.setTextSize(15 * density);
        text.setColor(0xffffffff);
        c.drawText("Drag the buttons, tap one to resize it", cx, top + 70 * density, text);
        resetRect.set(cx - 162 * density, top, cx - 12 * density, top + 38 * density);
        doneRect.set(cx + 12 * density, top, cx + 162 * density, top + 38 * density);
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
            c.drawText(selected.label + "  " + Math.round(selected.size * 100) + "%", cx, y + 25 * density, text);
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
        ((SensorManager) getContext().getSystemService(Context.SENSOR_SERVICE)).unregisterListener(this);
        super.onDetachedFromWindow();
    }

    @Override
    protected void onDraw(Canvas canvas) {
        if (editing) {
            drawEditor(canvas);
            return;
        }
        drawPill(canvas, modeRect, gameMode ? "GAME" : "MENU", gameMode);
        drawGear(canvas);
        if (showFps) drawPerf(canvas);
        for (Button b : buttons) {
            if (visible(b)) drawButton(canvas, b);
        }
        if (panelOpen) drawPanel(canvas);
    }
}
