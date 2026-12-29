/*
 * AaBridge — Android Auto phone -> the cluster/HUD route guidance of the CarPlay stack.
 *
 * Adapted from AaLukaBridge in wasimlhr/mib2q-android-auto-cluster and AaBridge in
 * kamgurgul/mib2q-carplay.
 *
 * It writes no BAP itself:
 *   1. an Android Auto phone going ACTIVATING/ACTIVE starts the altScreen and rgd modules
 *      (CarPlayApp.onActivateAndroidAuto), its departure stops them;
 *   2. Android Auto's next-turn events become the EVT_RGD_UPDATE text frame the CarPlay hook
 *      sends for an iPhone (AaRgState), handed to RouteGuidance with CarplayBus.injectLocal;
 *   3. lanes come from /tmp/aa_lanes, written by the optional gal hook.  No file, no lanes.
 *
 * tools/java/AndroidAutoPatch.java adds the two calls into this class at the end of the stock
 * AndroidAuto2ListenerDistributor and AndroidAuto2NavHandler constructors.
 *
 * Off unless /mnt/app/root/android_auto.on exists when the MMI starts: Android Auto is then
 * completely stock.  Every entry point catches Throwable, and the cluster work runs on the
 * module threads or on this class's own, never on the Android Auto DSI dispatcher.
 *
 * Java 1.4 / Foundation 1.1.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
package com.luka.carplay.aa;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.framework.Log;

import de.audi.app.terminalmode.IContext;
import de.audi.app.terminalmode.device.IActiveDeviceStateListener;
import de.audi.app.terminalmode.device.IDeviceManager;
import de.audi.app.terminalmode.device.TMDevice;
import de.audi.app.terminalmode.dsi.androidauto2.DSIAndroidAuto2DefaultListener;
import de.audi.app.terminalmode.smartphone.androidauto2.AndroidAuto2ListenerDistributor;

import org.dsi.ifc.androidauto2.DSIAndroidAuto2;
import org.dsi.ifc.androidauto2.DSIAndroidAuto2Listener;

import java.io.File;

public final class AaBridge extends DSIAndroidAuto2DefaultListener implements IActiveDeviceStateListener {
    private static final String TAG = "AA";
    private static final String ENABLE_MARKER = "/mnt/app/root/android_auto.on";
    /* Ends a route Android Auto stopped talking about. */
    private static final long SILENT_ROUTE_MS = 15L * 60L * 1000L;
    private static final long POLL_MS = 500L;

    private static AaBridge instance;
    private static Boolean enabled;

    private final IContext context;
    private final AaRgState rg = new AaRgState();
    private final Object queueLock = new Object();
    private byte[] queued;                         /* newest undelivered frame (guarded by queueLock) */
    private int queuedGen;
    private boolean queuedSticky;
    private boolean sessionActive;                 /* guarded by this */
    private volatile int sessionGen;               /* written under this */
    private long lastNavUpdateMs;                  /* guarded by this */

    AaBridge(IContext context) { this.context = context; }

    /** Read once: both hooks of one start must agree. */
    static synchronized boolean isEnabled() {
        if (enabled == null) {
            boolean on = false;
            try { on = new File(ENABLE_MARKER).exists(); }
            catch (Throwable t) { /* stays off */ }
            enabled = on ? Boolean.TRUE : Boolean.FALSE;
        }
        return enabled.booleanValue();
    }

    /** End of the AndroidAuto2ListenerDistributor constructor. */
    public static synchronized void attach(AndroidAuto2ListenerDistributor distributor, IContext context) {
        try {
            if (!isEnabled()) return;
            boolean first = instance == null;
            if (first) instance = new AaBridge(context);
            distributor.addListener(new DSIAndroidAuto2Listener[] {instance});
            if (!first) return;
            instance.startThreads();
            IDeviceManager dm = context.getDeviceManager();
            dm.addActiveDeviceListener(instance);
            Log.i(TAG, "attached");
            TMDevice device = dm.getActiveDevice();
            if (device != null) instance.updateActiveDeviceState(device);
        } catch (Throwable t) {
            Log.w(TAG, "attach failed: " + t);
        }
    }

    /** End of the AndroidAuto2NavHandler constructor.  gal sends next-turn data only to a
     *  subscriber, and the stock HMI does not subscribe. */
    public static void subscribeNavigation(DSIAndroidAuto2 dsi) {
        try {
            if (dsi == null || !isEnabled()) return;
            dsi.setNotification(new int[] {
                DSIAndroidAuto2.ATTR_NAVIGATIONNEXTTURNEVENT,
                DSIAndroidAuto2.ATTR_NAVIGATIONNEXTTURNDISTANCE
            }, null);
            Log.i(TAG, "subscribed to next-turn data");
        } catch (Throwable t) {
            Log.w(TAG, "next-turn subscription failed: " + t);
        }
    }

    /* ---- phone session ---- */

    private static boolean connected(TMDevice d) {
        if (d == null || !d.isAndroidAutoDevice()) return false;
        TMDevice.ConnectionState s = d.connectionState();
        return s != null && (s.is(TMDevice.ConnectionState.ACTIVATING) || s.is(TMDevice.ConnectionState.ACTIVE));
    }

    /** Other states of the same phone (e.g. deactivating) change nothing. */
    private static boolean gone(TMDevice d) {
        if (d == null || !d.isAndroidAutoDevice()) return true;
        TMDevice.ConnectionState s = d.connectionState();
        return s == null
            || s.is(TMDevice.ConnectionState.INVALID)
            || s.is(TMDevice.ConnectionState.NOT_ATTACHED)
            || s.is(TMDevice.ConnectionState.ATTACHED);
    }

    public void updateActiveDeviceState(TMDevice d) {
        try {
            boolean start = connected(d), end = gone(d);
            synchronized (this) {
                if (start) startSession();
                else if (end) endSession();
            }
        } catch (Throwable t) {
            Log.w(TAG, "device state failed: " + t);
        }
    }

    synchronized void startSession() {
        if (sessionActive) return;
        sessionActive = true;
        sessionGen++;
        Log.i(TAG, "session start");
        rg.resetSession();
        CarPlayApp.onActivateAndroidAuto(context);
        publish(true);                             /* no route yet: replaces a frame of the last session */
    }

    synchronized void endSession() {
        if (!sessionActive) return;
        sessionActive = false;
        sessionGen++;
        Log.i(TAG, "session end");
        rg.resetSession();
        publish(false);                            /* route end, while RouteGuidance still runs */
        CarPlayApp.onDeactivateAndroidAuto();
    }

    /* ---- Android Auto events (DSI dispatcher) ---- */

    public void updateNavigationNextTurnEvent(
            String road, int turnSide, int event, int turnAngle, int turnNumber, int valid) {
        try {
            synchronized (this) {
                if (!sessionActive) return;
                lastNavUpdateMs = System.currentTimeMillis();
                if (!rg.onTurn(road, turnSide, event, turnAngle, turnNumber, valid,
                        CarPlayApp.isVehicleRightHandDrive())) return;
                Log.i(TAG, "turn event=" + event + " side=" + turnSide + " angle=" + turnAngle
                    + " number=" + turnNumber + " valid=" + valid + " -> " + rg.current());
                publish(true);
            }
        } catch (Throwable t) {
            Log.w(TAG, "turn failed: " + t);
        }
    }

    public void updateNavigationNextTurnDistance(int distanceMeters, int timeSeconds, int valid) {
        try {
            synchronized (this) {
                if (!sessionActive) return;
                lastNavUpdateMs = System.currentTimeMillis();
                if (rg.onDistance(distanceMeters, timeSeconds, valid)) publish(true);
            }
        } catch (Throwable t) {
            Log.w(TAG, "distance failed: " + t);
        }
    }

    public void navFocusRequestNotification(int focus, int valid) {
        try {
            synchronized (this) {
                if (!sessionActive || !rg.onNavFocus(focus, valid)) return;
                lastNavUpdateMs = System.currentTimeMillis();
                Log.i(TAG, "navigation focus=" + focus + " -> " + rg.lastAction());
                publish(true);
            }
        } catch (Throwable t) {
            Log.w(TAG, "navigation focus failed: " + t);
        }
    }

    /* ---- frames to RouteGuidance ---- */

    /** Caller holds this.  Frames are complete, so only the newest one matters. */
    private void publish(boolean sticky) {
        String s = rg.snapshot();
        byte[] b;
        try { b = s.getBytes("UTF-8"); }
        catch (Throwable t) { b = s.getBytes(); }
        synchronized (queueLock) {
            queued = b;
            queuedGen = sessionGen;
            queuedSticky = sticky;
            queueLock.notifyAll();
        }
    }

    private void deliverLoop() {
        while (true) {
            byte[] frame;
            int gen;
            boolean sticky;
            try {
                synchronized (queueLock) {
                    while (queued == null) queueLock.wait();
                    frame = queued;
                    gen = queuedGen;
                    sticky = queuedSticky;
                    queued = null;
                }
                if (gen != sessionGen) continue;
                /* A CarPlay phone that took over must not get Android Auto's route. */
                if (sticky ? !CarPlayApp.isAndroidAutoActive() : CarPlayApp.isActive()) {
                    CarplayBus.getInstance().dropLocal(CarplayBus.EVT_RGD_UPDATE);
                    continue;
                }
                CarplayBus.getInstance().injectLocal(CarplayBus.EVT_RGD_UPDATE,
                    sticky ? CarplayBus.FLAG_STICKY : 0, frame);
            } catch (Throwable t) {
                Log.w(TAG, "delivery failed: " + t);
            }
        }
    }

    /** Lanes, and the end of a route that went silent. */
    void poll(long nowMs) {
        synchronized (this) { if (!sessionActive || !rg.isRouteActive()) return; }
        AaLaneFeed.Lanes lanes = AaLaneFeed.read(AaLaneFeed.PATH);
        synchronized (this) {
            if (!sessionActive || !rg.isRouteActive()) return;
            if (nowMs - lastNavUpdateMs > SILENT_ROUTE_MS) {
                rg.endRoute("no navigation update", true);
                Log.w(TAG, rg.lastAction());
                publish(true);
            } else if (rg.onLanes(lanes)) {
                publish(true);
            }
        }
    }

    private void startThreads() {
        startThread("carplay-aa-rgd", new Runnable() { public void run() { deliverLoop(); } });
        startThread("carplay-aa-poll", new Runnable() {
            public void run() {
                while (true) {
                    try {
                        Thread.sleep(POLL_MS);
                        poll(System.currentTimeMillis());
                    } catch (Throwable t) {
                        Log.w(TAG, "poll failed: " + t);
                    }
                }
            }
        });
    }

    private static void startThread(String name, Runnable r) {
        Thread t = new Thread(r, name);
        t.setDaemon(true);
        t.start();
    }
}
