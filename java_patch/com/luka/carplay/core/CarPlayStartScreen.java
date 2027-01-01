/*
 * CarPlayStartScreen - one-shot "Start Screen" request for a CarPlay session.
 *
 * The HU never names a screen when CarPlay connects: the stock HMI sends requestUI(0), an
 * empty URL, and the iPhone picks what to show.  With a Start Screen chosen in CarPlay
 * settings, the chosen screen is requested once per session, the first time all of these hold:
 *   - the start mode gate is ACTIVE (dio_manager has finished GET /info),
 *   - the iPhone has reported that it owns the main screen in this session, and
 *   - CarPlay is still on the MMI (nothing took the screen back in between).
 * It never takes the screen itself: a car that connects while the MMI shows the radio stays
 * there, and the request waits until CarPlay is first shown.
 *
 * Anything the driver opens first wins (console key, preset, dial), and so does a call or
 * Siri.  With the default "iPhone decides" the shot is spent without sending anything.
 * Java 1.4 / Foundation 1.1.
 */
package com.luka.carplay.core;

import com.luka.carplay.framework.Log;

public final class CarPlayStartScreen {
    private static final String TAG = "StartScreen";

    private boolean armed;
    private boolean screenReported;

    /** A new session starts; the phone has not reported screen ownership yet. */
    public synchronized void arm() {
        this.armed = true;
        this.screenReported = false;
    }

    /** The session ended, or something more specific than the start screen was opened. */
    public synchronized void cancel(String reason) {
        if (!this.armed) return;
        this.armed = false;
        Log.i(TAG, "not requested: " + reason);
    }

    /** Main screen ownership as reported by the phone (never the HU's own prediction). */
    public synchronized void onScreenReported(boolean ownedByDevice) {
        if (this.armed) this.screenReported = ownedByDevice;
    }

    /** True exactly once per session, when the start screen may be requested now. */
    public synchronized boolean take(boolean sessionActive, boolean screenOwned, boolean callOrSiri) {
        if (!this.armed || !this.screenReported || !sessionActive || !screenOwned) return false;
        this.armed = false;
        if (callOrSiri) {
            Log.i(TAG, "not requested: call or Siri active");
            return false;
        }
        return true;
    }
}
