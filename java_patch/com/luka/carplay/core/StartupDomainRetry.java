/*
 * StartupDomainRetry: ask the media domain again while the stock startup waits for it.
 *
 * When CarPlay was the last source, the startup queue requests Media 0xd00 at ~7 s and blocks for
 * up to 20 s before it starts the TerminalMode bundle. medialauncher is still settling then: it
 * reports 0x500, 0x4500, 0x4500 at ~10.7 s and never adds the missing 0x800, so the wait always
 * runs out. The stock HMI repeats the same request after the timeout and gets 0x4d00 in 2 ms.
 *
 * This repeats that same request a few times during the wait. The stock wait still ends only on
 * medialauncher's own report or on its own timeout, so an ignored repeat changes nothing.
 *
 * Runs before most of the HMI exists: no other CarPlay class than Log is used here.
 * Java 1.4 / Foundation 1.1.
 */
package com.luka.carplay.core;

import com.luka.carplay.framework.Log;

import de.audi.atip.startup.DomainHandler;
import org.dsi.ifc.startup.DSIStartup;

public final class StartupDomainRetry {

    private static final String TAG = "DomainRetry";
    private static final int DOMAIN_MEDIA = 3;
    private static final int LASTMODE_CARPLAY_STATE = 0xd00;

    /** Pauses before each repeat (about 4, 6, 9 and 13 s after the stock request). */
    static long[] delaysMs = { 4000L, 2000L, 3000L, 4000L };
    private static boolean used;

    private StartupDomainRetry() { }

    /** Called by the patched DomainHandler.doStartDomain right after the stock request. */
    public static void onRequested(final DomainHandler handler, final int domain, final int state) {
        try {
            if (domain != DOMAIN_MEDIA || state != LASTMODE_CARPLAY_STATE) return;
            synchronized (StartupDomainRetry.class) {
                if (used) return;       /* only the first wait of a boot */
                used = true;
            }
            Thread t = new Thread(new Runnable() {
                public void run() { repeat(handler, domain, state); }
            }, "carplay-domain-retry");
            t.setDaemon(true);
            t.start();
        } catch (Throwable t) { /* never disturb the stock startup */ }
    }

    private static void repeat(DomainHandler handler, int domain, int state) {
        try {
            for (int i = 0; i < delaysMs.length; i++) {
                Thread.sleep(delaysMs[i]);
                if (handler.isDomainStartedToState(domain, state)) {
                    Log.w(TAG, "media ready after " + i + " repeats");
                    return;
                }
                DSIStartup dsi = handler.getDSI();
                if (dsi == null) return;
                Log.w(TAG, "media request 0x" + Integer.toHexString(state) + " repeat " + (i + 1));
                dsi.startDomain(domain, state);
            }
        } catch (Throwable t) {
            Log.w(TAG, "stopped: " + t);
        }
    }

    static synchronized void resetForTest(long[] delays) { used = false; delaysMs = delays; }
}
