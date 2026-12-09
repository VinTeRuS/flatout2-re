package com.flatout2re.game;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.Dialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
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

    private static final int INK = 0xff0b0b0b, ACCENT = 0xffff8a1f, DIM = 0xffa0a0a0;
    private static final long POLL_MS = 500;

    private static Activity act;
    private static Handler handler;
    private static Dialog roomDialog, askDialog;
    private static LinearLayout content;
    private static String lastSnapshot = "";
    private static String error = "";
    private static boolean polling;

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

    static boolean active() {
        return roomDialog != null || askDialog != null;
    }

    private static void poll() {
        if (act == null || act.isFinishing()) return;
        String pending = nativePending();
        if (askDialog == null && pending != null && !pending.isEmpty()) {
            String[] f = pending.split("\n")[0].split("\\|");
            if (f.length == 2) askJoin(Long.parseLong(f[0]), f[1]);
        }
        if (roomDialog != null) render(false);
    }

    private static void askJoin(long id, String tag) {
        AlertDialog d = new AlertDialog.Builder(act, android.R.style.Theme_Material_Dialog_Alert)
                .setTitle("Player " + tag + " wants to join")
                .setMessage("Compare the tag " + tag + " with the one on the joining player's screen. "
                        + "If it differs, deny.")
                .setCancelable(false)
                .setPositiveButton("Allow", (x, w) -> nativeApprove(id, true))
                .setNegativeButton("Deny", (x, w) -> nativeApprove(id, false))
                .create();
        d.setOnDismissListener(x -> askDialog = null);
        askDialog = d;
        d.show();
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
        d.setOnDismissListener(x -> {
            roomDialog = null;
            content = null;
        });
        roomDialog = d;
        lastSnapshot = "";
        d.show();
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
        String tag = s.length > 3 ? s[3] : "", ip = s.length > 4 ? s[4] : "", info = s.length > 5 ? s[5] : "";
        String code = s.length > 6 ? s[6] : "";

        content.removeAllViews();
        TextView title = text("ONLINE ROOM", 20, ACCENT, true);
        title.setGravity(Gravity.CENTER);
        content.addView(title);

        String status;
        if (state == 1 && waiting) status = "Waiting for the host to allow you. Your tag: " + tag;
        else if (state == 1) status = "Connecting...";
        else if (state == 2) status = "Connected as " + ip + (host ? " (host)" : "");
        else if (state == 3) status = "Failed" + (info.isEmpty() ? "" : ": " + info);
        else if (state == 4) status = "You were kicked from the room";
        else status = "Not in a room";
        if (!error.isEmpty()) status = error;
        TextView statusView = text(status, 15, state == 3 || state == 4 || !error.isEmpty() ? 0xffff6a5a : Color.WHITE, false);
        statusView.setGravity(Gravity.CENTER);
        content.addView(statusView, lp(10));

        boolean inRoom = state == 1 || state == 2;
        if (inRoom && host && !code.isEmpty()) {
            TextView c = text(code, 34, ACCENT, true);
            c.setTypeface(Typeface.MONOSPACE, Typeface.BOLD);
            c.setGravity(Gravity.CENTER);
            c.setTextIsSelectable(true);
            content.addView(c, lp(8));
            content.addView(button("Copy", false, v -> {
                ClipboardManager cm = (ClipboardManager) act.getSystemService(Context.CLIPBOARD_SERVICE);
                if (cm != null) cm.setPrimaryClip(ClipData.newPlainText("Room code", code));
                Toast.makeText(act, "Code copied", Toast.LENGTH_SHORT).show();
            }), lp(6));
        }

        if (state == 2) {
            content.addView(text("Players", 13, DIM, false), lp(12));
            for (String line : mem.split("\n")) {
                String[] f = line.split("\\|");
                if (f.length != 4) continue;
                long mip = Long.parseLong(f[0]);
                boolean self = f[1].equals("1");
                String path = f[2].equals("1") ? "direct" : f[2].equals("2") ? "relay" : "-";
                String row = fmtIp(mip) + (self ? "  (you)" : "") + (mip == 0x0a4d0001L ? "  host" : "") + "  "
                        + (self ? "" : path + "  " + f[3] + " ms");
                LinearLayout r = new LinearLayout(act);
                r.setOrientation(LinearLayout.HORIZONTAL);
                r.setGravity(Gravity.CENTER_VERTICAL);
                TextView t = text(row, 14, Color.WHITE, false);
                r.addView(t, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
                if (host && !self) r.addView(button("Kick", false, v -> nativeKick(mip)));
                content.addView(r, lp(4));
            }
        }

        if (!inRoom) {
            content.addView(button("Create room", true, v -> {
                error = "";
                background(() -> {
                    String c = nativeHost();
                    if (c == null) error = "Could not create a room";
                });
            }), lp(14));
            content.addView(button("Join room", true, v -> askCode()), lp(8));
        } else {
            content.addView(button("Leave room", false, v -> {
                error = "";
                background(RoomUi::nativeLeave);
            }), lp(14));
        }
        TextView hint = text("Open the room, then choose Multiplayer → LAN in the game. Everyone in the room "
                + "sees the same LAN.", 12, DIM, false);
        hint.setGravity(Gravity.CENTER);
        content.addView(hint, lp(12));
        content.addView(button("Close", false, v -> {
            if (roomDialog != null) roomDialog.dismiss();
        }), lp(10));
    }

    private static void background(Runnable r) {
        new Thread(() -> {
            r.run();
            handler.post(() -> render(true));
        }).start();
    }

    private static void askCode() {
        EditText e = new EditText(act);
        e.setSingleLine(true);
        e.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_CAP_CHARACTERS
                | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        e.setFilters(new InputFilter[] {new InputFilter.LengthFilter(12)});
        e.setHint("XXXX-XXXX");
        e.setTypeface(Typeface.MONOSPACE);
        new AlertDialog.Builder(act, android.R.style.Theme_Material_Dialog_Alert)
                .setTitle("Room code")
                .setView(e)
                .setPositiveButton("Join", (x, w) -> {
                    String c = e.getText().toString().trim();
                    error = "";
                    background(() -> {
                        if (!nativeJoin(c)) error = "That is not a valid room code";
                    });
                })
                .setNegativeButton("Cancel", null)
                .show();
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
