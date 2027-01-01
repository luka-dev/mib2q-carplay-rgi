/*
 * Held track keys (steering wheel / console) while CarPlay plays media.
 *
 * Once the iPhone has sent the car the whole rest of a track, up to about 105 s ahead, it takes
 * the next track for the current one.  A held Rewind or Fast Forward, and a position jump, then
 * show the next track while the old one plays on (seen in car logs: every hold after that point
 * failed, holds before it scrubbed).  A pause throws the sent audio away.  So with END_WINDOW_MS
 * or less left, a held key becomes: pause, position jumps of JUMP_MS while it is held (iAP2 0x5003
 * SetNowPlayingInformation, sent by the hook), play.
 *
 * Everything else reaches the phone as stock sends it: earlier in a track, while paused, a phone
 * link without 0x5003 (wired), an unknown position.  Stock ends a held PREV with "seek forward
 * released", because HardKeyDSIListener calls seek(true, false) for both keys; the phone gets an
 * empty key report for either direction.
 *
 * Holds, and what the phone reports for TRACE_MS after them, are logged as warnings so that a car
 * log has them without the verbose marker.  Titles are never logged.
 *
 * Java 1.4 / Foundation 1.1 compatible.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.input;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.framework.Log;

public class SeekHold implements CarplayBus.Listener {
    /* CarPlayDSIManager ids and states, before CarplayDSIController maps them to DSI. */
    public static final int SEEK_FORWARD = 4;
    public static final int SEEK_BACKWARD = 5;
    public static final int PRESSED = 1;

    /** Presses and releases a DSICarplay button. */
    public interface Keys { void press(int button); }
    public static final int BUTTON_PAUSE = 18;
    public static final int BUTTON_PLAY = 19;

    static final long END_WINDOW_MS = 110000L;
    static final long JUMP_MS = 10000L;
    static final long JUMP_PERIOD_MS = 700L;
    /* A forward jump stops this far from the end. */
    static final long END_MARGIN_MS = 5000L;
    static final long REPLY_MS = 1500L;     /* for the phone to report a pause or play */
    static final long SETTLE_MS = 300L;
    static final int MAX_PLAYS = 3;

    private static final String TAG = "SeekHold";
    private static final long TRACE_MS = 30000L;

    private boolean held;
    private boolean traced;
    private long lastEventMs;
    private String lastTitle = "";

    private boolean phoneTakesPosition;
    private boolean playing;
    private long durationMs;
    private long positionMs = -1L;      /* -1: unknown */
    private long positionAtMs;          /* when positionMs was right */
    private Keys keys;
    private Thread job;                 /* pause, jumps, play; null when none */
    private boolean jobHeld;            /* its key is still down */
    private boolean jobBack;
    private boolean jobTrackGone;
    private boolean ownRelease;         /* the press did not reach the phone, nor may the release */
    private long targetMs;

    public void start(Keys k) {
        keys = k;
        CarplayBus.getInstance().on(CarplayBus.EVT_SEEK_READY, this);
    }

    public synchronized void onFrame(int type, int flags, byte[] payload, int len) {
        if (type != CarplayBus.EVT_SEEK_READY || payload == null || len < 1) return;
        boolean takes = payload[0] == 1;
        if (takes == phoneTakesPosition) return;
        phoneTakesPosition = takes;
        Log.w(TAG, "phone " + (takes ? "takes" : "does not take") + " a playback position");
    }

    /** Returns true when a held key starts seeking. */
    public synchronized boolean onButton(int id, int state) {
        if (id != SEEK_FORWARD && id != SEEK_BACKWARD) return false;
        held = state == PRESSED;
        traced = true;
        lastEventMs = now();
        long at = position();
        Log.w(TAG, (id == SEEK_BACKWARD ? "backward " : "forward ") + (held ? "pressed" : "released")
            + " at " + seconds(at) + " of " + seconds(durationMs) + " s, reported "
            + (positionMs < 0L ? "never" : (lastEventMs - positionAtMs) + " ms ago"));
        return held;
    }

    /** A track key is down, or the pause, jumps and play of the last hold are not done yet. */
    public synchronized boolean isBusy() { return held || job != null; }

    /** True when this event of onButton() is dealt with here and must not reach the phone as a key. */
    public synchronized boolean takesOver(int id, int state) {
        if (id != SEEK_FORWARD && id != SEEK_BACKWARD) return false;
        if (state != PRESSED) {
            boolean own = ownRelease;
            ownRelease = false;
            jobHeld = false;
            notifyAll();
            return own;
        }
        ownRelease = false;
        if (job != null) return ownRelease = true;     /* still ending the last hold */
        long at = position();
        if (keys == null || !phoneTakesPosition || !playing || at < 0L || durationMs <= 0L
            || durationMs - at > END_WINDOW_MS) {
            positionMs = -1L;           /* the phone seeks: wait for its next report */
            return false;
        }
        targetMs = at;
        jobBack = id == SEEK_BACKWARD;
        jobHeld = true;
        jobTrackGone = false;
        ownRelease = true;
        Thread t = new Thread(new Runnable() {
            public void run() { pauseJumpPlay(); }
        }, "carplay-seek-hold");
        t.setDaemon(true);
        job = t;
        t.start();
        return true;
    }

    public synchronized void reset() {
        held = false;
        traced = false;
        lastTitle = "";
        playing = false;
        durationMs = 0L;
        positionMs = -1L;
        job = null;
        jobHeld = false;
        ownRelease = false;
        notifyAll();
    }

    public synchronized void onTrack(String title, int duration) {
        String t = title == null ? "" : title;
        durationMs = duration;
        if (t.equals(lastTitle)) return;
        lastTitle = t;
        /* A new track's first position arrives just before its title. */
        if (positionMs > 5000L || now() - positionAtMs > 1000L) positionMs = -1L;
        jobTrackGone = true;            /* the target belongs to the old track */
        notifyAll();
        trace((t.length() == 0 ? "no track" : "another track") + " of " + seconds(duration) + " s");
    }

    public synchronized void onPosition(int position) {
        positionMs = position;
        positionAtMs = now();
        trace("position " + seconds(position) + " s");
    }

    public synchronized void onPlayback(Object state, boolean isPlaying) {
        if (playing && !isPlaying) {
            positionMs = position();
            positionAtMs = now();
        } else if (!playing && isPlaying) {
            positionAtMs = now();
        }
        playing = isPlaying;
        notifyAll();
        trace("playback " + state);
    }

    /* Counts on from the last report while music plays. */
    private long position() {
        if (positionMs < 0L || !playing) return positionMs;
        long age = now() - positionAtMs;
        if (age < 0L) return -1L;       /* the clock was set back */
        long at = positionMs + age;
        return durationMs > 0L && at > durationMs ? durationMs : at;
    }

    private synchronized void pauseJumpPlay() {
        Thread me = Thread.currentThread();
        try {
            do {
                if (!pause(me)) break;
                if (job != me || jobTrackGone || !jump()) break;
                pauseFor(me, JUMP_PERIOD_MS, true);
            } while (job == me && jobHeld && !jobTrackGone);
            pauseFor(me, SETTLE_MS, false);
            for (int i = 0; i < MAX_PLAYS && job == me && !playing; i++) {
                keys.press(BUTTON_PLAY);
                awaitPlaying(me, true);
            }
            if (job == me) Log.w(TAG, playing ? "music plays again" : "music did not start again");
        } catch (InterruptedException e) {
            /* nobody interrupts it */
        } finally {
            if (job == me) job = null;
        }
    }

    /* A jump while the phone plays would hit the bug, so without a pause there is none. */
    private boolean pause(Thread me) throws InterruptedException {
        if (!playing) return true;
        keys.press(BUTTON_PAUSE);
        awaitPlaying(me, false);
        if (job != me) return false;
        if (playing) {
            Log.w(TAG, "phone did not pause");
            keys.press(BUTTON_PLAY);    /* in case the pause is only late */
            return false;
        }
        pauseFor(me, SETTLE_MS, false);
        return true;
    }

    private void awaitPlaying(Thread me, boolean want) throws InterruptedException {
        for (long left = REPLY_MS; left > 0L && job == me && playing != want; left -= 50L) wait(50L);
    }

    private void pauseFor(Thread me, long ms, boolean whileHeld) throws InterruptedException {
        for (long left = ms; left > 0L && job == me && (!whileHeld || jobHeld); left -= 50L) wait(50L);
    }

    /* False when there is nowhere left to go, or the hook is gone. */
    private boolean jump() {
        long to = jobBack ? targetMs - JUMP_MS : Math.min(targetMs + JUMP_MS, durationMs - END_MARGIN_MS);
        if (to < 0L) to = 0L;
        if (jobBack ? to >= targetMs : to <= targetMs) return false;
        targetMs = to;
        boolean sent = send((int)to);
        if (sent) {
            positionMs = to;
            positionAtMs = now();
        }
        Log.w(TAG, "jump to " + seconds(to) + " s" + (sent ? "" : " not sent"));
        return sent;
    }

    /* Overridden by the tests. */
    protected boolean send(int ms) {
        return CarplayBus.getInstance().sendBinary(CarplayBus.CMD_SEEK_TO, new byte[] {
            (byte)(ms >>> 24), (byte)(ms >>> 16), (byte)(ms >>> 8), (byte)ms });
    }

    protected long now() { return System.currentTimeMillis(); }

    private static String seconds(long ms) { return ms < 0L ? "?" : String.valueOf(ms / 1000L); }

    private void trace(String what) {
        long age = now() - lastEventMs;
        if (!traced || age < 0L || age > TRACE_MS) return;
        Log.w(TAG, "phone reports " + what + ", " + age + " ms after the last seek event, key "
            + (held ? "held" : "released"));
    }
}
