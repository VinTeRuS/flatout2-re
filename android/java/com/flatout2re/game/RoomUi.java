package com.flatout2re.game;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.Dialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.media.RingtoneManager;
import android.os.Build;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.view.Window;
import android.view.WindowManager;
import java.util.Locale;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Handler;
import android.os.Looper;
import android.text.InputFilter;
import android.text.InputType;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

/**
 * The "Online room" screen: create a room (a code to give to friends) or join one, see its members, and approve or
 * deny join requests. Players then pick Multiplayer - LAN in the game itself; its sockets go through the room
 * (native vlan, see room_jni.cpp). All native calls that can block run on a worker thread.
 */
final class RoomUi {
    static native String nativeHost();
    static native boolean nativeJoin(String code);
    static native void nativeLeave();
    static native String nativeStatus();   // state, is_host, waiting, tag, self ip, info, code (one per line)
    static native String nativeMembers();  // ip|self|path|rtt per line
    static native String nativePending();  // id|tag per line
    static native void nativeApprove(long id, boolean accept);
    static native void nativeKick(long ip);

    private static final int INK = 0xff0b0b0b, ACCENT = 0xffff8a1f, DIM = 0xffa0a0a0, GOOD = 0xff5ae06a, WARN = 0xffffd23f, BAD = 0xffff6a5a;
    private static final long POLL_MS = 500;

    private static Activity act;
    private static Handler handler;
    private static Dialog roomDialog, askDialog;
    private static LinearLayout content;
    private static String lastSnapshot = "";
    private static String error = "";
    private static boolean polling;
    static boolean foreground = true;     // set by GameActivity
    private static long notifiedId = -1;  // the join request already announced (sound / notification)
    private static int memberCount, lastState;
    private static final Pattern LINK = Pattern.compile("flatout2re://join/([A-Za-z0-9\\-]+)", Pattern.CASE_INSENSITIVE);
    private static final Pattern CODE = Pattern.compile("(?<![A-Za-z0-9])([2-9A-HJKMNP-Za-hjkmnp-z]{4})[- ]?([2-9A-HJKMNP-Za-hjkmnp-z]{4})(?![A-Za-z0-9])");

    private RoomUi() {}

    /** Starts watching for join requests (host side); call once with the game's activity. */
    static void attach(Activity a) {
        act = a;
        if (polling) return;
        polling = true;
        handler = new Handler(Looper.getMainLooper());
        handler.postDelayed(new Runnable() {
            @Override
            public void run() {
                try {
                    poll();
                } catch (RuntimeException ignored) {
                    // never let the poller die
                }
                handler.postDelayed(this, POLL_MS);
            }
        }, POLL_MS);
    }

    /** English or Russian text by the system language. */
    static String tr(String en, String ru) {
        return Locale.getDefault().getLanguage().equals("ru") ? ru : en;
    }

    /** The room code in a text (a link, the share message, or a bare code in any case / spacing), as XXXX-XXXX; else null. */
    static String extractCode(String t) {
        if (t == null) return null;
        Matcher m = LINK.matcher(t);
        if (m.find()) t = m.group(1);
        m = CODE.matcher(t);
        return m.find() ? (m.group(1) + "-" + m.group(2)).toUpperCase(Locale.ROOT) : null;
    }

    /** Text of the small room badge ("● ROOM 2/8"), or "" when not in a room. */
    static String badge() {
        return lastState == 2 || lastState == 1 ? tr("● ROOM ", "● КОМНАТА ") + (lastState == 2 ? memberCount + "/8" : "…") : "";
    }

    private static SharedPreferences prefs() {
        return act.getSharedPreferences("room", Context.MODE_PRIVATE);
    }

    static void immersive(Window w) {
        if (w == null) return;
        w.getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_FULLSCREEN
                | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN);
    }

    /** Shows a dialog without bringing the system bars back, and restores immersive mode when it closes. */
    private static void show(Dialog d, Runnable onDismiss) {
        Window w = d.getWindow();
        if (w != null) w.addFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE);
        d.setOnDismissListener(x -> {
            if (onDismiss != null) onDismiss.run();
            if (act != null) immersive(act.getWindow());
        });
        d.show();
        if (w != null) {
            immersive(w);
            w.clearFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE);
        }
    }

    static boolean active() {
        return roomDialog != null || askDialog != null;
    }

    private static void poll() {
        if (act == null || act.isFinishing()) return;
        String pending = nativePending();
        if (pending != null && !pending.isEmpty()) {
            String[] f = pending.split("\n")[0].split("\\|");
            if (f.length == 2) {
                long id = Long.parseLong(f[0]);
                if (id != notifiedId) {
                    notifiedId = id;
                    alert(f[1]);
                }
                if (askDialog == null && foreground) askJoin(id, f[1]);
            }
        } else {
            notifiedId = -1;
            cancelNotification();
        }
        String[] st = nativeStatus().split("\n", -1);
        lastState = st.length > 0 ? parse(st[0]) : 0;
        int n = 0;
        for (String l : nativeMembers().split("\n")) if (!l.isEmpty()) ++n;
        memberCount = n;
        if (roomDialog != null) render(false);
    }

    /** A join request arrived: vibrate and chime, and from the background post a notification that returns to the game. */
    private static void alert(String tag) {
        try {
            Vibrator v = (Vibrator) act.getSystemService(Context.VIBRATOR_SERVICE);
            if (v != null) v.vibrate(VibrationEffect.createOneShot(300, VibrationEffect.DEFAULT_AMPLITUDE));
            RingtoneManager.getRingtone(act, RingtoneManager.getDefaultUri(RingtoneManager.TYPE_NOTIFICATION)).play();
        } catch (RuntimeException ignored) {
            // no vibrator or sound: the popup is enough
        }
        if (foreground) return;
        try {
            NotificationManager nm = (NotificationManager) act.getSystemService(Context.NOTIFICATION_SERVICE);
            nm.createNotificationChannel(new NotificationChannel("room", "Room", NotificationManager.IMPORTANCE_HIGH));
            PendingIntent pi = PendingIntent.getActivity(act, 0, new Intent(act, GameActivity.class),
                    PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
            nm.notify(1, new Notification.Builder(act, "room")
                    .setSmallIcon(android.R.drawable.ic_dialog_info)
                    .setContentTitle(tr("Player " + tag + " wants to join", "Игрок " + tag + " хочет войти"))
                    .setContentText(tr("Tap to return to the game and allow or deny", "Нажмите, чтобы вернуться в игру и решить"))
                    .setContentIntent(pi).setAutoCancel(true).build());
        } catch (RuntimeException ignored) {
            // notifications not permitted
        }
    }

    private static void cancelNotification() {
        NotificationManager nm = (NotificationManager) act.getSystemService(Context.NOTIFICATION_SERVICE);
        if (nm != null) nm.cancel(1);
    }

    private static void askJoin(long id, String tag) {
        AlertDialog d = new AlertDialog.Builder(act, android.R.style.Theme_Material_Dialog_Alert)
                .setTitle(tr("Player " + tag + " wants to join", "Игрок " + tag + " хочет войти"))
                .setMessage(tr("Compare the tag " + tag + " with the one on the joining player's screen. If it differs, deny.",
                        "Сверьте метку " + tag + " с меткой на экране входящего игрока. Если не совпадает, откажите."))
                .setCancelable(false)
                .setPositiveButton(tr("Allow", "Разрешить"), (x, w) -> nativeApprove(id, true))
                .setNegativeButton(tr("Deny", "Отклонить"), (x, w) -> nativeApprove(id, false))
                .create();
        askDialog = d;
        show(d, () -> askDialog = null);
    }

    /** Opens the room screen. */
    static void open(Activity a) {
        attach(a);
        if (roomDialog != null) return;
        Dialog d = new Dialog(a, android.R.style.Theme_Material_Dialog_NoActionBar);
        ScrollView scroll = new ScrollView(a);
        content = new LinearLayout(a);
        content.setOrientation(LinearLayout.VERTICAL);
        int p = dp(18);
        content.setPadding(p, p, p, p);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(INK);
        bg.setStroke(dp(2), ACCENT);
        bg.setCornerRadius(dp(14));
        scroll.setBackground(bg);
        scroll.addView(content);
        d.setContentView(scroll);
        roomDialog = d;
        lastSnapshot = "";
        if (Build.VERSION.SDK_INT >= 33 && a.checkSelfPermission("android.permission.POST_NOTIFICATIONS") != 0) {
            a.requestPermissions(new String[] {"android.permission.POST_NOTIFICATIONS"}, 7);
        }
        show(d, () -> {
            roomDialog = null;
            content = null;
        });
        if (d.getWindow() != null) {
            d.getWindow().setLayout((int) (a.getResources().getDisplayMetrics().widthPixels * 0.7f),
                    ViewGroup.LayoutParams.WRAP_CONTENT);
        }
        render(true);
    }

    private static int dp(float v) {
        return Math.round(v * act.getResources().getDisplayMetrics().density);
    }

    private static TextView text(String s, float sp, int color, boolean bold) {
        TextView t = new TextView(act);
        t.setText(s);
        t.setTextSize(sp);
        t.setTextColor(color);
        if (bold) t.setTypeface(Typeface.DEFAULT_BOLD);
        return t;
    }

    private static Button button(String label, boolean accent, View.OnClickListener l) {
        Button b = new Button(act);
        b.setText(label);
        b.setAllCaps(true);
        b.setTextColor(Color.WHITE);
        GradientDrawable g = new GradientDrawable();
        g.setColor(accent ? 0xd0ff8a1f : 0xff202020);
        g.setStroke(dp(1.5f), Color.WHITE);
        g.setCornerRadius(dp(10));
        b.setBackground(g);
        b.setOnClickListener(l);
        return b;
    }

    private static LinearLayout.LayoutParams lp(int top) {
        LinearLayout.LayoutParams l = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        l.topMargin = dp(top);
        return l;
    }

    /** Rebuilds the screen when something changed (or `force`). */
    private static void render(boolean force) {
        if (content == null || act == null) return;
        String st = nativeStatus(), mem = nativeMembers();
        String snap = st + "\u0001" + mem + "\u0001" + error;
        if (!force && snap.equals(lastSnapshot)) return;
        lastSnapshot = snap;
        String[] s = st.split("\n", -1);
        int state = s.length > 0 ? parse(s[0]) : 0;
        boolean host = s.length > 1 && s[1].equals("1"), waiting = s.length > 2 && s[2].equals("1");
        String tag = s.length > 3 ? s[3] : "", info = s.length > 5 ? s[5] : "";
        String code = s.length > 6 ? s[6] : "";

        content.removeAllViews();
        TextView title = text(tr("ONLINE ROOM", "ОНЛАЙН-КОМНАТА"), 20, ACCENT, true);
        title.setGravity(Gravity.CENTER);
        content.addView(title);

        String status;
        int color = Color.WHITE;
        if (!error.isEmpty()) {
            status = error;
            color = BAD;
        } else if (state == 1 && waiting) {
            status = tr("Waiting for the host to accept you\nYour tag: " + tag, "Ждём, пока хозяин вас впустит\nВаша метка: " + tag);
            color = ACCENT;
        } else if (state == 1) {
            status = tr("Connecting…", "Подключение…");
            color = ACCENT;
        } else if (state == 2) {
            status = tr("Connected — choose Multiplayer → LAN in the game", "Подключено — в игре выберите «Мультиплеер → LAN»");
            color = GOOD;
        } else if (state == 3) {
            status = tr("Connection failed", "Не удалось подключиться") + (info.isEmpty() ? "" : "\n" + info);
            color = BAD;
        } else if (state == 4) {
            status = tr("You were removed from the room", "Вас удалили из комнаты");
            color = BAD;
        } else {
            status = tr("Not in a room", "Вы не в комнате");
        }
        TextView statusView = text(status, 20, color, true);
        statusView.setGravity(Gravity.CENTER);
        content.addView(statusView, lp(10));

        boolean inRoom = state == 1 || state == 2;
        if (inRoom && !code.isEmpty()) {
            TextView c = text(code, 34, ACCENT, true);
            c.setTypeface(Typeface.MONOSPACE, Typeface.BOLD);
            c.setGravity(Gravity.CENTER);
            c.setTextIsSelectable(true);
            content.addView(c, lp(8));
            LinearLayout row = new LinearLayout(act);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.addView(button(tr("Copy", "Копировать"), false, v -> {
                ClipboardManager cm = (ClipboardManager) act.getSystemService(Context.CLIPBOARD_SERVICE);
                if (cm != null) cm.setPrimaryClip(ClipData.newPlainText("Room code", code));
                Toast.makeText(act, tr("Code copied", "Код скопирован"), Toast.LENGTH_SHORT).show();
            }), new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
            row.addView(button(tr("Share", "Поделиться"), true, v -> share(code)),
                    new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
            content.addView(row, lp(6));
        }

        if (state == 2) {
            content.addView(text(tr("Players", "Игроки"), 13, DIM, false), lp(12));
            for (String line : mem.split("\n")) {
                String[] f = line.split("\\|");
                if (f.length != 4) continue;
                long mip = Long.parseLong(f[0]);
                boolean self = f[1].equals("1");
                LinearLayout r = new LinearLayout(act);
                r.setOrientation(LinearLayout.HORIZONTAL);
                r.setGravity(Gravity.CENTER_VERTICAL);
                String name = fmtIp(mip) + (self ? tr("  (you)", "  (вы)") : "") + (mip == 0x0a4d0001L ? tr("  host", "  хозяин") : "");
                r.addView(text(name, 15, Color.WHITE, false),
                        new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
                if (!self) {
                    int rtt = parse(f[3]);
                    String path = f[2].equals("1") ? tr("direct", "напрямую") : f[2].equals("2") ? tr("via relay", "через ретранслятор") : "";
                    TextView pt = text(path + (path.isEmpty() ? "" : "  ") + rtt + " ms", 15, rtt < 80 ? GOOD : rtt < 150 ? WARN : BAD, true);
                    pt.setPadding(0, 0, dp(8), 0);
                    r.addView(pt);
                    if (host) r.addView(button(tr("Kick", "Выгнать"), false, v -> nativeKick(mip)));
                }
                content.addView(r, lp(4));
            }
        }

        String last = act == null ? "" : prefs().getString("last", "");
        if (!inRoom) {
            if (!last.isEmpty()) {
                boolean retry = state == 3 || state == 4;
                content.addView(button((retry ? tr("Retry ", "Повторить ") : tr("Rejoin ", "Вернуться ")) + last, true,
                        v -> startJoin(last)), lp(14));
            }
            content.addView(button(tr("Create room", "Создать комнату"), true, v -> {
                error = "";
                background(() -> {
                    String c = nativeHost();
                    if (c == null) error = tr("Could not create a room", "Не удалось создать комнату");
                });
            }), lp(last.isEmpty() ? 14 : 8));
            content.addView(button(tr("Join room", "Войти в комнату"), true, v -> askCode()), lp(8));
        } else {
            content.addView(button(tr("Leave room", "Выйти из комнаты"), false, v -> {
                error = "";
                background(RoomUi::nativeLeave);
            }), lp(14));
        }
        TextView hint = text(tr("Open the room, then choose Multiplayer → LAN in the game. Everyone in the room sees the same LAN.",
                "Откройте комнату, затем в игре выберите «Мультиплеер → LAN». Все в комнате видят одну сеть."), 12, DIM, false);
        hint.setGravity(Gravity.CENTER);
        content.addView(hint, lp(12));
        content.addView(button(tr("Close", "Закрыть"), false, v -> {
            if (roomDialog != null) roomDialog.dismiss();
        }), lp(10));
    }

    private static void share(String code) {
        String msg = tr("FlatOut 2: join my room " + code + " — open the game → ONLINE → Join, or tap flatout2re://join/" + code,
                "FlatOut 2: заходи в мою комнату " + code + " — открой игру → ONLINE → Войти, или нажми flatout2re://join/" + code);
        Intent i = new Intent(Intent.ACTION_SEND).setType("text/plain").putExtra(Intent.EXTRA_TEXT, msg);
        act.startActivity(Intent.createChooser(i, tr("Share room", "Поделиться комнатой")));
    }

    private static void background(Runnable r) {
        new Thread(() -> {
            r.run();
            handler.post(() -> render(true));
        }).start();
    }

    /** Joins a room (code in any form); remembers it for "Rejoin". */
    static void startJoin(String raw) {
        String c = extractCode(raw);
        error = "";
        if (c == null) {
            error = tr("That is not a valid room code", "Это не код комнаты");
            if (roomDialog != null) render(true);
            return;
        }
        prefs().edit().putString("last", c).apply();
        background(() -> {
            if (!nativeJoin(c)) error = tr("That is not a valid room code", "Это не код комнаты");
        });
    }

    /** A flatout2re://join/CODE link (or the share text): opens the room screen and joins at once. */
    static void joinFromLink(Activity a, String raw) {
        attach(a);
        if (extractCode(raw) == null) return;
        String[] s = nativeStatus().split("\n", -1);
        open(a);
        if (s.length > 0 && (parse(s[0]) == 1 || parse(s[0]) == 2)) {
            Toast.makeText(a, tr("Leave the current room first", "Сначала выйдите из текущей комнаты"), Toast.LENGTH_LONG).show();
            return;
        }
        startJoin(raw);
    }

    private static void askCode() {
        EditText e = new EditText(act);
        e.setSingleLine(true);
        e.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_CAP_CHARACTERS
                | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        e.setFilters(new InputFilter[] {new InputFilter.LengthFilter(200)});
        e.setHint("XXXX-XXXX");
        e.setTypeface(Typeface.MONOSPACE);
        try {
            ClipboardManager cm = (ClipboardManager) act.getSystemService(Context.CLIPBOARD_SERVICE);
            if (cm != null && cm.hasPrimaryClip() && cm.getPrimaryClip().getItemCount() > 0) {
                String code = extractCode(String.valueOf(cm.getPrimaryClip().getItemAt(0).coerceToText(act)));
                if (code != null) e.setText(code);
            }
        } catch (RuntimeException ignored) {
            // clipboard not readable: start empty
        }
        AlertDialog d = new AlertDialog.Builder(act, android.R.style.Theme_Material_Dialog_Alert)
                .setTitle(tr("Room code", "Код комнаты"))
                .setView(e)
                .setPositiveButton(tr("Join", "Войти"), (x, w) -> startJoin(e.getText().toString()))
                .setNegativeButton(tr("Cancel", "Отмена"), null)
                .create();
        show(d, null);
    }

    private static String fmtIp(long ip) {
        return ((ip >> 24) & 255) + "." + ((ip >> 16) & 255) + "." + ((ip >> 8) & 255) + "." + (ip & 255);
    }

    private static int parse(String s) {
        try {
            return Integer.parseInt(s.trim());
        } catch (NumberFormatException e) {
            return 0;
        }
    }
}
