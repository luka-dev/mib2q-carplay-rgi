/*
 * CarPlayAutoPlay - "Auto-Play Music": make sure music runs after CarPlay connects.
 *
 * Normally the iPhone alone decides whether it resumes.  With the option on, every new session,
 * whatever the car played last, gets a Play button press when
 *   - the iPhone has not started playing GRACE_MS after the session became active, or
 *     QUIET_MS after it took main audio and reported that it is not playing, or
 *   - it started but stopped again within SETTLED_MS, without any driver input just before
 *     (seen in a car: the iPhone resumes and pauses itself about a second later, while it still
 *     owns main audio and no key was sent; a car source taking the focus late does it too), or
 *   - it stopped later, but within WATCH_MS of starting, with no driver input, call, Siri or mute
 *     to explain it; only once, so a second stop from the phone itself stands, or
 *   - it stopped within OPEN_MS of a console key opening a CarPlay screen: the key asks for
 *     the player, not for a pause.
 * At most MAX_PRESSES per session and only within WINDOW_MS, or the watch time.  Presses
 * without effect are spaced further and further apart: a slow connection may not take them yet.
 * Any other stop of music that has run for SETTLED_MS is the driver's.  Calls, Siri, mute and a
 * paused or restricted media channel only postpone it.  So does a held track key: a Play press
 * would end the hold, but music that the hold leaves paused is started once the key is up (seen in
 * a car: the iPhone paused in a hold 2 s after connecting and stayed paused).  A MEDIA or RADIO press that goes to the
 * car ends it: the driver wants that source.  Once the iPhone had main audio and the car took it
 * back, nothing is pressed until the iPhone has it again: the driver picked a car source on the
 * screen, and the iPhone does not react to Play then anyway (seen in a car).  Decisions are logged as warnings, so a normal
 * start records them without the verbose marker.
 *
 * One exception: when the car takes it before any music has played, and the driver has done nothing,
 * it is the last source of the car starting late.  That does not count, so it is taken back, once.
 *
 * Nothing is pressed while the phone's Bluetooth audio is still closing (at most BLUETOOTH_MS, and
 * only until the driver does something): the iPhone pauses the music when it closes, or plays into
 * it unheard (both seen in a car).
 *
 * "Play" is the caller's CarPlayMusicApp: it never starts a voice message.  When the iPhone resumes
 * one by itself, stopMessage() ends it and the music is started instead; not when the driver has
 * done anything in CarPlay since it connected.  The iPhone sends a message as speech, like Siri
 * (seen in a car), so with a message in its player speech holds nothing back: messageSpeaks().
 *
 * Pure state machine: the caller supplies the clock and presses the button.
 * Java 1.4 / Foundation 1.1.
 */
package com.luka.carplay.core;

import com.luka.carplay.framework.Log;

public final class CarPlayAutoPlay {
    private static final String TAG = "AutoPlay";

    public static final int DONE = 0;
    public static final int WAIT = 1;
    public static final int PLAY = 2;
    /** The car took main audio before any music ran: get it back (CarPlayMusicReturn). */
    public static final int RECLAIM = 3;

    public static final long POLL_MS = 200L;
    static final long ACTIVATE_LIMIT_MS = 90000L;
    static final long GRACE_MS = 4000L;
    /** The iPhone said it is not playing and has reported nothing since for this long. */
    static final long QUIET_MS = 1000L;
    static final long SETTLED_MS = 3000L;
    static final long STOP_DELAY_MS = 200L;
    static final long REPRESS_MS = 1500L;
    static final long WINDOW_MS = 15000L;
    static final long INPUT_MS = 1000L;
    static final long OPEN_MS = 1500L;
    static final long OPEN_WINDOW_MS = 5000L;
    static final int MAX_PRESSES = 5;
    /** Music that starts is watched this long, as the iPhone can also pause itself later on. */
    static final long WATCH_MS = 15000L;
    /** A call, Siri or mute this shortly before a later stop explains it. */
    static final long EXPLAINED_MS = 3000L;

    /** The iPhone gets this long after a held track key to play on by itself. */
    static final long SEEK_SETTLE_MS = 1000L;

    /** A message plays this long before it is stopped: app and state are reported apart. */
    static final long MESSAGE_MS = 400L;
    /** Pause again when it had no effect, or when the message starts anew. */
    static final long MESSAGE_REPEAT_MS = 1000L;
    static final int MAX_MESSAGE_STOPS = 3;

    /** The owner is reported as "nobody" for some ms on many changes. */
    static final long RECLAIM_MS = 600L;

    /** Bluetooth services took up to 8 s after ACTIVE to close. */
    static final long BLUETOOTH_MS = 10000L;
    static final long BLUETOOTH_SETTLE_MS = 300L;
    /** At a cold start the phone's Bluetooth audio came up 0.05 to 0.2 s after ACTIVE. */
    static final long BLUETOOTH_APPEAR_MS = 1000L;

    private static volatile long lastInputMs;
    private static volatile boolean carSourceKey;
    /** Armed and nothing has played yet: the car's audio is about to go to the iPhone. */
    private static volatile boolean pending;

    private int generation;
    private boolean armed;
    private boolean reported;
    private boolean everBlocked;
    private boolean playing;
    private boolean stopped;
    private long armedMs;
    private long activeMs;
    private long playingMs;
    private long stoppedMs;
    private long reportedMs;
    private long pressedMs;
    private long openedMs;
    private long untilMs;
    private int presses;
    private int tries;                /* presses since music last ran */
    private boolean audioOwned;
    private boolean everOwned;
    private boolean seeking;
    private long seekEndMs;
    private long audioOwnedMs;
    private long blockedMs;
    private boolean everPlayed;
    private boolean lateStop;
    private boolean lateStopUsed;
    private boolean message;          /* the player holds one, and the driver has done nothing */
    private boolean phonePlaying;     /* as reported; "playing" is false once a message is paused */
    private int messageStops;
    private long messageStoppedMs;
    private boolean reclaimed;
    private boolean bluetooth;
    private long bluetoothEndMs;
    private boolean bluetoothSeen;

    /** The driver touched, turned or pressed something that goes to CarPlay. */
    public static void noteUserInput() {
        lastInputMs = System.currentTimeMillis();
        CarPlayWakeResume.noteDriverInput();
    }

    /** MEDIA or RADIO went to the car; ends the running session's auto-play. */
    public static void noteCarSourceKey() {
        carSourceKey = true;
        CarPlayWakeResume.noteCarSourceKey();
        CarPlayMusicReturn.noteCarSourceKey();
        CarPlayAudioFocusPolicy.onCarSourceKey();
    }

    /** True from a new session until its music plays or auto-play is over. */
    public static boolean isPending() { return pending; }

    static void setLastInputForTest(long ms) { lastInputMs = ms; }

    /** A new session; returns its generation for poll(). */
    public synchronized int arm(long now) {
        this.generation++;
        this.armed = true;
        pending = true;
        carSourceKey = false;
        this.reported = false;
        this.everBlocked = false;
        this.playing = false;
        this.stopped = false;
        this.armedMs = now;
        this.activeMs = 0L;
        this.playingMs = 0L;
        this.stoppedMs = 0L;
        this.pressedMs = 0L;
        this.openedMs = 0L;
        this.untilMs = 0L;
        this.presses = 0;
        this.tries = 0;
        this.audioOwned = false;
        this.everOwned = false;
        this.seeking = false;
        this.seekEndMs = 0L;
        this.audioOwnedMs = 0L;
        this.blockedMs = 0L;
        this.everPlayed = false;
        this.lateStop = false;
        this.lateStopUsed = false;
        this.message = false;
        this.phonePlaying = false;
        this.messageStops = 0;
        this.messageStoppedMs = 0L;
        this.reclaimed = false;
        this.bluetooth = false;
        this.bluetoothEndMs = 0L;
        this.bluetoothSeen = false;
        return this.generation;
    }

    public synchronized void cancel(String reason) {
        if (this.armed) finish(reason);
    }

    /** A console key, preset or pending request opened a CarPlay screen. */
    public synchronized void onScreenOpened(long now) {
        if (!this.armed) return;
        this.openedMs = now;
        if (this.activeMs != 0L) this.untilMs = Math.max(this.untilMs, now + OPEN_WINDOW_MS);
    }

    /** A track key is held for seeking, or was released. */
    public synchronized void onSeek(boolean held, long now) {
        if (!this.armed || held == this.seeking) return;
        this.seeking = held;
        if (held) {
            Log.w(TAG, "waiting: a track key is held");
            return;
        }
        this.seekEndMs = now;
        this.untilMs = Math.max(this.untilMs, now + OPEN_WINDOW_MS);
        Log.w(TAG, "track key released, playing=" + this.playing);
    }

    private boolean inSeek(long now) {
        return this.seeking || (this.seekEndMs != 0L && now - this.seekEndMs < SEEK_SETTLE_MS);
    }

    /** Main audio owner as the iPhone reports it. */
    public synchronized void onAudioOwner(boolean phone, long now) {
        if (!this.armed || phone == this.audioOwned) return;
        this.audioOwned = phone;
        if (phone) this.everOwned = true;
        this.audioOwnedMs = now;
        Log.w(TAG, "main audio is with the " + (phone ? "iPhone" : "car"));
    }

    /** Playback state reported by the iPhone; seeking counts as playing. */
    public synchronized void onPlayback(boolean nowPlaying, long now) {
        if (!this.armed) return;
        this.reported = true;
        this.reportedMs = now;
        this.phonePlaying = nowPlaying;
        if (nowPlaying == this.playing) return;
        this.playing = nowPlaying;
        if (nowPlaying) {
            pending = false;
            this.playingMs = now;
            this.tries = 0;
            this.lateStop = false;
            if (!this.everPlayed) {
                this.everPlayed = true;
                if (this.activeMs != 0L) this.untilMs = Math.max(this.untilMs, now + WATCH_MS);
            }
            return;
        }
        if (this.activeMs == 0L) return;             /* stopped before CarPlay was up */
        long ran = now - Math.max(this.playingMs, this.activeMs);
        boolean opened = this.openedMs != 0L && now - this.openedMs < OPEN_MS;
        if (inSeek(now)) {
            this.lateStop = false;
            stoppedByItself(ran, opened, now);
        } else if (now - lastInputMs >= 0L && now - lastInputMs < INPUT_MS) {
            finish("stopped by the driver");
        } else if (ran >= SETTLED_MS && !opened) {
            if (this.blockedMs != 0L && now - this.blockedMs < EXPLAINED_MS) {
                finish("music stopped after " + ran + " ms by a call, Siri or mute");
                return;
            }
            this.lateStop = true;
            stoppedByItself(ran, opened, now);
        } else {
            stoppedByItself(ran, opened, now);
        }
    }

    /**
     * message: the iPhone's player holds a voice message.  True = speech is that message, not the
     * driver talking to Siri, and must not hold back stopMessage() and poll().
     */
    public synchronized boolean messageSpeaks(boolean message) {
        this.message = this.armed && message && lastInputMs < this.armedMs;
        return this.message;
    }

    /** After messageSpeaks(); call: a phone call is on.  True = press Pause now. */
    public synchronized boolean stopMessage(boolean call, long now) {
        if (!this.armed || !this.message || !this.phonePlaying || call) return false;
        if (this.messageStops >= MAX_MESSAGE_STOPS || now - this.playingMs < MESSAGE_MS) return false;
        if (this.messageStops > 0 && now - this.messageStoppedMs < MESSAGE_REPEAT_MS) return false;
        this.messageStops++;
        this.messageStoppedMs = now;
        this.playing = false;
        this.stopped = true;
        this.stoppedMs = now;
        this.untilMs = Math.max(this.untilMs, now + OPEN_WINDOW_MS);
        Log.w(TAG, "the iPhone plays a message by itself, pausing it (" + this.messageStops + ")");
        return true;
    }

    private void stoppedByItself(long ran, boolean opened, long now) {
        this.stopped = true;
        this.stoppedMs = now;
        this.untilMs = Math.max(this.untilMs, now + OPEN_WINDOW_MS);
        Log.w(TAG, "music stopped after " + ran + " ms, screen opened=" + opened
            + ", iPhone has main audio=" + this.audioOwned);
    }

    /** Before poll(): the phone's Bluetooth services are still closing, or in a wireless session may
     *  still be about to connect.  True = the music waits. */
    public synchronized boolean waitForBluetooth(boolean closing, boolean wireless, boolean active, long now) {
        if (!this.armed) return false;
        if (closing) this.bluetoothSeen = true;
        if (!active) return closing;
        long since = this.activeMs == 0L ? now : this.activeMs;
        boolean toCome = wireless && !this.bluetoothSeen && now - since < BLUETOOTH_APPEAR_MS;
        boolean wait = (closing || toCome) && now - since < BLUETOOTH_MS && lastInputMs < this.armedMs;
        if (wait && !this.bluetooth) {
            Log.w(TAG, "music waits for the phone's Bluetooth services to close");
        } else if (!wait && this.bluetooth) {
            Log.w(TAG, "Bluetooth services closed=" + !closing + " after " + (now - since) + " ms");
            this.bluetoothEndMs = now;
            if (this.activeMs != 0L) this.untilMs = Math.max(this.untilMs, now + WINDOW_MS);
        }
        this.bluetooth = wait;
        return wait;
    }

    /** What to do now; PLAY is returned at most MAX_PRESSES times per session. */
    public synchronized int poll(int gen, long now, boolean active, boolean blocked) {
        if (!this.armed || gen != this.generation) return DONE;
        if (carSourceKey) return finish("driver chose a car source");
        if (!active) {
            if (now - this.armedMs > ACTIVATE_LIMIT_MS) return finish("session never became active");
            return WAIT;
        }
        if (this.activeMs == 0L) {
            this.activeMs = now;
            this.untilMs = now + WINDOW_MS;
        }
        if (blocked) this.blockedMs = now;
        if (this.seeking) return WAIT;
        if (now > this.untilMs) return finish(this.playing ? "music is running"
            : "window over" + (this.everBlocked ? ", held back by a call, Siri, mute or paused/restricted audio" : ""));
        if (this.playing || this.bluetooth) return WAIT;
        if (blocked) {
            this.everBlocked = true;
            return WAIT;
        }
        if (this.everOwned && !this.audioOwned) {
            if (this.everPlayed || this.reclaimed || lastInputMs >= this.armedMs
                || now - this.audioOwnedMs < RECLAIM_MS) return WAIT;
            this.reclaimed = true;
            this.untilMs = Math.max(this.untilMs, now + WINDOW_MS);
            Log.w(TAG, "a car source took main audio before the music started, taking it back");
            return RECLAIM;
        }
        long due;
        if (this.stopped) {
            due = this.stoppedMs + STOP_DELAY_MS;
        } else {
            due = this.activeMs + GRACE_MS;
            if (this.reported && this.audioOwned) {
                due = Math.min(due, Math.max(this.activeMs,
                    Math.max(this.reportedMs, this.audioOwnedMs)) + QUIET_MS);
                /* Before the iPhone resumes the message: that took it 1.5 s in a car. */
                if (this.message) due = Math.min(due,
                    Math.max(this.activeMs, this.audioOwnedMs) + STOP_DELAY_MS);
            }
        }
        if (this.seekEndMs != 0L) due = Math.max(due, this.seekEndMs + SEEK_SETTLE_MS);
        if (this.bluetoothEndMs != 0L) due = Math.max(due, this.bluetoothEndMs + BLUETOOTH_SETTLE_MS);
        if (this.presses > 0) {
            due = Math.max(due, this.pressedMs + REPRESS_MS * Math.max(1, this.tries));
        }
        if (now < due) return WAIT;
        if (this.presses >= MAX_PRESSES) return finish("the iPhone did not keep playing");
        if (this.lateStop) {
            /* Counted here, not in onPlayback(): a track change reports a stop for some ms. */
            if (this.lateStopUsed) return finish("music stopped again later, taken as the driver's");
            this.lateStop = false;
            this.lateStopUsed = true;
        }
        this.presses++;
        this.tries++;
        this.pressedMs = now;
        Log.w(TAG, "pressing Play (" + this.presses + ") "
            + (this.stopped ? "after a short stop" : "nothing playing")
            + ", iPhone reported a state=" + this.reported);
        return PLAY;
    }

    /** Which press the last PLAY was since music last ran. */
    public synchronized int attempt() { return this.tries; }

    private int finish(String reason) {
        this.armed = false;
        pending = false;
        Log.w(TAG, "done: " + reason);
        return DONE;
    }
}
