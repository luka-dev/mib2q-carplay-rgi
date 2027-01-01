/*
 * CarPlayApp — entry point + module lifecycle.
 *
 * Called from the stock hook in TerminalModeBapCombi$ActiveDeviceStateListener:
 *   CarPlayApp.onActivate(ctx)   // CarPlay device connected  (ctx = IContext)
 *   CarPlayApp.onDeactivate()    // disconnected
 *
 * TerminalMode callbacks only publish the desired active/context generation and
 * return.  A persistent daemon worker serializes every Module start/stop away
 * from the stock HMI lifecycle thread.  A module may return false from start()
 * if a service it needs is not up yet; a separate daemon retry keeps trying
 * until everything is up or the CarPlay generation ends.  Navigation can appear
 * much later than TerminalMode on a cold boot, so this must not have a fixed timeout.
 *
 * Java 1.4 / Foundation 1.1 (no generics/autoboxing).
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.core;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.connectivity.CarPlayBtProfileGuard;
import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.framework.Log;
import com.luka.carplay.input.ConsoleKeyCarPlay;
import com.luka.carplay.input.CursorPad;
import com.luka.carplay.pdc.PdcSmallStageGuard;

import de.audi.app.terminalmode.IContext;
import de.audi.atip.base.IFrameworkAccess;

public final class CarPlayApp {
    private static final String TAG = "App";
    public static final String BUILD_ID = "@BUILD_ID@";

    private static final VehicleDataModule vehicleData = new VehicleDataModule();
    /* Modules, in start order. */
    private static final Module[] MODULES = new Module[] {
        new AltScreenModule(), new RgdModule(), new SteeringWheelInputModule(), vehicleData,
        new DestinationSharingModule()
    };

    private static final class WirelessState {
        static final WirelessState NONE = new WirelessState(false, false, null);
        final boolean wireless;
        final boolean established;
        final String address;

        WirelessState(boolean wireless, boolean established, String address) {
            this.wireless = wireless;
            this.established = established;
            this.address = wireless ? address : null;
        }
    }

    private static final Object lock = new Object();
    private static final Object lifecycleLock = new Object();
    private static final boolean[] started = new boolean[MODULES.length];
    private static volatile boolean active = false;
    private static volatile WirelessState wirelessState = WirelessState.NONE;
    /** Last edge of the session start (activate / established), or the last deactivate. */
    private static volatile long sessionEdgeMs;
    private static volatile FrameworkRef fwRef;
    private static Thread retryThread;
    private static int retryGeneration;
    private static int serviceChangeGeneration;
    private static Thread lifecycleThread;
    private static int lifecycleGeneration;
    private static int lifecycleAppliedGeneration;
    private static IContext desiredContext;
    private static Object desiredDeviceId;
    private static final int RGD_MODULE_INDEX = 1;
    /* Stock AbstractTerminalModeConfiguration: sysConst(464) == 1 means RHD. */
    private static final int SYSCONST_RIGHT_HAND_DRIVE = 464;

    private CarPlayApp() {}

    public static boolean cursorVehicleMoving() { return vehicleData.moving(); }

    /** Current HMI framework access, or null before activate / after deactivate. */
    public static IFrameworkAccess framework() {
        FrameworkRef r = fwRef;
        return r != null ? r.framework() : null;
    }

    /** Active TerminalMode device from DeviceManager, or null when unavailable. */
    public static de.audi.app.terminalmode.device.TMDevice activeDevice() {
        FrameworkRef r = fwRef;
        de.audi.app.terminalmode.device.IDeviceManager dm = r != null ? r.deviceManager() : null;
        return dm != null ? dm.getActiveDevice() : null;
    }

    /** True when the MMI reports a right-hand-drive vehicle (stock sysConst 464).
     *  Used only as the traffic-side fallback when a CarPlay app omits TLV 0x08. */
    public static boolean isVehicleRightHandDrive() {
        IFrameworkAccess fw = framework();
        if (fw == null) return false;
        try {
            return fw.getSysConst(SYSCONST_RIGHT_HAND_DRIVE) == 1;
        } catch (Throwable t) {
            return false;
        }
    }

    /** True while a CarPlay device is connected (onActivate..onDeactivate).
     *  REPLACE mode gates roller/key capture on this (whole-session takeover),
     *  not on cluster-tab focus. */
    public static boolean isActive() { return active; }

    /** How long after ConnectionState.ACTIVE the session still counts as starting. */
    static final long START_SETTLE_MS = 10000L;

    /** True while a CarPlay session is coming up: ACTIVATING, the first START_SETTLE_MS after
     *  ACTIVE, or inside a transient deactivate bounce the lifecycle worker would coalesce. */
    public static boolean isStarting() {
        synchronized (lock) {
            if (active && !wirelessState.established) return true;
            if (sessionEdgeMs == 0L) return false;
            long now = System.currentTimeMillis();
            if (now < sessionEdgeMs) sessionEdgeMs = now;    /* MMI clock was set back */
            return now - sessionEdgeMs < (active ? START_SETTLE_MS : DEACTIVATE_DEBOUNCE_MS);
        }
    }

    /** True only when a Wireless CarPlay session has actually reached ConnectionState.ACTIVE.
     *  Used by CarPlayBtProfileGuard so wired USB CarPlay never tears down another phone's BT
     *  profiles and wireless ACTIVATING never drops the Blue SDK ACL anchor prematurely. */
    public static boolean isWirelessEstablished() {
        if (!active) return false;
        WirelessState s = wirelessState;
        return s.wireless && s.established;
    }

    /** True while a Wireless CarPlay session is connecting/reconnecting (ACTIVATING) before
     *  reaching ConnectionState.ACTIVE. Used by CarPlayBtProfileGuard so it does not restore
     *  BT audio/HFP profiles for a phone that is actively reconnecting to Wireless CarPlay. */
    public static boolean isWirelessActivating() {
        if (!active) return false;
        WirelessState s = wirelessState;
        return s.wireless && !s.established;
    }

    /** Device address (raw bt: or SI MD5 uniqueId) of the currently established wireless CarPlay
     *  session, or null when inactive / wired / still ACTIVATING. */
    public static String activeWirelessDeviceAddress() {
        if (!active) return null;
        WirelessState s = wirelessState;
        return (s.wireless && s.established) ? s.address : null;
    }

    /** Atomic snapshot for CarPlayBtProfileGuard: returns non-null only while a wireless session
     *  is actively in ACTIVATING (not yet established). Returns the device address if known, or
     *  "" when activating without a populated address; returns null when inactive, wired, or
     *  already established. */
    public static String activeWirelessActivatingAddress() {
        if (!active) return null;
        WirelessState s = wirelessState;
        if (!s.wireless || s.established) return null;
        return s.address != null ? s.address : "";
    }

    /** Bring the transport up ALWAYS-ON, independent of any CarPlay session.
     *  Called from the patched TerminalModeBapCombi.init() (component start / boot),
     *  so the C hook can connect once and stay connected — onActivate/onDeactivate
     *  then only gate the CarPlay modules, not the socket.  Idempotent.  Also seeds
     *  fwRef so framework() is available before the first activate. */
    public static void startTransport(Object context) {
        CarplayBus.getInstance().start();            /* idempotent */
        AltscreenControlServer.start();              /* always-on :19832 — altscreen_render reports video on/off */
        try { CarPlayFuelSearch.ensureStarted(); } catch (Throwable t) { Log.w(TAG, "carplay fuel search: " + t); }
        if (context instanceof IContext) {
            synchronized (lock) {
                if (fwRef == null) fwRef = new FrameworkRef((IContext) context);
                ensureLifecycleWorkerLocked();
            }
            /* the class itself may fail to link on an odd firmware: guard at the call */
            try { CarPlaySettingsUi.boot(fwRef.framework()); } catch (Throwable t) { Log.w(TAG, "carplay settings: " + t); }
            try { CarPlayBtProfileGuard.start(fwRef.framework()); } catch (Throwable t) { Log.w(TAG, "carplay bt guard: " + t); }
        }
        Log.i(TAG, "transport up (bus always-on) build=" + BUILD_ID);
    }

    public static void onActivate(Object context) {
        onActivate(context, null, null, false, true);
    }

    /** Activate or update a CarPlay session with device identity and transport state.
     *  A different deviceId (Phone A -> Phone B or Wireless <-> Wired handover, where stock
     *  DeviceManager skips TMDevice.INVALID) forces a full lifecycle restart so modules,
     *  BT guard, and telephony state reset cleanly. */
    public static void onActivate(Object context, Object deviceId, String deviceAddress,
                                  boolean wireless, boolean established) {
        if (!(context instanceof IContext)) {
            Log.e(TAG, "context is not IContext: " + context);
            return;
        }
        Log.refreshLevel();
        boolean triggerBtGuardActivate = false;
        boolean triggerBtGuardDeactivate = false;
        boolean triggerFuelSession = false;
        synchronized (lock) {
            ensureLifecycleWorkerLocked();
            WirelessState prev = wirelessState;
            boolean deviceSwitched = active && deviceId != null && desiredDeviceId != null
                && !deviceId.equals(desiredDeviceId);
            if (active && desiredContext == context && !deviceSwitched) {
                boolean wasWirelessEst = prev.wireless && prev.established;
                boolean nextEstablished = established || (prev.wireless == wireless && prev.established);
                WirelessState next = new WirelessState(wireless, nextEstablished, deviceAddress);
                wirelessState = next;
                boolean nowWirelessEst = next.wireless && next.established;
                if (nextEstablished && !prev.established) sessionEdgeMs = System.currentTimeMillis();
                if (!wasWirelessEst && nowWirelessEst) triggerBtGuardActivate = true;
                else if (wasWirelessEst && !nowWirelessEst) triggerBtGuardDeactivate = true;
            } else {
                boolean wasWirelessEst = active && prev.wireless && prev.established;
                if (!active || deviceSwitched) triggerFuelSession = true;
                wirelessState = new WirelessState(wireless, established, deviceAddress);
                active = true;                           /* visible to stock HMI immediately */
                desiredContext = (IContext) context;
                desiredDeviceId = deviceId;
                sessionEdgeMs = System.currentTimeMillis();
                serviceChangeGeneration++;
                lifecycleGeneration++;
                lock.notifyAll();
                if (wasWirelessEst && (!wireless || deviceSwitched)) {
                    triggerBtGuardDeactivate = true;
                }
            }
        }
        if (triggerFuelSession) {
            try { CarPlayFuelSearch.session(true); }
            catch (Throwable t) { Log.w(TAG, "fuel search session: " + t); }
            try { com.luka.carplay.tone.SoundProcessingProfiles.onCarPlayConnected(true); }
            catch (Throwable t) { Log.w(TAG, "sound profiles activate: " + t); }
            try { CarPlayAudioFocusPolicy.syncCurrentFocusToSoundProfiles(); }
            catch (Throwable t) { Log.w(TAG, "sound profiles focus sync: " + t); }
        }
        if (triggerBtGuardActivate) {
            notifyBtGuardAsync(true);
        } else if (triggerBtGuardDeactivate) {
            notifyBtGuardAsync(false);
        }
    }

    private static void notifyBtGuardAsync(final boolean activated) {
        Thread t = new Thread(new Runnable() {
            public void run() {
                try {
                    if (activated) CarPlayBtProfileGuard.onCarPlayActivated();
                    else CarPlayBtProfileGuard.onCarPlayDeactivated();
                } catch (Throwable x) {
                    Log.w(TAG, "bt profile guard notify: " + x);
                }
            }
        }, "carplay-bt-guard");
        t.setDaemon(true);
        try { t.start(); } catch (Throwable ignored) { }
    }

    private static int publishDeactivate() {
        int gen;
        boolean wasActive;
        synchronized (lock) {
            ensureLifecycleWorkerLocked();
            if (!active && desiredContext == null) return lifecycleGeneration;
            wasActive = active;
            active = false;                          /* release stock HMI immediately */
            desiredContext = null;
            desiredDeviceId = null;
            wirelessState = WirelessState.NONE;
            sessionEdgeMs = wasActive ? System.currentTimeMillis() : 0L;
            serviceChangeGeneration++;
            lifecycleGeneration++;
            gen = lifecycleGeneration;
            lock.notifyAll();
        }
        /* Hide/release cursor visual outside lock without destroying CursorPad.current,
         * so a transient TMDevice INVALID -> ACTIVE bounce does not kill touchpad input. */
        if (wasActive) {
            try { com.luka.carplay.tone.SoundProcessingProfiles.onCarPlayConnected(false); }
            catch (Throwable t) { Log.w(TAG, "sound profiles deactivate: " + t); }
            try { CarPlayFuelSearch.session(false); }
            catch (Throwable t) { Log.w(TAG, "fuel search session clear: " + t); }
            try { CursorPad.hideOnDeactivate(); }
            catch (Throwable t) { Log.w(TAG, "cursor hide on deactivate: " + t); }
            try { com.luka.carplay.input.TouchpadController.getInstance().onTouchEnd(); }
            catch (Throwable t) { Log.w(TAG, "touchpad reset on deactivate: " + t); }
        }
        return gen;
    }

    public static void onDeactivate() { publishDeactivate(); }

    /** Component teardown is not the hot TMDevice callback.  Let it wait for
     * the already-published async cleanup before TerminalMode closes its OSGi
     * trackers; the bound prevents a broken module from hanging HMI shutdown. */
    public static void onDeactivateAndWait() {
        int generation = publishDeactivate();
        long deadline = System.currentTimeMillis() + 3000L;
        synchronized (lock) {
            while (lifecycleAppliedGeneration != generation
                    && lifecycleGeneration == generation) {
                long remaining = deadline - System.currentTimeMillis();
                if (remaining <= 0L) {
                    Log.w(TAG, "deactivate cleanup timed out generation=" + generation);
                    break;
                }
                try { lock.wait(remaining); }
                catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    break;
                }
            }
            if (lifecycleGeneration != generation) return;
        }
        /* Share the existing teardown deadline, outside the lifecycle lock. */
        try {
            if (!com.luka.carplay.applinks.AppLinksManager.getInstance().flushUntil(deadline))
                Log.w(TAG, "AppLinks save incomplete at teardown");
        } catch (Throwable t) { Log.w(TAG, "AppLinks teardown: " + t); }
    }


    /** Caller holds lock.  Started at TerminalMode component init, so the hot
     * ACTIVATING callback normally performs only field stores + notifyAll(). */
    private static void ensureLifecycleWorkerLocked() {
        if (lifecycleThread != null && lifecycleThread.isAlive()) return;
        Thread t = new Thread(new Runnable() {
            public void run() { lifecycleLoop(); }
        }, "carplay-lifecycle");
        t.setDaemon(true);
        lifecycleThread = t;
        try {
            t.start();
        } catch (Throwable x) {
            lifecycleThread = null;
            Log.e(TAG, "lifecycle worker start failed: " + x);
        }
    }

    private static boolean lifecycleCurrent(int generation, boolean wantActive,
                                            IContext context) {
        synchronized (lock) {
            return generation == lifecycleGeneration && active == wantActive
                && (!wantActive || desiredContext == context);
        }
    }

    private static void clearStarted() {
        synchronized (lock) {
            for (int i = 0; i < MODULES.length; i++) started[i] = false;
        }
    }

    private static void stopModules() {
        /* A false-returning start may still have acquired partial resources, so
         * every new lifecycle generation stops all modules in reverse order. */
        for (int i = MODULES.length - 1; i >= 0; i--) {
            try { MODULES[i].stop(); }
            catch (Throwable t) { Log.w(TAG, MODULES[i].name() + " stop: " + t); }
        }
        clearStarted();
    }

    private static void applyLifecycle(int generation, boolean wantActive,
                                       IContext context) {
        synchronized (lifecycleLock) {
            try {
                if (!lifecycleCurrent(generation, wantActive, context)) return;
                stopRetry();

                if (!wantActive) {
                    Log.i(TAG, "onDeactivate async apply generation=" + generation);
                    try { CursorPad.disconnect(); }
                    catch (Throwable t) { Log.w(TAG, "cursor disconnect: " + t); }
                    try { ConsoleKeyCarPlay.uninstall(framework()); }
                    catch (Throwable t) { Log.w(TAG, "console keys uninstall: " + t); }
                    try { ConsoleKeyCarPlay.resetScreenOwnership(); }
                    catch (Throwable t) { Log.w(TAG, "screen owner reset on deactivate: " + t); }
                    // Disconnect need not produce another HMI/parking callback.
                    // Restore the OPS screen and APS drawer on the lifecycle
                    // worker, outside the hot device callback/state lock.
                    try { PdcSmallStageGuard.carPlayDisconnected(); }
                    catch (Throwable t) { Log.w(TAG, "OPS presentation cleanup: " + t); }
                    stopModules();
                    try { CarPlayBtProfileGuard.onCarPlayDeactivated(); }
                    catch (Throwable t) { Log.w(TAG, "bt profile guard deactivate: " + t); }
                    try { CarPlaySettingsUi.onCarPlaySessionChanged(null, false); }
                    catch (Throwable t) { Log.w(TAG, "applinks deactivate: " + t); }
                    return;
                }

                /* FrameworkRef construction calls into stock IContext and therefore
                 * also belongs here, not on ActiveDeviceStateListener. */
                FrameworkRef next = new FrameworkRef(context);
                if (!lifecycleCurrent(generation, true, context)) return;
                synchronized (lock) { fwRef = next; }

                Log.i(TAG, "onActivate async apply generation=" + generation
                    + " build=" + BUILD_ID);
                if (isWirelessEstablished()) {
                    try { CarPlayBtProfileGuard.onCarPlayActivated(); }
                    catch (Throwable t) { Log.w(TAG, "bt profile guard activate: " + t); }
                } else if (!isWirelessActivating()) {
                    try { CarPlayBtProfileGuard.onCarPlayDeactivated(); }
                    catch (Throwable t) { Log.w(TAG, "bt profile guard deactivate: " + t); }
                }
                try {
                    ConsoleKeyCarPlay.install(next.framework());
                } catch (Throwable t) { Log.w(TAG, "console keys install: " + t); }
                try {
                    CarPlaySettingsUi.onCarPlaySessionChanged(activeDevice(), true);
                } catch (Throwable t) { Log.w(TAG, "applinks activate: " + t); }
                CarplayBus.getInstance().start();        /* idempotent; off stock lifecycle thread */
                stopModules();
                if (!lifecycleCurrent(generation, true, context)) return;
                if (!startPass(generation)
                        && lifecycleCurrent(generation, true, context)) {
                    startRetry(generation);
                }
            } finally {
                synchronized (lock) {
                    /* Publish before releasing lifecycleLock: a Navigation worker
                     * waiting for this activation must not discard its edge in
                     * a gap between module startup and generation publication.
                     * External module calls remain outside this smaller lock. */
                    lifecycleAppliedGeneration = generation;
                    lock.notifyAll();
                }
            }
        }
    }

    /** Grace window to absorb a transient TMDevice deactivate bounce (Mode A) before
     * committing a full teardown; a re-activation within it drops the stale edge. */
    private static final long DEACTIVATE_DEBOUNCE_MS = 400L;

    private static void lifecycleLoop() {
        while (true) {
            int generation;
            boolean wantActive;
            IContext context;
            synchronized (lock) {
                while (lifecycleAppliedGeneration == lifecycleGeneration) {
                    try { lock.wait(); }
                    catch (InterruptedException e) { /* persistent worker */ }
                }
                generation = lifecycleGeneration;
                wantActive = active;
                context = desiredContext;

                /* Debounce a deactivate edge (Mode A): a rough reconnect/replug bounces the
                 * stock TMDevice ACTIVATING<->INVALID<->ACTIVE, publishing a transient inactive
                 * edge superseded by an active one ~ms later.  Applying it at once does a full
                 * BAPBridge takeover teardown that then has to re-init — and if a dio reconnect
                 * lands mid-teardown the session collapses.  Wait briefly; if a newer edge
                 * arrives (the re-activation), drop this stale inactive edge and coalesce to it. */
                if (!wantActive) {
                    long deadline = System.currentTimeMillis() + DEACTIVATE_DEBOUNCE_MS;
                    while (lifecycleGeneration == generation) {
                        long remaining = deadline - System.currentTimeMillis();
                        if (remaining <= 0L) break;
                        try { lock.wait(remaining); }
                        catch (InterruptedException e) { Thread.currentThread().interrupt(); break; }
                    }
                    if (lifecycleGeneration != generation) {
                        lifecycleAppliedGeneration = generation;   /* stale inactive edge — drop it */
                        lock.notifyAll();
                        continue;                                  /* re-snapshot the newer edge */
                    }
                }
            }
            try {
                applyLifecycle(generation, wantActive, context);
            } catch (Throwable t) {
                Log.e(TAG, "lifecycle apply failed generation=" + generation + ": " + t);
            }
        }
    }

    /** Navigation's OSGi service can disappear/reappear without a CarPlay reconnect.  The RGD
     * module owns a paired ServiceReference, so rebuild only that module on the exact service
     * edge instead of continuing to call a stale AppConnectorNavi instance.  ClusterService
     * invokes this from NavigationJobs; the small worker keeps teardown/start outside that
     * dispatcher and coalesces rapid remove+add pairs. */
    public static void onNavigationServiceChanged() {
        final int generation;
        final int activeLifecycleGeneration;
        final IContext activeContext;
        synchronized (lock) {
            if (!active) return;
            generation = ++serviceChangeGeneration;
            activeLifecycleGeneration = lifecycleGeneration;
            activeContext = desiredContext;
        }
        Thread t = new Thread(new Runnable() {
            public void run() {
                if (!sleepInterruptibly(50)) return;
                synchronized (lifecycleLock) {
                    synchronized (lock) {
                        if (!active || generation != serviceChangeGeneration
                                || activeLifecycleGeneration != lifecycleGeneration
                                || lifecycleAppliedGeneration
                                    != activeLifecycleGeneration) return;
                    }
                    stopRetry();
                    try { MODULES[RGD_MODULE_INDEX].stop(); }
                    catch (Throwable x) { Log.w(TAG, "rgd rebind stop: " + x); }
                    synchronized (lock) { started[RGD_MODULE_INDEX] = false; }
                    Log.i(TAG, "Navigation service changed - rebinding RGD");
                    if (!startPass(activeLifecycleGeneration)
                            && lifecycleCurrent(activeLifecycleGeneration, true,
                                                activeContext)) {
                        startRetry(activeLifecycleGeneration);
                    }
                }
            }
        }, "carplay-rgd-rebind");
        t.setDaemon(true);
        t.start();
    }

    /* start every not-yet-started module; return true when all are started. */
    private static boolean startPass(int expectedLifecycleGeneration) {
        FrameworkRef fw;
        synchronized (lock) {
            if (!active || expectedLifecycleGeneration != lifecycleGeneration
                    || fwRef == null || !fwRef.isReady()) {
                return false;
            }
            fw = fwRef;
        }

        /* Every caller holds lifecycleLock, which serializes module start/stop and
         * keeps active/fwRef stable for this pass.  Never hold the smaller state
         * lock across Module.start(): AltScreenModule/RgdModule enter the static
         * AltScreenNavStatusGate monitor, while NavigationJobs enters that monitor
         * before calling onNavigationServiceChanged() (which takes this lock).
         * Holding both in the old order made cold boot an ABBA deadlock. */
        boolean allUp = true;
        for (int i = 0; i < MODULES.length; i++) {
            boolean altScreenReady;
            synchronized (lock) {
                if (!active || expectedLifecycleGeneration != lifecycleGeneration
                        || fwRef != fw) return false;
                if (started[i]) continue;
                altScreenReady = started[0];
            }
            if (i == RGD_MODULE_INDEX && !altScreenReady) {
                /* RGI must not consume/replay a snapshot before altScreen has reset
                 * navActive and physically owns ctx 81. */
                allUp = false;
                continue;
            }
            boolean ok;
            try { ok = MODULES[i].start(fw); }
            catch (Throwable t) { Log.w(TAG, MODULES[i].name() + " start threw: " + t); ok = false; }
            boolean current;
            synchronized (lock) {
                current = active && expectedLifecycleGeneration == lifecycleGeneration
                    && fwRef == fw;
                started[i] = current && ok;
            }
            if (!current) {
                /* A disconnect/reconnect was published while external start()
                 * ran.  Undo even a false-returning partial start here; the
                 * worker will apply the newer generation next. */
                try { MODULES[i].stop(); }
                catch (Throwable t) { Log.w(TAG, MODULES[i].name() + " stale-start stop: " + t); }
                return false;
            }
            if (ok) {
                Log.i(TAG, "started " + MODULES[i].name());
            } else {
                allUp = false;
            }
        }
        if (allUp) Log.i(TAG, "all modules started (" + MODULES.length + ")");
        return allUp;
    }

    private static void startRetry(final int expectedLifecycleGeneration) {
        stopRetry();
        final int generation;
        synchronized (lock) { generation = ++retryGeneration; }
        Thread t = new Thread(new Runnable() {
            public void run() {
                int n = 0;
                try {
                    while (true) {
                        /* Fast convergence during normal startup, then a low-rate indefinite wait
                         * for late Navigation/CombiBAP publication. */
                        long delay = n < 50 ? 200L : 2000L;
                        if (!sleepInterruptibly(delay)) return;
                        synchronized (lifecycleLock) {
                            synchronized (lock) {
                                if (!active || generation != retryGeneration
                                        || expectedLifecycleGeneration != lifecycleGeneration
                                        || retryThread != Thread.currentThread()) return;
                            }
                            if (startPass(expectedLifecycleGeneration)) return;
                        }
                        n++;
                        if (n == 50) Log.w(TAG, "modules still pending after 10 s; continuing low-rate retry");
                    }
                } finally {
                    synchronized (lock) {
                        if (retryThread == Thread.currentThread()) retryThread = null;
                    }
                }
            }
        }, "carplay-retry");
        t.setDaemon(true);
        synchronized (lock) { retryThread = t; }
        t.start();
    }

    private static void stopRetry() {
        Thread t;
        synchronized (lock) { retryGeneration++; t = retryThread; retryThread = null; }
        if (t != null) t.interrupt();
    }

    private static boolean sleepInterruptibly(long ms) {
        try { Thread.sleep(ms); return true; }
        catch (InterruptedException e) { Thread.currentThread().interrupt(); return false; }
    }
}
