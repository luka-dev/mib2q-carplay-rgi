/*
 * StartupKeyFilter - keeps a MEDIA or RADIO tap on CarPlay while the MMI itself is still starting.
 *
 * Until its startup is complete, which can take a minute and is later than the CarPlay session,
 * the MMI routes these keys through StartupManager$StartupFilter.  That holds the press back and
 * on the release makes the key's application the "last mode" (LastmodeHandler.checkLastmodeChange),
 * which moves the audio focus to it.  The main unit then takes main audio from the iPhone and the
 * music stops.  Only afterwards are press and release passed on together, so ConsoleKeyCarPlay
 * sees a short tap and opens the CarPlay player on top of silent music.  Seen in a car log: MEDIA
 * released at 47.48 s, last mode set to MEDIA, main audio with the accessory at 47.62 s.
 *
 * This filter sits in front of the stock one while a CarPlay session has the console keys.  A tap
 * on a key that is mapped to CarPlay never reaches the stock filter; the CarPlay action is queued
 * for the HMI thread instead.  A key held for its car function gets the full stock treatment.
 * On the car's own Media / Radio screen it is the other way round, and a tap goes to the car while
 * its source is playing, as in ConsoleKeyCarPlay.
 * Without a stock startup filter in the queue every event passes untouched.
 *
 * It also notes when MEDIA and RADIO really went down and up, at any time: the HMI thread can be
 * busy and hand out the release so late that a tap would look like a hold.
 * Java 1.4 / Foundation 1.1.
 */
package com.luka.carplay.input;

import com.luka.carplay.framework.Log;
import de.audi.atip.hmi.event.KeyEvent;
import de.audi.atip.hmi.event.RunnableEvent;
import de.esolutions.fw.util.commons.job.BaseJobFilter;
import de.esolutions.fw.util.commons.job.IJobFilter;
import de.esolutions.fw.util.commons.job.Job;

final class StartupKeyFilter extends BaseJobFilter {
    private static final String TAG = "ConsoleKey";
    private static final String STOCK_FILTER = "StartupManager$StartupFilter";

    private int pendingCode;            /* key whose press was kept back, 0 = none */
    private boolean pendingActed;       /* its action went out on the press */
    private long pendingMs;
    private Job pendingPress;

    /** Called with the HMI event queue locked: decide and queue only, never act here. */
    public void enqueue(Job job, int position) {
        Object payload = job == null ? null : job.getPayload();
        if (payload instanceof KeyEvent) {
            try {
                if (handle(job, (KeyEvent) payload, position)) return;
            } catch (Throwable t) {
                pendingCode = 0;
                pendingPress = null;
                Log.w(TAG, "startup key filter failed: " + t);
            }
        }
        super.enqueue(job, position);
    }

    private static int keyOf(KeyEvent e) {
        if (e.getTerminalID() != 0) return -1;
        if (e.getKeyCode() == KeyEvent.KEY_MED) return ConsoleKeyCarPlay.KEY_MEDIA;
        if (e.getKeyCode() == KeyEvent.KEY_TUN) return ConsoleKeyCarPlay.KEY_RADIO;
        return -1;
    }

    private boolean handle(Job job, KeyEvent e, int position) {
        int key = keyOf(e);
        if (key < 0) return false;
        boolean released = e.getID() == KeyEvent.KEY_RELEASED;
        boolean pending = pendingCode == e.getKeyCode();
        if (released || e.getID() == KeyEvent.KEY_PRESSED) ConsoleKeyCarPlay.noteKeyTime(key, !released);

        if (released && pending) {
            Job press = pendingPress;
            boolean acted = pendingActed;
            long held = System.currentTimeMillis() - pendingMs;
            pendingCode = 0;
            pendingPress = null;
            if (acted) return true;
            boolean isHold = ConsoleKeyCarPlay.onRelease(held) == ConsoleKeyCarPlay.DO_STOCK;
            if (!ConsoleKeyCarPlay.isForCar(key, isHold, ConsoleKeyCarPlay.isOnCarScreen(key))) {
                queueAction(key, position);
                return true;
            }
            /* For the car: the stock filter gets both and passes them on as a tap. */
            ConsoleKeyCarPlay.noteHeldInStartup(key);
            Log.w(TAG, ConsoleKeyCarPlay.keyName(key) + (isHold ? " held" : " tapped")
                + " during MMI startup -> car");
            super.enqueue(press, position);
            return false;
        }
        if (!released && pending && e.getID() != KeyEvent.KEY_PRESSED) return true;   /* repeat, long press */

        if (!stockFilterInQueue()) return false;
        int what = ConsoleKeyCarPlay.onStartupPress(key);
        if (what == ConsoleKeyCarPlay.DO_STOCK) return false;
        if (released) {                 /* pressed before this filter was there */
            queueAction(key, position);
            return true;
        }
        if (e.getID() != KeyEvent.KEY_PRESSED) return false;
        pendingCode = e.getKeyCode();
        pendingMs = System.currentTimeMillis();
        pendingActed = what == ConsoleKeyCarPlay.DO_ACTION;
        pendingPress = job;
        if (pendingActed) queueAction(key, position);
        return true;
    }

    /** The stock filter is private to its package and removes itself when startup is complete. */
    private boolean stockFilterInQueue() {
        for (IJobFilter f = getNext(); f != null; f = f.getNext()) {
            if (f.getClass().getName().endsWith(STOCK_FILTER)) return true;
        }
        return false;
    }

    private void queueAction(final int key, int position) {
        Log.w(TAG, ConsoleKeyCarPlay.keyName(key) + " during MMI startup -> CarPlay, audio stays with the iPhone");
        /* true: also passes the stock filter before the first screen is up */
        super.enqueue(new Job(new RunnableEvent(true, new Runnable() {
            public void run() {
                try {
                    ConsoleKeyCarPlay.openFromStartup(key);
                } catch (Throwable t) {
                    Log.w(TAG, "startup key action failed: " + t);
                }
            }
        })), position);
    }
}
