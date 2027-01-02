/*
 * CarPlayMusicReturn - gives main audio back to the iPhone when a console key opens the CarPlay
 * player while the car has it.
 *
 * Opening CarPlay only asks for the screen.  When the car's own Media or Radio takes main audio,
 * stock sends TAKE.  That is for good: neither an UNTAKE nor a TAKE on open terms gave the audio
 * back in car logs, and the Play button does nothing while the iPhone has no main audio; only a
 * touch on the iPhone's own Play did.  A BORROW is different.  Stock uses it while the MMI is in
 * standby, and after the UNBORROW the iPhone took the audio and played on without any key (car
 * log).  So with "Auto-Play Music" on, the car's sources borrow main audio (borrowInstead()), and
 * opening the player ends that (RELEASE).  Music that was not running before stays paused then,
 * so Play follows once the iPhone has the audio.
 * When there is nothing to release, or the iPhone does not answer, the older way is tried: TAKE on
 * the terms of a session start (OFFER) and Play, then once more after an UNTAKE.
 *
 * The presses are part of "Auto-Play Music".  With the option off only the OFFER is sent, so that
 * the driver's own Play works.  When the iPhone has main audio already, a paused player stays
 * paused, unless the driver comes from a car source that is playing.
 * Calls, Siri, mute and a restricted media channel hold it back; a MEDIA or RADIO press that goes
 * to the car ends it.
 *
 * Pure state machine: the caller supplies the clock and sends.
 * Java 1.4 / Foundation 1.1.
 */
package com.luka.carplay.core;

import com.luka.carplay.framework.Log;

public final class CarPlayMusicReturn {
    private static final String TAG = "MusicReturn";

    public static final int DONE = 0, WAIT = 1, UNTAKE = 2, PLAY = 3, OFFER = 4, RELEASE = 5;

    public static final long POLL_MS = 200L;
    static final long PLAY_AFTER_MS = 200L;
    static final long REPRESS_MS = 1000L;
    static final long WINDOW_MS = 10000L;
    /** After a RELEASE: for the iPhone to take the audio, then to play on by itself. */
    static final long RELEASE_ANSWER_MS = 4000L, RESUME_MS = 1000L;
    static final int MAX_PRESSES = 5;
    static final int PRESSES_BEFORE_UNTAKE = 2;

    private static volatile int carKeys;

    private int generation;
    private int carKeysAtStart;
    private boolean running;
    private boolean carHasAudio;
    private int owner = -1;
    private boolean playing;
    private long startMs;
    private boolean autoPlay;
    private boolean offered;
    private boolean untaken;
    /** The car's source has main audio by BORROW. */
    private boolean borrowed;
    /** Last real owner; reports of "nobody" come in between. */
    private boolean phoneHadAudio;
    private boolean released;
    private long ownedMs;
    private long sentMs;
    private long pressMs;
    private int presses;

    /** MEDIA or RADIO went to the car. */
    static void noteCarSourceKey() { carKeys++; }

    /** Main audio owner as the iPhone reports it. */
    public synchronized void onAudioOwner(boolean phone) { this.carHasAudio = !phone; }

    /** The owner as the iPhone numbers it (1 car, 2 iPhone, anything else nobody), for the log. */
    public synchronized void onAudioOwner(int number) {
        if (number != this.owner) {
            this.owner = number;
            Log.w(TAG, "main audio owner=" + number);
        }
        if (number == 1 || number == 2) this.phoneHadAudio = number == 2;
        onAudioOwner(number == 2);
    }

    public synchronized void onPlayback(boolean nowPlaying) { this.playing = nowPlaying; }

    /** A new session or the end of one. */
    public synchronized void reset() {
        this.running = false;
        this.carHasAudio = false;
        this.owner = -1;
        this.playing = false;
        this.borrowed = false;
        this.phoneHadAudio = false;
    }

    /** The car is about to TAKE main audio for one of its sources: true = BORROW it instead. */
    public synchronized boolean borrowInstead(boolean autoPlay) {
        this.borrowed = autoPlay && (this.borrowed || this.phoneHadAudio);
        this.running = false;
        return this.borrowed;
    }

    /** The session started with main audio borrowed for the car's source (Auto-Play Music). */
    public synchronized void onStartLoan() { this.borrowed = true; }

    /** The iPhone has reported who has main audio in this session. */
    public synchronized boolean hasOwner() { return this.owner == 1 || this.owner == 2; }

    /** Some other BORROW begins (standby, a call).  If the iPhone had the audio, the loan was over. */
    public synchronized void onOtherBorrow() { if (this.phoneHadAudio) this.borrowed = false; }

    /** The MMI itself gives main audio back: true = as the end of the loan. */
    public synchronized boolean endBorrow() {
        boolean was = this.borrowed;
        this.borrowed = false;
        return was;
    }

    /** The end of some other BORROW (a call, mute) must not end that of the car's source. */
    public synchronized boolean keepBorrow() { return this.borrowed && this.carHasAudio; }

    /**
     * A key opened the CarPlay player.
     * fromCarSource: the MMI is playing a source of its own; autoPlay: the option is on.
     * Returns the generation for poll(), or 0 = nothing to do.
     */
    public synchronized int start(long now, boolean fromCarSource, boolean autoPlay) {
        this.running = false;
        if (!this.carHasAudio && !(fromCarSource && autoPlay)) {
            Log.w(TAG, "nothing to do: owner=" + this.owner + " playing=" + this.playing
                + " fromCarSource=" + fromCarSource + " autoPlay=" + autoPlay);
            return 0;
        }
        Log.w(TAG, "player opened: owner=" + this.owner + " borrowed=" + this.borrowed + " playing="
            + this.playing + " fromCarSource=" + fromCarSource + " autoPlay=" + autoPlay);
        if (this.borrowed && !autoPlay) return 0;     /* switched off since: the driver presses Play */
        if (!this.carHasAudio) this.borrowed = false;
        if (++this.generation == 0) this.generation = 1;
        this.running = true;
        this.autoPlay = autoPlay;
        this.carKeysAtStart = carKeys;
        this.startMs = now;
        this.offered = !this.carHasAudio;
        this.untaken = false;
        this.released = false;
        this.ownedMs = 0L;
        this.sentMs = now;
        this.pressMs = 0L;
        this.presses = 0;
        return this.generation;
    }

    public synchronized int poll(int gen, long now, boolean blocked) {
        if (!this.running || gen != this.generation) return DONE;
        if (carKeys != this.carKeysAtStart) return finish("the car source was chosen again");
        if (now < this.startMs || now - this.startMs > WINDOW_MS) {
            return finish("gave up, main audio owner=" + this.owner + " playing=" + this.playing
                + " blocked=" + blocked);
        }
        if (this.playing && !this.carHasAudio) return finish("music is back on the iPhone");
        if (blocked) return WAIT;
        if (this.borrowed) {
            this.borrowed = false;
            this.released = true;
            this.sentMs = now;
            Log.w(TAG, "the car's source ends its loan of main audio");
            return RELEASE;
        }
        if (this.released && this.carHasAudio && now - this.sentMs < RELEASE_ANSWER_MS) return WAIT;
        if (this.released && !this.carHasAudio && this.presses == 0) {
            if (this.ownedMs == 0L) this.ownedMs = now;
            if (now - this.ownedMs < RESUME_MS) return WAIT;
        }
        if (!this.offered && !(this.released && !this.carHasAudio)) {
            this.offered = true;
            this.released = false;
            this.sentMs = now;
            Log.w(TAG, "car has main audio, letting the iPhone take it any time");
            return OFFER;
        }
        if (!this.autoPlay) return finish("Auto-Play Music is off, no Play");
        if (this.playing || this.presses >= MAX_PRESSES) return WAIT;
        long due = this.sentMs + PLAY_AFTER_MS;
        if (this.presses > 0) due = Math.max(due, this.pressMs + REPRESS_MS);
        if (now < due) return WAIT;
        if (this.presses == PRESSES_BEFORE_UNTAKE && !this.untaken && this.carHasAudio) {
            this.untaken = true;
            this.offered = false;
            this.sentMs = now;
            Log.w(TAG, "Play had no effect, giving up the car's claim to main audio");
            return UNTAKE;
        }
        this.presses++;
        this.pressMs = now;
        Log.w(TAG, "pressing Play (" + this.presses + "), main audio owner=" + this.owner);
        return PLAY;
    }

    /** Which press the last PLAY was. */
    public synchronized int attempt() { return this.presses; }

    private int finish(String reason) {
        this.running = false;
        Log.w(TAG, "done: " + reason);
        return DONE;
    }
}
