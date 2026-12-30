/*
 * CarPlay hides navigation ownership updates from the stock HMI. Stop any
 * active Audi route when the phone takes navigation ownership, including
 * when Audi resumed a route after CarPlay connected.
 */
package com.luka.carplay.rgd;

import com.luka.carplay.framework.Log;
import org.dsi.ifc.carplay.AppState;
import org.dsi.ifc.carplay.DSICarplay;

public final class NativeRouteStop {
    private static final String TAG = "NativeRouteStop";
    /* CarPlay's NAVI owner as DSICarplay reports it: 0 none, 1 the car, 2 the phone. */
    static final int OWNER_PHONE = DSICarplay.APPLICATIONOWNER_DEVICE;
    /* ATTRVALIDFLAG_VALID (1); confirmation snapshots carry bit 0x80 alongside validity. */
    private static final int MODE_VALID = 1;
    private static final int MODE_CONFIRMATION = 0x80;

    /** The native navigation, replaceable by tests. */
    interface NativeNavigation {
        /** Stops native route guidance; false when there was no route.  Recheck ownership
         * after any native lookup and immediately before entering the stock stop command. */
        boolean stopIfGuiding(Ownership ownership) throws Exception;
    }

    private static volatile NativeNavigation nativeNavigation = new NativeNavigation() {
        public boolean stopIfGuiding(Ownership ownership) {
            de.audi.tghu.navi.app.Navigation navi = de.audi.tghu.navi.app.Navigation.getInstance();
            if (navi == null) return false;
            de.audi.tghu.navi.app.routeguidance.IRouteManager rm = navi.getRouteManager();
            if (rm == null) return false;
            de.audi.tghu.navi.app.cluster.ClusterService cs = navi.getClusterService();
            de.audi.tghu.navi.app.command.DSIResponseContainer container =
                cs != null ? cs.getDSIResponseContainer() : null;
            if (container != null && !container.isRgActive()
                    && container.getRgRouteCalculationState() == 0) {
                return false;
            }
            if (rm.getRoute() == null) return false;
            /* Native lookups can take time or re-enter HMI ownership callbacks.  Validate
             * again at the last point before entering stock's stop command list. */
            if (!ownership.isCurrent()) return false;
            rm.stopRouteGuidance();
            return true;
        }
    };

    private static int owner;
    private static Ownership currentOwnership;

    /** An identity generation: returning to phone ownership never revives an old worker. */
    static final class Ownership {
        boolean isCurrent() {
            synchronized (NativeRouteStop.class) {
                return owner == OWNER_PHONE && currentOwnership == this;
            }
        }
    }

    interface WorkerStarter { void start(Runnable work); }

    private static final WorkerStarter DEFAULT_WORKER_STARTER = new WorkerStarter() {
        public void start(Runnable work) {
            Thread t = new Thread(work, "carplay-native-route-stop");
            t.setDaemon(true);
            t.start();
        }
    };
    private static volatile WorkerStarter workerStarter = DEFAULT_WORKER_STARTER;

    private NativeRouteStop() {}

    /** Inspect full DSICarplay.updateMode snapshot (including invalid, confirmation and
     *  NAVI-absent snapshots) so ownership never stays latched at phone across transitions. */
    public static void onModeUpdate(AppState[] states, int validity) {
        if ((validity & ~MODE_CONFIRMATION) != MODE_VALID) {
            onNavigationOwner(0);
            return;
        }
        int nextOwner = 0;
        if (states != null) {
            for (int i = 0; i < states.length; i++) {
                AppState state = states[i];
                if (state != null && state.getAppStateID() == DSICarplay.APPLICATIONID_NAVIGATION) {
                    nextOwner = state.getOwner();
                    break;
                }
            }
        }
        onNavigationOwner(nextOwner);
    }

    /** CarPlay's NAVI owner (CarplayDSILifecycleController.updateMode), 0 at disconnect. */
    public static void onNavigationOwner(int now) {
        final Ownership ownership;
        synchronized (NativeRouteStop.class) {
            if (now == owner) return;
            owner = now;
            currentOwnership = now == OWNER_PHONE ? new Ownership() : null;
            ownership = currentOwnership;
        }
        if (ownership == null) return;
        /* Off the DSI dispatcher: stopRouteGuidance walks stock's whole stop command list.
         * Neither thread startup nor any native/HMI callback runs under the owner monitor. */
        try {
            workerStarter.start(new Runnable() {
                public void run() { stopNative(ownership); }
            });
        } catch (Throwable t) {
            synchronized (NativeRouteStop.class) {
                if (currentOwnership == ownership) {
                    owner = 0;
                    currentOwnership = null;
                }
            }
            Log.w(TAG, "phone took CarPlay navigation: starting stop worker failed: " + t);
        }
    }

    static void stopNative(Ownership ownership) {
        if (!ownership.isCurrent()) return;
        /* This admits a current worker into native navigation, which checks once more before
         * stopRouteGuidance.  Once that stock command starts it cannot be revoked here. */
        try {
            if (nativeNavigation.stopIfGuiding(ownership)) {
                Log.w(TAG, "phone took CarPlay navigation: Audi route guidance stopped");
            } else {
                Log.i(TAG, "phone took CarPlay navigation: no Audi route");
            }
        } catch (Throwable t) {
            Log.w(TAG, "phone took CarPlay navigation: stopping Audi route guidance failed: " + t);
        }
    }

    static void setNativeNavigation(NativeNavigation n) { nativeNavigation = n; }
    static void setWorkerStarter(WorkerStarter s) {
        workerStarter = s != null ? s : DEFAULT_WORKER_STARTER;
    }
}
