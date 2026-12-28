package com.luka.carplay.input;

import com.luka.carplay.framework.Log;

/**
 * Verbose diagnostics for the main display. Keep the last DSI report separate
 * from the controller's optimistic screen ownership. Never retain a session,
 * URL, key code, touch position or call record.
 */
public final class MainScreenTrace {
    private static final String TAG = "MainScreen";
    private static int reportedOwner;
    private static boolean needReport = true;
    private static volatile boolean needInput;

    private MainScreenTrace() {}

    private static void trace(String message) {
        try { Log.i(TAG, message); }
        catch (RuntimeException ignored) { /* Diagnostics must not interrupt DSI calls. */ }
    }

    public static synchronized void reset() {
        needReport = true;
        needInput = false;
    }

    public static void modeRequest(int transfer, boolean deferred) {
        if (!Log.isInfoEnabled()) return;
        synchronized (MainScreenTrace.class) { needReport = true; }
        trace("requestModeChange transfer=" + transfer + " deferred=" + deferred);
    }

    public static void uiRequest(boolean targeted) {
        if (!Log.isInfoEnabled()) return;
        synchronized (MainScreenTrace.class) { needReport = true; }
        trace(targeted ? "requestUI2" : "requestUI(0)");
    }

    public static void report(int owner) {
        if (!Log.isInfoEnabled()) return;
        synchronized (MainScreenTrace.class) {
            if (!needReport && reportedOwner == owner) return;
            reportedOwner = owner;
            needReport = false;
            needInput = owner == 2;
        }
        trace(owner == 2 ? "owner=DEVICE" : owner == 1 ? "owner=MAINUNIT" : "owner=OTHER");
    }

    public static void callChanged() {
        if (Log.isInfoEnabled()) {
            synchronized (MainScreenTrace.class) { needInput = true; }
        }
    }

    /** A local DSI return says nothing about a phone acknowledgement.
     * Subsequent inputs cost just one volatile read. */
    public static void inputReturned() {
        if (!needInput) return;
        synchronized (MainScreenTrace.class) {
            if (!needInput) return;
            needInput = false;
        }
        trace("first input returned");
    }
}
