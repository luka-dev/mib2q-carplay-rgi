/*
 * One-shot TerminalMode / CarPlay pairing reset triggered by installer marker
 * /mnt/persist/carplay/reset_tm_once.
 *
 * Runs all TerminalMode persistence operations strictly on TerminalMode's own
 * single-threaded DispatcherBase (IDeviceManager + TMDeviceControl.deleteFromPersistence,
 * followed in FIFO order by IStreamableStorageContainer.writeListToStorage(empty)) so
 * there is zero race with async TMDeviceControl$6 / TMDeviceStorekeeper writes.
 *
 * For SmartphoneIntegration (native SI), opens a one-shot OSGi ServiceTracker for the
 * real org.dsi.ifc.smartphoneintegration.DSISmartphoneIntegration service (never hitting
 * NullDSISmartphoneIntegration during early boot) and invokes requestFactorySettings(1)
 * as soon as SI binds. Does NOT leave TMDeviceStorekeeper.isFactoryResetRequested stuck
 * true, so new phones paired immediately after reset are persisted normally.
 *
 * Java 1.4 / Foundation 1.1 compatible (no generics, no autoboxing).
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.connectivity;

import com.luka.carplay.framework.Log;
import de.audi.app.terminalmode.IContext;
import de.audi.app.terminalmode.device.IDeviceListListener;
import de.audi.app.terminalmode.device.IDeviceManager;
import de.audi.app.terminalmode.device.TMDevice;
import de.audi.app.terminalmode.device.TMDeviceControl;
import de.audi.app.terminalmode.util.IStreamableStorageContainer;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.utils.generics.GIterator;
import de.audi.atip.utils.generics.GList;
import de.esolutions.fw.util.commons.job.DispatcherBase;
import java.io.File;
import java.util.ArrayList;
import org.dsi.ifc.smartphoneintegration.DSISmartphoneIntegration;
import org.osgi.framework.BundleContext;
import org.osgi.framework.ServiceReference;
import org.osgi.util.tracker.ServiceTracker;
import org.osgi.util.tracker.ServiceTrackerCustomizer;

public final class CarPlayPairingReset {
    private static final String TAG = "CarPlayReset";
    public static final String DEFAULT_TM_RESET_MARKER = "/mnt/persist/carplay/reset_tm_once";
    private static final long TM_LOAD_DELAY_MS = 2500L;
    private static final long TM_STORAGE_SETTLE_MS = 500L;
    private static final Object LOCK = new Object();
    private static boolean attempted;
    private static boolean tmResetDone;
    private static boolean siResetDone;
    private static ServiceTracker siTracker;
    private static volatile String markerPath = DEFAULT_TM_RESET_MARKER;

    private CarPlayPairingReset() {}

    /** Test seam to point the marker at a temporary file and reset one-shot flags. */
    public static void setMarkerPathForTest(String path) {
        ServiceTracker oldTracker;
        synchronized (LOCK) {
            markerPath = path != null ? path : DEFAULT_TM_RESET_MARKER;
            attempted = false;
            tmResetDone = false;
            siResetDone = false;
            oldTracker = siTracker;
            siTracker = null;
        }
        closeTrackerQuietly(oldTracker);
    }

    /** Schedule a one-shot TerminalMode / CarPlay device reset if the installer marker exists. */
    public static void runTerminalModeResetIfRequested(final IContext context) {
        if (context == null) return;
        final String path;
        synchronized (LOCK) {
            path = markerPath;
            if (attempted || !new File(path).exists()) return;
            attempted = true;
            tmResetDone = false;
            siResetDone = false;
        }

        /* Part A: TerminalMode persisted device list reset on TerminalMode's own dispatcher. */
        final DispatcherBase disp = context.getDispatcher();
        final Runnable tmStep = new Runnable() {
            public void run() {
                runTmDeviceDeleteStep(context, disp, path);
            }
        };
        if (disp != null) {
            try {
                disp.execute(tmStep, TM_LOAD_DELAY_MS);
            } catch (Throwable t) {
                Log.w(TAG, "dispatcher execute failed for TM reset: " + t);
                markTmDone(path);
            }
        } else {
            runTmDeviceDeleteStep(context, null, path);
        }

        /* Part B: Wait for real DSISmartphoneIntegration OSGi service (never NullDSI) and call
         * requestFactorySettings(1) once. ServiceTracker is opened strictly outside LOCK. */
        startOneShotSiResetTracker(context, path);
    }

    private static void runTmDeviceDeleteStep(final IContext context, final DispatcherBase disp,
                                              final String path) {
        int removed = 0;
        try {
            final IDeviceManager dm = context.getDeviceManager();
            if (dm != null) {
                final ArrayList snapshot = new ArrayList();
                final IDeviceListListener oneshot = new IDeviceListListener() {
                    public void updateDeviceList(GList list) {
                        if (list == null) return;
                        synchronized (snapshot) {
                            if (!snapshot.isEmpty()) return;
                            GIterator it = list.iterator();
                            while (it.hasNext()) {
                                Object item = it.next();
                                if (item instanceof TMDevice) snapshot.add(item);
                            }
                        }
                    }
                };
                try {
                    dm.addDeviceListListener(oneshot);
                } finally {
                    try { dm.removeDeviceListListener(oneshot); } catch (Throwable ignored) { }
                }
                ArrayList toDelete;
                synchronized (snapshot) {
                    toDelete = new ArrayList(snapshot);
                }
                for (int i = 0; i < toDelete.size(); i++) {
                    TMDevice dev = (TMDevice) toDelete.get(i);
                    try {
                        TMDeviceControl ctrl = dm.control(dev);
                        if (ctrl != null) {
                            ctrl.deleteFromPersistence();
                            removed++;
                        }
                    } catch (Throwable t) {
                        Log.w(TAG, "deleteFromPersistence failed: " + t);
                    }
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "DeviceManager list reset failed: " + t);
        }

        final int removedCount = removed;
        final Runnable storageStep = new Runnable() {
            public void run() {
                try {
                    /* Only force an empty storage write after queued TMDeviceControl$6 deletes
                     * have drained on the same dispatcher thread, avoiding write races. */
                    boolean anyRemaining = false;
                    IDeviceManager dm2 = context.getDeviceManager();
                    if (dm2 != null) {
                        final boolean[] found = new boolean[]{ false };
                        IDeviceListListener probe = new IDeviceListListener() {
                            public void updateDeviceList(GList list) {
                                if (list != null && !list.isEmpty()) found[0] = true;
                            }
                        };
                        try { dm2.addDeviceListListener(probe); }
                        finally { try { dm2.removeDeviceListListener(probe); } catch (Throwable ignored) { } }
                        anyRemaining = found[0];
                    }
                    if (!anyRemaining) {
                        Object stObj = context.get(IStreamableStorageContainer.class);
                        if (stObj instanceof IStreamableStorageContainer) {
                            ((IStreamableStorageContainer) stObj).writeListToStorage(new ArrayList());
                        }
                    }
                } catch (Throwable t) {
                    Log.w(TAG, "storage writeListToStorage(empty) failed: " + t);
                }
                Log.i(TAG, "TerminalMode device reset step complete (removed=" + removedCount + ")");
                markTmDone(path);
            }
        };
        if (disp != null) {
            try {
                disp.execute(storageStep, TM_STORAGE_SETTLE_MS);
                return;
            } catch (Throwable t) {
                Log.w(TAG, "dispatcher execute failed for storage settle: " + t);
            }
        }
        storageStep.run();
    }

    private static void startOneShotSiResetTracker(IContext context, final String path) {
        IFrameworkAccess fw = null;
        try { fw = context.getFramework(); } catch (Throwable t) { /* ignore */ }
        final BundleContext bc = (fw != null) ? fw.getBundleCxt() : null;
        if (bc == null) {
            markSiDone(path);
            return;
        }
        final ServiceTracker tracker;
        try {
            tracker = new ServiceTracker(bc, DSISmartphoneIntegration.class.getName(),
                new ServiceTrackerCustomizer() {
                    public Object addingService(ServiceReference ref) {
                        Object svc = bc.getService(ref);
                        if (svc instanceof DSISmartphoneIntegration) {
                            boolean fire = false;
                            synchronized (LOCK) {
                                if (!siResetDone) {
                                    siResetDone = true;
                                    fire = true;
                                }
                            }
                            if (fire) {
                                try {
                                    ((DSISmartphoneIntegration) svc).requestFactorySettings(1);
                                    Log.i(TAG, "DSISmartphoneIntegration.requestFactorySettings(1) sent");
                                } catch (Throwable t) {
                                    Log.w(TAG, "DSISmartphoneIntegration.requestFactorySettings failed: " + t);
                                }
                                maybeDeleteMarker(path);
                                closeSiTrackerAsync();
                            }
                        }
                        return svc;
                    }
                    public void modifiedService(ServiceReference ref, Object svc) {}
                    public void removedService(ServiceReference ref, Object svc) {
                        try { bc.ungetService(ref); } catch (Throwable t) { /* ignore */ }
                    }
                });
        } catch (Throwable t) {
            Log.w(TAG, "failed creating DSISmartphoneIntegration reset tracker: " + t);
            markSiDone(path);
            return;
        }
        synchronized (LOCK) {
            if (siResetDone) return;
            siTracker = tracker;
        }
        try {
            tracker.open();
        } catch (Throwable t) {
            Log.w(TAG, "DSISmartphoneIntegration reset tracker open failed: " + t);
            markSiDone(path);
            closeSiTrackerAsync();
        }
    }

    private static void markTmDone(String path) {
        synchronized (LOCK) {
            tmResetDone = true;
        }
        maybeDeleteMarker(path);
    }

    private static void markSiDone(String path) {
        synchronized (LOCK) {
            siResetDone = true;
        }
        maybeDeleteMarker(path);
    }

    private static void maybeDeleteMarker(String path) {
        boolean bothDone;
        synchronized (LOCK) {
            bothDone = tmResetDone && siResetDone;
        }
        if (!bothDone || path == null) return;
        try {
            File marker = new File(path);
            if (marker.exists() && !marker.delete()) {
                Log.w(TAG, "could not delete reset marker " + path);
            } else {
                Log.i(TAG, "TerminalMode + SI pairing reset complete");
            }
        } catch (Throwable t) {
            Log.w(TAG, "failed deleting reset marker: " + t);
        }
    }

    private static void closeSiTrackerAsync() {
        final ServiceTracker toClose;
        synchronized (LOCK) {
            toClose = siTracker;
            siTracker = null;
        }
        if (toClose == null) return;
        Thread t = new Thread(new Runnable() {
            public void run() {
                closeTrackerQuietly(toClose);
            }
        }, "carplay-tm-reset-close");
        t.setDaemon(true);
        try { t.start(); } catch (Throwable ignored) { }
    }

    private static void closeTrackerQuietly(ServiceTracker tracker) {
        if (tracker != null) {
            try { tracker.close(); } catch (Throwable ignored) { }
        }
    }
}
