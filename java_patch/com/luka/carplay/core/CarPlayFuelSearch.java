/*
 * CarPlayFuelSearch -- suppresses the stock low-fuel "find station" offer while CarPlay
 * actively guides navigation and the iPhone subscribes to VehicleStatus RangeWarning (0xA100
 * param 6 / MFi R29 section 97.18).
 *
 * Uses the persistent CarplayBus sticky event EVT_VEHICLE_STATUS_SUB (0x0046) bound to the active
 * bus connection generation, avoiding /tmp lease files and wall-clock jumps.  A disconnected bus,
 * missing/expired subscription, inactive CarPlay session, or native guidance keeps the stock MMI
 * fuel warning enabled.
 *
 * Java 1.4 / Foundation 1.1 (no generics/autoboxing).
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.core;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.framework.Log;
import org.dsi.ifc.carplay.AppState;
import org.dsi.ifc.carplay.DSICarplay;

public final class CarPlayFuelSearch implements CarplayBus.Listener {
    private static final String TAG = "FuelSearch";

    /** UnboundPartialPopupsNavi.M_A_P_P_O_P_U_P_G_A_S_W_A_R_N_I_N_G_M_A_I_N */
    public static final int FUEL_WARNING_POPUP_ID = 400103;

    /* ATTRVALIDFLAG_VALID (1); confirmation snapshots carry bit 0x80 alongside validity. */
    private static final int MODE_VALID = 1;
    private static final int MODE_CONFIRMATION = 0x80;

    /* hook/vehicle/vehicle_hook.h VEH_WANT_WARNING */
    static final int WANT_RANGE_WARNING = 0x04;

    private static final CarPlayFuelSearch INSTANCE = new CarPlayFuelSearch();

    private static CarplayBus busOverride;
    private static boolean started;
    private static boolean connected;
    private static boolean phoneGuidance;
    private static int statusWantMask;
    private static int statusWantGeneration;
    private static boolean loggedSuppressed;

    private CarPlayFuelSearch() {}

    private static CarplayBus bus() {
        CarplayBus b = busOverride;
        return b != null ? b : CarplayBus.getInstance();
    }

    /** Test hook: attach an isolated ephemeral-port CarplayBus instead of :19810. */
    static synchronized void attachBusForTest(CarplayBus bus) {
        busOverride = bus;
        statusWantMask = 0;
        statusWantGeneration = 0;
        loggedSuppressed = false;
        started = false;
        if (bus != null) {
            started = true;
            bus.on(CarplayBus.EVT_VEHICLE_STATUS_SUB, INSTANCE);
        }
    }

    /** Idempotent CarplayBus listener registration (safe to call from startTransport / tests). */
    public static void ensureStarted() {
        CarplayBus target;
        synchronized (CarPlayFuelSearch.class) {
            if (started) return;
            started = true;
            target = bus();
        }
        target.on(CarplayBus.EVT_VEHICLE_STATUS_SUB, INSTANCE);
    }

    public static synchronized void session(boolean active) {
        connected = active;
        if (!active) {
            phoneGuidance = false;
        }
        loggedSuppressed = false;
    }

    public static synchronized void updateMode(AppState[] states, int validity) {
        if ((validity & ~MODE_CONFIRMATION) != MODE_VALID) {
            phoneGuidance = false;
            return;
        }
        boolean nextGuidance = false;
        if (states != null) {
            for (int i = 0; i < states.length; i++) {
                AppState state = states[i];
                if (state != null && state.getAppStateID() == DSICarplay.APPLICATIONID_NAVIGATION) {
                    nextGuidance = (state.getOwner() == DSICarplay.APPLICATIONOWNER_DEVICE);
                    break;
                }
            }
        }
        phoneGuidance = nextGuidance;
    }

    public void onFrame(int type, int flags, byte[] p, int len) {
        if (type != CarplayBus.EVT_VEHICLE_STATUS_SUB || p == null || len < 1) return;
        if ((flags & CarplayBus.FLAG_BINARY) == 0) return;
        int gen = bus().getDispatchGeneration();
        synchronized (CarPlayFuelSearch.class) {
            statusWantMask = p[0] & 0xFF;
            statusWantGeneration = gen;
        }
    }

    public static synchronized boolean suppressNativeOffer() {
        CarplayBus activeBus = bus();
        boolean suppress = connected
            && phoneGuidance
            && activeBus.isConnected()
            && statusWantGeneration == activeBus.getConnectionGeneration()
            && (statusWantMask & WANT_RANGE_WARNING) != 0;
        if (suppress) {
            if (!loggedSuppressed) {
                loggedSuppressed = true;
                Log.i(TAG, "suppressing native low-fuel popup (CarPlay guides + RangeWarning subscribed)");
            }
        } else {
            loggedSuppressed = false;
        }
        return suppress;
    }
}
