/*
 * CarPlayMusicApp - which app a Play press would start.
 *
 * Play goes to the iPhone's Now Playing app.  After a voice message that is the messages app, and
 * the car then plays the message aloud (seen in a car).  So everything that starts the music by
 * itself asks here first: a CarPlay audio app gets Play; for any other app the iPhone is asked to
 * let the Music app play on, and when it cannot be asked, nothing is started: silence is better
 * than a private message.  An iPhone that names no app has nothing of that kind; it gets Play.
 *
 * While the car has main audio the iPhone ignores Play (every start with USB last, in car logs).
 * After PLAYS presses without effect the Music app is asked instead, if it is the playback app.
 *
 * The hook reports the app and its kind and starts the Music app (hook/media/music_app_hook.h).
 * Java 1.4 / Foundation 1.1.
 */
package com.luka.carplay.core;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.framework.Log;

public class CarPlayMusicApp implements CarplayBus.Listener {
    private static final String TAG = "MusicApp";

    /** What starts the music. */
    public static final int NOTHING = 0, PLAY = 1, MUSIC_APP = 2;

    /** Play presses before another way is tried. */
    static final int PLAYS = 2;

    /* Kinds, as in hook/media/media_nav_hook.h. */
    static final int UNKNOWN = 0, AUDIO = 1, MESSAGES = 2;

    private int kind = UNKNOWN;
    private boolean canStartMusic;
    private String app = "";
    /** The last audio app since the MMI started; stays over sessions. */
    private String lastAudioApp;

    public void start() {
        CarplayBus.getInstance().on(CarplayBus.EVT_PLAYBACK_APP, this);
    }

    public synchronized void onFrame(int type, int flags, byte[] payload, int len) {
        if (type != CarplayBus.EVT_PLAYBACK_APP || payload == null || len < 2 || len > payload.length) return;
        StringBuffer name = new StringBuffer();
        for (int i = 2; i < len; i++) name.append((char)(payload[i] & 0xFF));
        this.kind = payload[0];
        this.canStartMusic = payload[1] == 1;
        this.app = name.toString();
        if (this.kind == AUDIO) this.lastAudioApp = this.app;
        Log.w(TAG, "playback app=" + this.app + " kind=" + this.kind + " can start Music=" + this.canStartMusic);
    }

    /** The iPhone's player holds a message or memo. */
    public synchronized boolean isMessage() { return this.kind == MESSAGES; }

    /** How to start the music now; attempt counts from 1 since music last ran. */
    public synchronized int choose(int attempt) {
        int what;
        if (this.kind == UNKNOWN || this.kind == AUDIO) {
            what = attempt > PLAYS && this.canStartMusic && "com.apple.Music".equals(this.app)
                ? MUSIC_APP : PLAY;
        } else if (this.canStartMusic
                && (this.lastAudioApp == null || this.lastAudioApp.startsWith("com.apple."))) {
            what = MUSIC_APP;
        } else {
            what = NOTHING;            /* also when the driver listens with another app, like Spotify */
        }
        Log.w(TAG, (what == PLAY ? "Play" : what == MUSIC_APP ? "asking the Music app instead of Play"
            : "no Play") + ", playback app=" + this.app);
        return what;
    }
}
