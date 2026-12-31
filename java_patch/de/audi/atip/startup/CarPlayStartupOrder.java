/*
 * CarPlayStartupOrder: start CarPlay right after the last used screen, not after everything else.
 *
 * When CarPlay was not the last source, the stock startup queue starts the TerminalMode component
 * near the end of its "Background" list, behind phone, navigation, map and speech. In the car that
 * was 39 s after boot instead of 11 to 12 s when CarPlay was last.
 *
 * The stock "Delayed" list runs once the last mode is up and before "Background". Putting
 * TerminalMode there as well moves it forward by stock means: its domain request, dependencies and
 * the later (then empty) turn in "Background" are unchanged. It already starts before all of these
 * applications whenever CarPlay is the last mode.
 *
 * Runs before most of the HMI exists: no other CarPlay class than Log is used here.
 * Java 1.4 / Foundation 1.1.
 */
package de.audi.atip.startup;

import com.luka.carplay.framework.Log;

import java.util.List;

public final class CarPlayStartupOrder {

    private static final String TAG = "StartupOrder";
    private static final int LASTMODE_TERMINALMODE = 43;

    private CarPlayStartupOrder() { }

    /** Called by the patched StartupManager.initQueuesForLastmode when its queues are complete. */
    public static void onQueuesReady(StartupManager manager, List delayedQueue) {
        try {
            int last = manager.getLastmodeHandler().getLastmode(0);
            if (last == LASTMODE_TERMINALMODE) return;      /* already first in line */
            ComponentState carplay = manager.getComponentState(LASTMODE_TERMINALMODE);
            if (carplay == null) return;
            carplay.enqueueStartFull(delayedQueue, false);
            Log.w(TAG, "CarPlay starts right after last mode " + last);
        } catch (Throwable t) { /* never disturb the stock startup */ }
    }
}
