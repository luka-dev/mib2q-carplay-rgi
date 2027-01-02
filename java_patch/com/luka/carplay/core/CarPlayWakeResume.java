/*
 * CarPlayWakeResume - an MMI switched off and on while CarPlay stays connected acts like a new
 * connection when "Auto-Play Music" is on: CarPlay opens on the Start Screen, then the music runs.
 *
 * A short standby does not end the session, so nothing that is armed per session (Start Screen,
 * Auto-Play Music) runs again, and the MMI comes back on whatever screen it showed before.
 *
 * After the wake the iPhone needs some seconds before it reacts to anything (3 to 4 s in a car
 * log).  Its first report of who has main audio shows that it does.  Without that report the
 * connection is dead: it is replaced by a new session, which does all this by itself, so nothing
 * is sent then (also seen in that log).
 * If CarPlay had main audio before, stock borrowed it for the standby and gives it back itself; the
 * iPhone then plays on (same log).  A second request in between could undo that, so the music is only
 * helped (RETURN) when a car source is playing or the car still has the audio after RETURN_MS.  Once
 * the iPhone has it, PLAY hands over to Auto-Play Music.
 * A console key or CarPlay control used after the wake, a call or Siri, and another standby keep CarPlay closed;
 * once it is open, only a car source chosen by key stops the music.
 *
 * Pure state machine: the caller supplies the clock and opens CarPlay.
 * Java 1.4 / Foundation 1.1.
 */
package com.luka.carplay.core;

import com.luka.carplay.framework.Log;

public final class CarPlayWakeResume {
    private static final String TAG = "WakeResume";

    public static final int DONE = 0, WAIT = 1, OPEN = 2, RETURN = 3, PLAY = 4;

    public static final long POLL_MS = 200L;
    /** The report comes in several parts; let the last one arrive. */
    static final long SETTLE_MS = 300L;
    static final long LIMIT_MS = 15000L;
    static final long RETURN_MS = 5000L;

    /** MMI standby began (true) or ended (false), on any thread. */
    public interface Listener { void onStandby(boolean standby); }
    private static volatile Listener listener;
    private static volatile int inputs;
    private static volatile int carKeys;

    private int generation;
    private boolean suspended;
    private boolean waiting;
    private long wakeMs;
    private long answerMs;
    private int inputsAtWake;
    private int carKeysAtWake;
    private int owner;
    private boolean opened;

    public static void setListener(Listener l) { listener = l; }

    public static void notifyStandby(boolean standby) {
        Listener l = listener;
        if (l != null) l.onStandby(standby);
    }

    /** The driver pressed or turned something: they decide what is shown. */
    public static void noteDriverInput() { inputs++; }

    /** MEDIA or RADIO went to the car. */
    public static void noteCarSourceKey() { inputs++; carKeys++; }

    /** The MMI goes into standby. */
    public synchronized void onStandby(boolean sessionActive) {
        this.waiting = false;
        this.suspended = sessionActive;
    }

    /** The MMI is back on; returns the generation for poll(), or 0 = no session went through it. */
    public synchronized int onWake(long now) {
        if (!this.suspended) return 0;
        this.suspended = false;
        this.waiting = true;
        this.wakeMs = now;
        this.answerMs = 0L;
        this.inputsAtWake = inputs;
        this.carKeysAtWake = carKeys;
        this.owner = 0;
        this.opened = false;
        if (++this.generation == 0) this.generation = 1;
        return this.generation;
    }

    /** Main audio owner as the iPhone reports it: 1 car, 2 iPhone; anything else is a partial report. */
    public synchronized void onAudioOwner(int owner, long now) {
        if (!this.waiting || (owner != 1 && owner != 2)) return;
        this.owner = owner;
        if (this.answerMs == 0L) this.answerMs = now;
    }

    /** The session ended; the next one starts from scratch. */
    public synchronized void reset() {
        this.suspended = false;
        if (this.waiting) finish("the session ended");
    }

    /** OPEN once per wake, then RETURN or PLAY once.  carSource: the MMI plays a source of its own. */
    public synchronized int poll(int gen, long now, boolean ready, boolean callOrSiri, boolean carSource) {
        if (!this.waiting || gen != this.generation) return DONE;
        if (this.opened) {
            if (carKeys != this.carKeysAtWake) return finish("a car source was chosen");
            int what = this.owner == 2 && !carSource ? PLAY
                : carSource || now - this.answerMs >= RETURN_MS ? RETURN : WAIT;
            if (what == WAIT) return WAIT;
            this.waiting = false;
            Log.w(TAG, (what == PLAY ? "the iPhone has main audio" : "main audio has to come back")
                + ", car source playing=" + carSource);
            return what;
        }
        if (inputs != this.inputsAtWake) return finish("the driver pressed something");
        if (callOrSiri) return finish("call or Siri active");
        if (now < this.wakeMs || now - this.wakeMs > LIMIT_MS) {
            return finish(this.answerMs == 0L ? "no answer from the iPhone" : "CarPlay was not ready");
        }
        if (this.answerMs == 0L || now - this.answerMs < SETTLE_MS || !ready) return WAIT;
        this.opened = true;
        Log.w(TAG, "MMI back on, iPhone answered after " + (this.answerMs - this.wakeMs) + " ms: opening CarPlay");
        return OPEN;
    }

    private int finish(String reason) {
        this.waiting = false;
        Log.w(TAG, (this.opened ? "music not started: " : "CarPlay not opened: ") + reason);
        return DONE;
    }
}
