/*
 * VolumeAfterMute - the entertainment volume is the same after a mute as before it.
 *
 * Pressing the volume roller on the steering wheel (or the volume knob) mutes entertainment, which
 * pauses CarPlay's music.  After the next press the sound can come back at a much lower volume.  The
 * audio manager owns the volume, the HMI only sees its reports.  So the last reported volume is
 * remembered when the mute starts, and put back when the audio manager reports a lower one after it.
 *
 * Left alone:
 *   - a volume the driver turned while muted or since (also turning down to 0, which mutes too);
 *   - a mute that was there when the MMI started, and one that saw an MMI standby: the start volume
 *     limit is there for a reason;
 *   - another source than before, an announcement or a call on top (it waits for that to end, for
 *     WINDOW_MS at most), and a locked volume.
 *
 * DSISound.setVolume(VOLUME_WILDCARD, front, n) is the call stock SdisAudioBridge uses.  The value is
 * absolute, so asking again while reports are on their way cannot go past the old volume.
 *
 * Called by the hooks that tools/java/VolumeAfterMutePatch puts in OnOffVolumeRange.  Its instance is
 * registered several times, so each report arrives up to three times.
 * Java 1.4 / Foundation 1.1.
 */
package com.luka.carplay.tone;

import com.luka.carplay.framework.Log;
import de.audi.atip.audio.AudioConnection;
import de.audi.audio.store.ConnectionStore;
import de.audi.audio.store.VolumelockMap;
import java.util.HashMap;
import java.util.Map;
import org.dsi.ifc.audio.DSISound;

public final class VolumeAfterMute {
    private static final String TAG = "VolumeAfterMute";

    static final int FRONT = 1;                 // audio terminal of the front seats
    static final long POLL_MS = 100L;
    /** CarPlay's music needs a moment to come back; the low volume may be reported only then. */
    static final long WINDOW_MS = 5000L;
    static final long ASK_AGAIN_MS = 500L;
    static final int MAX_ASKS = 3;

    private static final VolumeAfterMute INSTANCE = new VolumeAfterMute();

    /** Last reported volume of each entertainment connection. */
    private final Map volumes = new HashMap();
    private boolean muted;
    /** What to go back to; before < 0 is nothing. */
    private int before = -1;
    private int connection;
    private long askedMs;
    private int asks;
    private int generation;

    VolumeAfterMute() { }

    /* ---- hooks ---- */

    /** The audio manager reports a volume. */
    public static void onVolume(int connection, int terminal, int volume) {
        try {
            if (front(terminal) && entertainment(connection)) INSTANCE.volume(connection, volume);
        } catch (Throwable t) { Log.w(TAG, "volume", t); }
    }

    /** The HMI is about to ask for a mute. */
    public static void onMute() {
        try {
            INSTANCE.mute(ConnectionStore.INSTANCE.getActiveEntertainmentConnection(FRONT));
        } catch (Throwable t) { Log.w(TAG, "mute", t); }
    }

    /** The driver turns the volume. */
    public static void onTurned() {
        try { INSTANCE.forget("the driver turns the volume"); }
        catch (Throwable t) { Log.w(TAG, "turned", t); }
    }

    /** A connection changed; hmiTerminal 0 is the front. */
    public static void onStatus(DSISound sound, int connection, int status, int hmiTerminal) {
        try {
            if (hmiTerminal != 0) return;
            boolean used = status != 5 && status != 6;      // stopped, released
            if (connection == AudioConnection.MUTE_STANDBY && used) {
                INSTANCE.forget("MMI standby");
            } else if (connection == AudioConnection.MUTE_ENT) {
                if (used) {
                    /* Also a mute that did not come from the volume key. */
                    INSTANCE.mute(ConnectionStore.INSTANCE.getActiveEntertainmentConnection(FRONT));
                } else {
                    int run = INSTANCE.unmute();
                    if (run != 0) watch(sound, run);
                }
            }
        } catch (Throwable t) { Log.w(TAG, "status", t); }
    }

    private static void watch(final DSISound sound, final int run) {
        Thread t = new Thread("CarPlay-VolumeAfterMute") {
            public void run() {
                try {
                    /* Counted, not timed: the clock is set while the MMI runs. */
                    for (long waited = 0L; ; waited += POLL_MS) {
                        int active = ConnectionStore.INSTANCE.getActiveConnection(FRONT);
                        int source = ConnectionStore.INSTANCE.getActiveEntertainmentConnection(FRONT);
                        int volume = INSTANCE.step(run, waited, active, source,
                            VolumelockMap.INSTANCE.isActive(source, FRONT));
                        if (volume == -1) return;
                        if (volume > 0) {
                            sound.setVolume(AudioConnection.VOLUME_WILDCARD, FRONT, (short) volume);
                        }
                        Thread.sleep(POLL_MS);
                    }
                } catch (Throwable e) { Log.w(TAG, "restore", e); }
            }
        };
        t.setDaemon(true);
        t.start();
    }

    private static boolean front(int terminal) { return terminal == 0 || terminal == FRONT; }

    static boolean entertainment(int c) {
        return AudioConnection.contains(AudioConnection.ENT_RADIO_CONNS, c)
            || (AudioConnection.contains(AudioConnection.ENT_MEDIA_CONNS, c)
                && c != AudioConnection.ENT_SUPPRESSION)
            || AudioConnection.contains(AudioConnection.TERMINAL_MODE_MEDIA, c);
    }

    /* ---- state ---- */

    synchronized void volume(int c, int volume) {
        Integer old = (Integer) this.volumes.put(new Integer(c), new Integer(volume));
        if (old == null || old.intValue() != volume) {
            Log.i(TAG, "volume " + (old == null ? "?" : old.toString()) + " -> " + volume
                + " connection=" + c + (this.muted ? " muted" : ""));
        }
    }

    synchronized void mute(int c) {
        if (this.muted) return;
        this.muted = true;
        this.generation++;
        /* Muted again before the old volume was back: that one still counts. */
        if (this.before <= 0 || this.connection != c || known(c) >= this.before) this.before = known(c);
        this.connection = c;
        Log.i(TAG, "muted at volume " + this.before + " connection=" + c);
    }

    synchronized void forget(String why) {
        if (this.before < 0) return;
        Log.i(TAG, "volume " + this.before + " not kept: " + why);
        this.before = -1;
        this.generation++;
    }

    /** The run to watch, 0 for none. */
    synchronized int unmute() {
        if (!this.muted) return 0;
        this.muted = false;
        Log.i(TAG, "unmuted, volume before=" + this.before + " reported=" + known(this.connection));
        if (this.before <= 0) return 0;
        this.asks = 0;
        return ++this.generation;
    }

    /** One look: -1 the end, 0 wait, else the volume to set. */
    synchronized int step(int run, long waited, int active, int source, boolean locked) {
        if (run != this.generation || this.before <= 0) return -1;
        if (waited >= WINDOW_MS) {
            int volume = known(this.connection);
            Log.i(TAG, "done, volume=" + volume + " before=" + this.before + " asked=" + this.asks);
            this.before = -1;
            return -1;
        }
        int volume = known(this.connection);
        /* The wildcard means the active connection: only while that is the music. */
        if (locked || source != this.connection || active != this.connection
                || volume <= 0 || volume >= this.before) return 0;
        if (this.asks >= MAX_ASKS || (this.asks > 0 && waited - this.askedMs < ASK_AGAIN_MS)) return 0;
        this.asks++;
        this.askedMs = waited;
        Log.w(TAG, "volume came back at " + volume + ", restoring " + this.before);
        return this.before;
    }

    private int known(int c) {
        Integer v = (Integer) this.volumes.get(new Integer(c));
        return v == null ? -1 : v.intValue();
    }
}
