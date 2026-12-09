package com.flatout2re.game;

import java.util.Locale;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/** Deep link flatout2re://join/CODE and the language helper. The room itself lives in the game's own LAN screens. */
final class RoomLink {
    private static final Pattern LINK = Pattern.compile("flatout2re://join/([A-Za-z0-9\\-]+)", Pattern.CASE_INSENSITIVE);
    private static final Pattern CODE = Pattern.compile("(?<![A-Za-z0-9])([2-9A-HJKMNP-Za-hjkmnp-z]{4})[- ]?([2-9A-HJKMNP-Za-hjkmnp-z]{4})(?![A-Za-z0-9])");

    private RoomLink() {}

    private static native boolean nativeJoin(String code);

    /** Starts joining the room of a link (or bare code); the in-game screens show the state. */
    static void join(String raw) {
        String code = extractCode(raw);
        if (code == null) return;
        try {
            nativeJoin(code);
        } catch (UnsatisfiedLinkError e) {
            // the engine's library is not loaded yet
        }
    }

    // the settings panel's "Язык" (0 Russian, 1 English); -1: the phone's language
    private static int lang = -1;

    /** Reads the language choice; call before building any UI text. */
    static void initLang(android.content.Context ctx) {
        lang = ctx.getSharedPreferences("controls", android.content.Context.MODE_PRIVATE).getInt("ui_lang", -1);
    }

    static boolean ru() {
        return lang < 0 ? Locale.getDefault().getLanguage().equals("ru") : lang == 0;
    }

    /** English or Russian text by the chosen (else the system) language. */
    static String tr(String en, String ru) {
        return ru() ? ru : en;
    }

    /** The room code in a text (a link or a bare code in any case / spacing), as XXXX-XXXX; else null. */
    static String extractCode(String t) {
        if (t == null) return null;
        Matcher m = LINK.matcher(t);
        if (m.find()) t = m.group(1);
        m = CODE.matcher(t);
        return m.find() ? (m.group(1) + "-" + m.group(2)).toUpperCase(Locale.ROOT) : null;
    }
}
