/*
 * StartupDomainRetry: ask the media domain again while the stock startup waits for it.
 *
 * When CarPlay was the last source, the startup queue requests Media 0xd00 at ~7 s and blocks for
 * up to 20 s before it starts the TerminalMode bundle. medialauncher is still settling then: it
 * reports 0x4500 at ~10 s and never adds the missing 0x800, so the wait always runs out. The stock
 * HMI repeats the same request after the timeout and gets 0x4d00 in ~1-2 ms.
 *
 * Runs synchronously on the stock DomainHandler.doStartDomain waiting thread inside the cloned
 * DomainHandler$Domain.waitForStartFinished(int, StartupDomainRetry) overload, under DOMAIN_SYNCER.
 * Cancellation is guaranteed by construction: no background thread or timer can outlive the wait,
 * and every retry rechecks enabled, failure, completion, stock deadline, and provider identity.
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

    /** Cumulative elapsed targets (ms) from the stock request: 4, 6, 9 and 13 s. */
    private static final long[] DEFAULT_TARGETS_MS = { 4000L, 6000L, 9000L, 13000L };
    private static volatile long[] targetsMs = DEFAULT_TARGETS_MS;
    private static boolean used;

    private final DomainHandler handler;
    private final DSIStartup provider;
    private final int domain;
    private final int state;
    private final long[] schedule;
    private boolean startCaptured;
    private long startMs;
    private int nextIndex;
    private int attempts;
    private boolean exhausted;

    private StartupDomainRetry(DomainHandler handler, DSIStartup provider,
                               int domain, int state, long[] schedule) {
        this.handler = handler;
        this.provider = provider;
        this.domain = domain;
        this.state = state;
        this.schedule = schedule;
    }

    /**
     * Called by patched DomainHandler.doStartDomain right after the stock
     * DSIStartup.startDomain(domain, state) call returns normally.
     * Claims only the first cold-boot Media 0xd00 wait per classloader.
     */
    public static StartupDomainRetry begin(DomainHandler handler, DSIStartup provider,
                                           int domain, int state) {
        try {
            if (handler == null || provider == null) return null;
            if (domain != DOMAIN_MEDIA || state != LASTMODE_CARPLAY_STATE) return null;
            synchronized (StartupDomainRetry.class) {
                if (used) return null;
                used = true;
            }
            return new StartupDomainRetry(handler, provider, domain, state, targetsMs);
        } catch (Throwable t) {
            return null;
        }
    }

    /**
     * Replaces Object.wait(long) inside the cloned DomainHandler$Domain.waitForStartFinished
     * overload. Invoked on the stock waiting thread while holding DOMAIN_SYNCER.
     */
    public static void waitOrRetry(Object monitor, long remaining, StartupDomainRetry plan,
                                   long deadline, int updated, boolean enabled)
            throws InterruptedException {
        if (remaining <= 0L) return;
        if (plan == null || plan.exhausted) {
            monitor.wait(remaining);
            return;
        }
        // Stock waitForStartFinished computes remaining = deadline - monotonicNow + 1.
        long now = deadline - remaining + 1L;
        if (!plan.startCaptured) {
            plan.startMs = now;
            plan.startCaptured = true;
        }
        if (!enabled || DomainHandler.isFailed(updated) || ((plan.state & updated) == plan.state)) {
            plan.exhausted = true;
            monitor.wait(remaining);
            return;
        }
        long elapsed = now - plan.startMs;
        if (plan.nextIndex < plan.schedule.length && elapsed >= plan.schedule[plan.nextIndex]) {
            if (now >= deadline) {
                plan.exhausted = true;
                monitor.wait(remaining);
                return;
            }
            // Skip any additional already-elapsed targets so a pause never causes a burst.
            while (plan.nextIndex < plan.schedule.length && elapsed >= plan.schedule[plan.nextIndex]) {
                plan.nextIndex++;
            }
            DSIStartup current = plan.handler.getDSI();
            if (current == null || current != plan.provider) {
                plan.exhausted = true;
                logWarn("stopped: DSIStartup provider changed");
                monitor.wait(remaining);
                return;
            }
            plan.attempts++;
            logWarn("media request 0x" + Integer.toHexString(plan.state) + " repeat " + plan.attempts);
            try {
                plan.provider.startDomain(plan.domain, plan.state);
            } catch (Throwable t) {
                plan.exhausted = true;
                logWarn("stopped: " + t);
            }
            // Return immediately to the stock loop so a synchronous update is observed
            // before waiting again.
            return;
        }
        long waitMs = remaining;
        if (plan.nextIndex < plan.schedule.length) {
            long untilTarget = (plan.startMs + plan.schedule[plan.nextIndex]) - now;
            if (untilTarget > 0L && untilTarget < waitMs) {
                waitMs = untilTarget;
            }
        }
        if (waitMs > 0L) {
            monitor.wait(waitMs);
        }
    }

    private static void logWarn(String msg) {
        try {
            Log.w(TAG, msg);
        } catch (Throwable ignored) { }
    }

    static synchronized void resetForTest(long[] cumulativeTargetsMs) {
        used = false;
        targetsMs = cumulativeTargetsMs;
    }

    static void setTargetsForTest(long[] cumulativeTargetsMs) {
        targetsMs = cumulativeTargetsMs;
    }
}
