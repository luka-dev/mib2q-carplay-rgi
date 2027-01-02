/*
 * SourceSelectionAudio: Media on the screen without the audio, while its source popup is offered.
 *
 * When Media becomes the last used application, the framework itself gives it the entertainment
 * audio (StartupState.setLastmode -> LastmodeHandler.setAudioFocusApp(terminal, app, false)),
 * before Media's own request that MediaSourceCarPlay holds back.  In a car log that started the USB
 * stick 30 ms after the MEDIA hold.  An application that asks for the audio passes true and is not
 * affected, so a chosen source plays as usual.
 *
 * LastmodeHandler runs at boot: this class needs no other one but Log.  Java 1.4 / Foundation 1.1.
 */
package com.luka.carplay.input;

import com.luka.carplay.framework.Log;

public final class SourceSelectionAudio {
    private static final int APP_MEDIA = 2;
    private static final long LIMIT_MS = 4000L;
    private static volatile boolean selecting;
    private static volatile long sinceMs;

    private SourceSelectionAudio() { }

    static void begin() {
        sinceMs = System.currentTimeMillis();
        selecting = true;
    }

    static void end() { selecting = false; }

    /** Start of LastmodeHandler.setAudioFocusApp(): true = leave the audio where it is. */
    public static boolean keep(int terminal, int app, boolean requested) {
        if (!selecting || requested || app != APP_MEDIA || terminal != 0) return false;
        long since = System.currentTimeMillis() - sinceMs;
        if (since < 0L || since > LIMIT_MS) return false;
        Log.w("MediaSource", "Media is the last used screen now, CarPlay keeps the audio");
        return true;
    }
}
