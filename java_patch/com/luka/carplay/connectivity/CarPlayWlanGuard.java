/*
 * Wireless CarPlay WLAN Guard.
 *
 * Tracks stock org.dsi.ifc.networking.DSIWLAN via a standalone OSGi
 * ServiceTracker and registers its GuardListener as an OSGi
 * org.dsi.ifc.base.DSIListener (DEVICE_NAME=DSIWLANListener, DEVICE_INSTANCE)
 * so DSIWLANDispatcher delivers responseSet* and asyncException callbacks
 * (setNotification() alone only subscribes to attribute updates). Zero stock
 * de.audi.app.wlan.* classes are shadowed; DSIWLAN and DSIWLANListener are
 * byte-identical across all supported US/EU/CN jars and Profile shares the same
 * fields and constructor.
 *
 * Note: because DSIWLANDispatcher broadcasts responseSet* to all registered
 * DSIWLANListeners without going through AbstractWlanApplication's
 * CommandListManager, stock WLANDSIListener may log an informational
 * "Expected to be handled by a Command!" when an idle guard command finishes,
 * and if a stock WLAN command of the same kind is concurrently active on
 * CommandListManager, a matching guard response can finish that stock command
 * early. A brief SETTLE_DELAY_MS debounce after external state transitions minimizes
 * overlap with in-flight stock WLAN commands, and handleCommandResponse()
 * ignores responses when inFlightKind does not match so stock responses cannot
 * corrupt guard retry gates.
 *
 * When Wireless CarPlay is installed and enabled (and MMI is not in standby):
 *   1. Keeps DSIWLAN role in an AP-capable mode (ROLE_AP or
 *      ROLE_AP_CLIENT_COMBINED so stock auto-tethering is not fought; non-AP
 *      roles such as ROLE_CLIENT/ROLE_ADHOC are switched to ROLE_AP).
 *   2. Keeps RF active when RFSTATES_RF_OFF (never pushes against hardware
 *      fault, overheat RF_NOT_OPERATIONAL_TEMPERATURE, RF_NOT_ALLOWED, or
 *      ATTR_WLANENABLED == false).
 *   3. Keeps hotspot SSID broadcast enabled (Profile.sSIDBroadcast == true)
 *      via DSIWLAN.setProfile() using a defensive copy of the latest valid
 *      Profile, strictly refusing to call setProfile() when SSID or active
 *      passphrase looks missing/redacted.
 *
 * Also exposes isWlanLockActive() for CarPlaySettingsUi's locked ChoiceModel
 * wrappers on stock WLAN ON/OFF (2500229) and SSID visibility (2500020) so
 * manual OFF/Hidden clicks are blocked with a hint popup before reaching
 * connectionmanager.
 *
 * Java 1.4 / Foundation 1.1 compatible (no generics, no autoboxing).
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.connectivity;

import com.luka.carplay.framework.Log;
import de.audi.atip.base.IFrameworkAccess;
import java.io.File;
import java.util.Hashtable;
import java.util.Timer;
import java.util.TimerTask;
import org.dsi.ifc.base.DSIListener;
import org.dsi.ifc.networking.DSIWLAN;
import org.dsi.ifc.networking.DSIWLANListener;
import org.dsi.ifc.networking.DiscoveredNetwork;
import org.dsi.ifc.networking.Node;
import org.dsi.ifc.networking.Profile;
import org.osgi.framework.BundleContext;
import org.osgi.framework.ServiceReference;
import org.osgi.framework.ServiceRegistration;
import org.osgi.util.tracker.ServiceTracker;
import org.osgi.util.tracker.ServiceTrackerCustomizer;

public final class CarPlayWlanGuard {
    private static final String TAG = "CarPlayWlanGuard";

    public static final String DEFAULT_INSTALLED_PATH = "/mnt/app/root/hooks/wireless-daemon";
    public static final String DEFAULT_READY_PATH = CarPlayBtProfileGuard.DEFAULT_READY_PATH;

    public static final long CMD_THROTTLE_MS = 5000L;
    public static final long INSTALLED_CACHE_MS = 5000L;
    public static final long INITIAL_SNAPSHOT_GRACE_MS = 1000L;
    public static final long SETTLE_DELAY_MS = 1000L;
    public static final long RF_OFF_SETTLE_DELAY_MS = 5000L;
    public static final long CLAMP_S_OFF_SETTLE_MS = 8000L;
    public static final long WAKE_GRACE_MS = 15000L;
    public static final int MAX_CONSECUTIVE_FAILURES = 3;
    public static final int MAX_ATTEMPTS_WITHOUT_CHANGE = 5;

    private static final int VALID_FLAG = 1;

    private static final int CMD_NONE = 0;
    private static final int CMD_ROLE = 1;
    private static final int CMD_RF = 2;
    private static final int CMD_PROFILE = 3;

    /* Subscribe to wlanEnabled and startupState first so initial gating
     * callbacks arrive before role/rfActive/profile when emitted in order. */
    private static final int[] WATCHED_ATTRS = new int[]{
        DSIWLAN.ATTR_WLANENABLED,
        DSIWLAN.ATTR_STARTUPSTATE,
        DSIWLAN.ATTR_ROLE,
        DSIWLAN.ATTR_RFACTIVE,
        DSIWLAN.ATTR_PROFILE
    };

    private static final class CmdGate {
        long lastSentMs = Long.MIN_VALUE;
        int failures = 0;
        int attempts = 0;
        boolean exhaustedLogged = false;

        void reset() {
            lastSentMs = Long.MIN_VALUE;
            failures = 0;
            attempts = 0;
            exhaustedLogged = false;
        }

        void onSatisfied() {
            failures = 0;
            attempts = 0;
            exhaustedLogged = false;
        }

        void onSuccessResponse() {
            failures = 0;
        }

        void onFailureResponse() {
            failures++;
        }

        boolean isExhausted() {
            return failures >= MAX_CONSECUTIVE_FAILURES
                || attempts >= MAX_ATTEMPTS_WITHOUT_CHANGE;
        }

        long remainingThrottleMs(long nowMs) {
            return remainingWindowMs(lastSentMs, nowMs, CMD_THROTTLE_MS);
        }

        void recordSent(long nowMs) {
            lastSentMs = nowMs;
            attempts++;
        }

        void rollbackSent(long prevLastSentMs) {
            lastSentMs = prevLastSentMs;
            if (attempts > 0) attempts--;
        }
    }

    private static final Object LOCK = new Object();

    private static IFrameworkAccess savedFw;
    private static ServiceTracker tracker;
    private static DSIWLAN activeDsi;
    private static DSIWLANListener activeListener;
    private static ServiceRegistration activeListenerReg;

    private static String installedPath = DEFAULT_INSTALLED_PATH;
    private static String readyPath = DEFAULT_READY_PATH;
    private static int installedOverride = -1; // -1 = check filesystem, 0 = false, 1 = true
    private static boolean installedCached = false;
    private static long installedCheckedAtMs = Long.MIN_VALUE;
    private static volatile long clockOverrideMs = Long.MIN_VALUE;

    private static boolean powerStandby = false;
    private static int clampSState = -1;
    private static int stateRevision = 0;
    private static long clampSOffSettleSinceMs = Long.MIN_VALUE;
    private static long wakeGraceSinceMs = Long.MIN_VALUE;

    private static long attachedAtMs = Long.MIN_VALUE;
    private static long settleSinceMs = Long.MIN_VALUE;
    private static long rfOffSettleSinceMs = Long.MIN_VALUE;
    private static long rfOffObservedAtMs = Long.MIN_VALUE;
    private static boolean startupStateSeen = false;
    private static int startupState = -1;
    private static boolean wlanEnabledSeen = false;
    private static boolean wlanEnabled = true;
    private static boolean roleSeen = false;
    private static int role = -1;
    private static boolean rfActiveSeen = false;
    private static int rfActive = -1;
    private static Profile cachedProfile = null;
    private static boolean unsafeProfileWarned = false;
    private static boolean lastSsidWarningLatched = false;
    private static int lastLoggedSuppressedHotspotError = -1;

    private static final CmdGate roleGate = new CmdGate();
    private static final CmdGate rfGate = new CmdGate();
    private static final CmdGate profileGate = new CmdGate();
    private static int inFlightKind = CMD_NONE;
    private static long inFlightId = 0L;
    private static long nextInFlightId = 0L;
    private static long inFlightSinceMs = Long.MIN_VALUE;

    private static Timer retryTimer;
    private static TimerTask pendingRetryTask;
    private static long pendingRetryAtMs = Long.MIN_VALUE;
    private static boolean disableTimerForTest = false;

    private CarPlayWlanGuard() {}

    private static long nowMs() {
        long ov = clockOverrideMs;
        return (ov != Long.MIN_VALUE) ? ov : System.currentTimeMillis();
    }

    private static long remainingWindowMs(long sinceMs, long nowMs, long windowMs) {
        if (sinceMs == Long.MIN_VALUE || nowMs < sinceMs || windowMs <= 0L) return 0L;
        long elapsed = nowMs - sinceMs;
        if (elapsed < 0L || elapsed >= windowMs) return 0L;
        return windowMs - elapsed;
    }

    static boolean isApRole(int r) {
        return r == DSIWLAN.ROLES_ROLE_AP
            || r == DSIWLAN.ROLES_ROLE_AP_CLIENT_COMBINED;
    }

    static boolean isBlockedRfState(int state) {
        return state == DSIWLAN.RFSTATES_RF_NOT_OPERATIONAL
            || state == DSIWLAN.RFSTATES_RF_NOT_OPERATIONAL_TEMPERATURE
            || state == DSIWLAN.RFSTATES_RF_NOT_ALLOWED;
    }

    static boolean isSafeProfileToUpdate(Profile p) {
        if (p == null) return false;
        if (p.sSID == null || p.sSID.length() == 0) return false;
        if (p.cryptoModel <= 0) return false;
        /* Stock AbstractHotSpotProfile.requestSetProfile() writes AM_NONE (1) for
         * WPA2/WPA/WAPI and AM_PSK (2) only for WEP, so only allow a missing key
         * when both authenticationModel == AM_NONE and cryptoModel == CM_PLAINTEXT. */
        if (p.cryptoModel == DSIWLAN.CRYPTOMODELS_CM_PLAINTEXT) {
            return p.authenticationModel == DSIWLAN.AUTHENTICATIONMODELS_AM_NONE;
        }
        if (p.keys == null || p.keyNumber < 0 || p.keyNumber >= p.keys.length) {
            return false;
        }
        String activeKey = p.keys[p.keyNumber];
        if (activeKey == null) return false;
        int len = activeKey.length();
        if (p.cryptoModel == DSIWLAN.CRYPTOMODELS_CM_WEP64) {
            return len >= 5;
        }
        if (p.cryptoModel == DSIWLAN.CRYPTOMODELS_CM_WEP128) {
            return len >= 13;
        }
        return len >= 8;
    }

    static Profile cloneProfile(Profile p, boolean ssidBroadcast) {
        if (p == null) return null;
        String[] keysCopy = null;
        if (p.keys != null) {
            keysCopy = new String[p.keys.length];
            System.arraycopy(p.keys, 0, keysCopy, 0, p.keys.length);
        }
        return new Profile(
            p.identifier,
            p.name,
            keysCopy,
            p.keyNumber,
            ssidBroadcast,
            p.sSID,
            p.cryptoModel,
            p.authenticationModel,
            p.active,
            p.channel
        );
    }

    /** True when Wireless CarPlay is installed on the unit (guards wired-only installs
     *  where WIRELESS_CARPLAY_DEFAULT is still 1). */
    public static boolean isWirelessInstalled() {
        return isWirelessInstalled(nowMs(), false);
    }

    private static boolean isWirelessInstalled(long now, boolean forceRefresh) {
        String inst;
        String ready;
        synchronized (LOCK) {
            if (installedOverride >= 0) return installedOverride != 0;
            if (!forceRefresh && installedCheckedAtMs != Long.MIN_VALUE
                    && now >= installedCheckedAtMs
                    && remainingWindowMs(installedCheckedAtMs, now, INSTALLED_CACHE_MS) > 0L) {
                return installedCached;
            }
            inst = installedPath;
            ready = readyPath;
        }
        boolean found = false;
        try {
            found = (inst != null && new File(inst).exists())
                || (ready != null && new File(ready).exists());
        } catch (Throwable t) {
            found = false;
        }
        synchronized (LOCK) {
            if (installedOverride >= 0) return installedOverride != 0;
            installedCached = found;
            installedCheckedAtMs = now;
        }
        return found;
    }

    /** True when Wireless CarPlay is installed & enabled and DSIWLAN reports a hidden
     *  hotspot SSID (sSIDBroadcast=false) that the guard could not auto-enable
     *  (unsafe/redacted profile, exhausted retry cap, or WLAN disabled/failed/blocked).
     *  Side-effect free. */
    public static boolean isSsidHiddenWarningActive() {
        if (!CarPlaySettingsUi.isWirelessCarPlayLoaded()) return false;
        if (!CarPlaySettingsUi.isWirelessCarPlayEnabled()) return false;
        if (!isWirelessInstalled(nowMs(), false)) return false;
        synchronized (LOCK) {
            return isSsidHiddenWarningLocked(nowMs());
        }
    }

    /** Package-private UI reader called on the HMI EDT when building or refreshing the
     *  Wireless CarPlay row. Records the displayed warning state under LOCK so a later
     *  visibility recovery can never be swallowed by a stale latch. */
    static boolean sampleSsidHiddenWarningForUi() {
        boolean eligible = CarPlaySettingsUi.isWirelessCarPlayLoaded()
            && CarPlaySettingsUi.isWirelessCarPlayEnabled()
            && isWirelessInstalled(nowMs(), false);
        synchronized (LOCK) {
            boolean active = eligible && isSsidHiddenWarningLocked(nowMs());
            lastSsidWarningLatched = active;
            return active;
        }
    }

    private static boolean hasActiveHoldLocked(long now) {
        if (wakeGraceSinceMs != Long.MIN_VALUE
                && (now < wakeGraceSinceMs || remainingWindowMs(wakeGraceSinceMs, now, WAKE_GRACE_MS) > 0L)) {
            return true;
        }
        if (clampSOffSettleSinceMs != Long.MIN_VALUE
                && (now < clampSOffSettleSinceMs
                    || remainingWindowMs(clampSOffSettleSinceMs, now, CLAMP_S_OFF_SETTLE_MS) > 0L)) {
            return true;
        }
        return false;
    }

    private static boolean isSsidHiddenWarningLocked(long now) {
        if (cachedProfile == null || cachedProfile.sSIDBroadcast) return false;
        if (powerStandby || CarPlaySettingsUi.isPowerStandby()) return false;
        if (startupStateSeen && startupState == DSIWLAN.STARTUPSTATES_SUS_FAILED) return true;
        if (startupStateSeen && startupState == DSIWLAN.STARTUPSTATES_SUS_BOOTING) return false;
        if (inFlightKind == CMD_PROFILE) return false;
        if (hasActiveHoldLocked(now)) return false;
        if (!isSafeProfileToUpdate(cachedProfile)) return true;
        if (profileGate.isExhausted()) return true;
        if (wlanEnabledSeen && !wlanEnabled) return true;
        if (rfActiveSeen && isBlockedRfState(rfActive)) return true;
        if (roleSeen && !isApRole(role)
                && roleGate.isExhausted() && inFlightKind != CMD_ROLE) return true;
        if (roleSeen && isApRole(role) && rfActiveSeen
                && rfActive == DSIWLAN.RFSTATES_RF_OFF
                && rfGate.isExhausted() && inFlightKind != CMD_RF) return true;
        return false;
    }

    private static boolean consumeSsidWarningChangeLocked(long now) {
        boolean cur = isSsidHiddenWarningLocked(now);
        if (cur == lastSsidWarningLatched) return false;
        lastSsidWarningLatched = cur;
        return true;
    }

    private static boolean hasHiddenProfileBlockedByHoldLocked() {
        if (cachedProfile == null || cachedProfile.sSIDBroadcast) return false;
        if (startupStateSeen && startupState == DSIWLAN.STARTUPSTATES_SUS_BOOTING) return false;
        if (!isSafeProfileToUpdate(cachedProfile)) return true;
        if (profileGate.isExhausted() && inFlightKind != CMD_PROFILE) return true;
        if (wlanEnabledSeen && !wlanEnabled) return true;
        if (rfActiveSeen && isBlockedRfState(rfActive)) return true;
        if (roleSeen && !isApRole(role)
                && roleGate.isExhausted() && inFlightKind != CMD_ROLE) return true;
        if (roleSeen && isApRole(role) && rfActiveSeen
                && rfActive == DSIWLAN.RFSTATES_RF_OFF
                && rfGate.isExhausted() && inFlightKind != CMD_RF) return true;
        return false;
    }

    private static long activePowerHoldRemainingLocked(long now) {
        long wakeRem;
        if (wakeGraceSinceMs != Long.MIN_VALUE && now < wakeGraceSinceMs) {
            wakeGraceSinceMs = now;
            wakeRem = WAKE_GRACE_MS;
        } else {
            wakeRem = remainingWindowMs(wakeGraceSinceMs, now, WAKE_GRACE_MS);
            if (wakeRem == 0L) wakeGraceSinceMs = Long.MIN_VALUE;
        }
        long clampRem;
        if (clampSOffSettleSinceMs != Long.MIN_VALUE && now < clampSOffSettleSinceMs) {
            clampSOffSettleSinceMs = now;
            clampRem = CLAMP_S_OFF_SETTLE_MS;
        } else {
            clampRem = remainingWindowMs(clampSOffSettleSinceMs, now, CLAMP_S_OFF_SETTLE_MS);
            if (clampRem == 0L) clampSOffSettleSinceMs = Long.MIN_VALUE;
        }
        return (wakeRem > clampRem) ? wakeRem : clampRem;
    }

    private static boolean anyOtherKindNeededLocked(int excludeKind) {
        if (excludeKind != CMD_ROLE && isKindNeededLocked(CMD_ROLE) && !roleGate.isExhausted()) return true;
        if (excludeKind != CMD_RF && isKindNeededLocked(CMD_RF) && !rfGate.isExhausted()) return true;
        if (excludeKind != CMD_PROFILE && isKindNeededLocked(CMD_PROFILE) && !profileGate.isExhausted()) return true;
        return false;
    }

    /** Reconciles the single retry/watchdog timer when no DSI command is immediately
     *  dispatched (paused, invalidated profile, finished/errored command): expires any
     *  elapsed in-flight command and keeps the nearest deadline needed to either expire
     *  a pending flight (for hidden-SSID warning or another recovery step) or refresh a
     *  hidden-SSID warning suppressed by an active wake/ClampS power hold. */
    private static void reconcileDeferredTimerLocked(long now) {
        if (activeDsi == null || powerStandby || CarPlaySettingsUi.isPowerStandby()
                || !CarPlaySettingsUi.isWirelessCarPlayEnabled()) {
            cancelRetryLocked();
            return;
        }
        long wantDelay = Long.MAX_VALUE;
        if (inFlightKind != CMD_NONE) {
            long flightRem = remainingWindowMs(inFlightSinceMs, now, CMD_THROTTLE_MS);
            if (flightRem == 0L) {
                inFlightKind = CMD_NONE;
                inFlightId = 0L;
                inFlightSinceMs = Long.MIN_VALUE;
            } else {
                boolean flightMatters = anyOtherKindNeededLocked(inFlightKind)
                    || (inFlightKind == CMD_PROFILE
                        && cachedProfile != null && !cachedProfile.sSIDBroadcast
                        && (!startupStateSeen || startupState != DSIWLAN.STARTUPSTATES_SUS_BOOTING));
                if (flightMatters && flightRem < wantDelay) {
                    wantDelay = flightRem;
                }
            }
        }
        long powerHoldRem = activePowerHoldRemainingLocked(now);
        if (powerHoldRem > 0L && hasHiddenProfileBlockedByHoldLocked()) {
            if (powerHoldRem < wantDelay) {
                wantDelay = powerHoldRem;
            }
        }
        if (wantDelay != Long.MAX_VALUE) {
            scheduleRetryLocked(now, wantDelay);
        } else {
            cancelRetryLocked();
        }
    }

    private static void notifySsidWarningIfChanged(boolean changed) {
        if (!changed) return;
        try {
            CarPlaySettingsUi.requestWirelessSsidWarningSync();
        } catch (Throwable t) { /* never into DSI or timer thread */ }
    }

    /** True when the stock MMI WLAN ON/OFF and SSID visibility switches should block
     *  turning Wi-Fi OFF or hiding the hotspot SSID. */
    public static boolean isWlanLockActive() {
        if (!CarPlaySettingsUi.isWirelessCarPlayLoaded()) return false;
        if (!CarPlaySettingsUi.isWirelessCarPlayEnabled()) return false;
        if (!isWirelessInstalled(nowMs(), false)) return false;
        synchronized (LOCK) {
            if (wlanEnabledSeen && !wlanEnabled) return false;
            if (startupStateSeen && startupState == DSIWLAN.STARTUPSTATES_SUS_FAILED) return false;
            if (rfActiveSeen && isBlockedRfState(rfActive)) return false;
        }
        return true;
    }

    /** True when stock MMI's unsolicited WLAN hotspot "No data connection / insert SIM"
     *  popup (de.audi.app.data.core.online.ApplicationErrorHandlerHotspot -> showPopup(2500004))
     *  should be suppressed. When Wireless CarPlay keeps the MMI WLAN AP active and
     *  Car Wi-Fi Internet is OFF, an iPhone attaching to the AP for CarPlay trips
     *  ConnectedClientList -> IOnline.wlanHotspotActive(true) even though no hotspot
     *  internet was requested. Explicit Audi connect / Navigation / Phone SIM dialogs
     *  use separate handlers and stay untouched. */
    public static boolean shouldSuppressHotspotError(int errorWlan) {
        if (!isWlanLockActive()) return false;
        if (CarPlaySettingsUi.isWifiInternetEnabled()) return false;
        boolean shouldLog;
        synchronized (LOCK) {
            shouldLog = (lastLoggedSuppressedHotspotError != errorWlan);
            if (shouldLog) lastLoggedSuppressedHotspotError = errorWlan;
        }
        if (shouldLog) {
            Log.i(TAG, "suppressing unsolicited WLAN hotspot error " + errorWlan
                + " (Wireless CarPlay active, Car Wi-Fi Internet off)");
        }
        return true;
    }

    /** Start tracking org.dsi.ifc.networking.DSIWLAN. Idempotent. */
    public static void start(IFrameworkAccess fw) {
        if (fw == null) return;
        synchronized (LOCK) {
            savedFw = fw;
            if (tracker != null) return;
        }
        if (!isWirelessInstalled(nowMs(), true)) {
            return;
        }
        ServiceTracker newTracker = null;
        try {
            final BundleContext bc = fw.getBundleCxt();
            if (bc == null) return;
            final ServiceTracker[] holder = new ServiceTracker[1];
            boolean initClampOff = CarPlayBtProfileGuard.isClampSOff();
            synchronized (LOCK) {
                if (tracker != null || savedFw != fw) return;
                powerStandby = CarPlaySettingsUi.isPowerStandby();
                if (clampSState == -1 && initClampOff) clampSState = 0;
                newTracker = new ServiceTracker(bc, DSIWLAN.class.getName(), new ServiceTrackerCustomizer() {
                    public Object addingService(ServiceReference ref) {
                        Object svc = bc.getService(ref);
                        if (svc instanceof DSIWLAN) {
                            Object instProp = null;
                            try { instProp = ref.getProperty("DEVICE_INSTANCE"); } catch (Throwable t) { /* ignore */ }
                            Integer inst = (instProp instanceof Integer) ? (Integer) instProp : new Integer(0);
                            attachDsi((DSIWLAN) svc, bc, inst, holder[0]);
                        }
                        return svc;
                    }
                    public void modifiedService(ServiceReference ref, Object svc) {}
                    public void removedService(ServiceReference ref, Object svc) {
                        if (svc instanceof DSIWLAN) {
                            detachDsi((DSIWLAN) svc, holder[0]);
                        }
                        try { bc.ungetService(ref); } catch (Throwable t) { /* ignore */ }
                    }
                });
                holder[0] = newTracker;
                tracker = newTracker;
            }
            /* Open ServiceTracker strictly outside LOCK to avoid ABBA inversion with OSGi locks. */
            newTracker.open();
            boolean stoppedConcurrently;
            synchronized (LOCK) {
                stoppedConcurrently = (tracker != newTracker);
            }
            if (stoppedConcurrently) {
                try { newTracker.close(); } catch (Throwable t) { /* ignore */ }
                return;
            }
            Log.i(TAG, "DSIWLAN guard tracker started");
        } catch (Throwable t) {
            if (newTracker != null) {
                DSIWLAN oldDsi = null;
                DSIWLANListener oldListener = null;
                ServiceRegistration oldReg = null;
                boolean warnChanged = false;
                synchronized (LOCK) {
                    if (tracker == newTracker) {
                        tracker = null;
                        oldDsi = activeDsi;
                        oldListener = activeListener;
                        oldReg = activeListenerReg;
                        resetDsiStateLocked();
                        cancelRetryTimerLocked();
                        warnChanged = consumeSsidWarningChangeLocked(nowMs());
                    }
                }
                clearDsiNotification(oldDsi, oldListener);
                unregisterListener(oldReg);
                notifySsidWarningIfChanged(warnChanged);
                try { newTracker.close(); } catch (Throwable ignored) { /* ignore */ }
            }
            Log.w(TAG, "start failed: " + t);
        }
    }

    public static void stop() {
        ServiceTracker oldTracker;
        DSIWLAN oldDsi;
        DSIWLANListener oldListener;
        ServiceRegistration oldReg;
        boolean warnChanged;
        synchronized (LOCK) {
            savedFw = null;
            oldTracker = tracker;
            tracker = null;
            oldDsi = activeDsi;
            oldListener = activeListener;
            oldReg = activeListenerReg;
            clampSState = -1;
            clampSOffSettleSinceMs = Long.MIN_VALUE;
            wakeGraceSinceMs = Long.MIN_VALUE;
            stateRevision++;
            resetDsiStateLocked();
            cancelRetryTimerLocked();
            warnChanged = consumeSsidWarningChangeLocked(nowMs());
        }
        clearDsiNotification(oldDsi, oldListener);
        unregisterListener(oldReg);
        notifySsidWarningIfChanged(warnChanged);
        if (oldTracker != null) {
            try { oldTracker.close(); } catch (Throwable t) { /* ignore */ }
        }
    }

    /** Called by CarPlaySettingsUi when Wireless CarPlay toggle changes. */
    public static void onSettingsChanged() {
        boolean enabled;
        long now;
        synchronized (LOCK) {
            now = nowMs();
            enabled = CarPlaySettingsUi.isWirelessCarPlayEnabled();
            installedCheckedAtMs = Long.MIN_VALUE;
            resetGatesLocked();
            settleSinceMs = Long.MIN_VALUE;
            /* Preserve active power/RF hold windows across preference toggles so
             * OFF->ON during wake or ignition-off cannot race ConMan (#224). */
            stateRevision++;
            unsafeProfileWarned = false;
            lastLoggedSuppressedHotspotError = -1;
            if (!enabled) {
                cancelRetryLocked();
            }
            consumeSsidWarningChangeLocked(now);
        }
        if (!enabled) {
            notifySsidWarningIfChanged(true);
            return;
        }
        if (isWirelessInstalled(now, true)) {
            IFrameworkAccess f = null;
            synchronized (LOCK) {
                if (tracker == null && savedFw != null) f = savedFw;
            }
            if (f != null) {
                start(f);
            }
            evaluateAndDispatch();
        }
        notifySsidWarningIfChanged(true);
    }

    /** Called by CarPlaySettingsUi when DSIPowerManagement enters or leaves standby. */
    public static void onPowerStandbyChanged() {
        boolean warnChanged;
        boolean shouldEval = true;
        synchronized (LOCK) {
            long now = nowMs();
            boolean standby = CarPlaySettingsUi.isPowerStandby();
            boolean wasStandby = powerStandby;
            powerStandby = standby;
            stateRevision++;
            if (standby) {
                clampSOffSettleSinceMs = Long.MIN_VALUE;
                wakeGraceSinceMs = Long.MIN_VALUE;
                cancelRetryLocked();
                shouldEval = false;
            } else {
                resetGatesLocked();
                settleSinceMs = Long.MIN_VALUE;
                if (wasStandby) {
                    /* Let ConMan bring the WLAN AP up on its own after wake before intervening. */
                    wakeGraceSinceMs = now;
                }
            }
            warnChanged = consumeSsidWarningChangeLocked(now);
        }
        notifySsidWarningIfChanged(warnChanged);
        if (shouldEval) evaluateAndDispatch();
    }

    /** Called by CarPlayBtProfileGuard when DSIPowerManagement ClampS changes. */
    public static void onClampSChanged(int prevClampS, int nextClampS) {
        boolean warnChanged = false;
        boolean shouldEval = false;
        synchronized (LOCK) {
            long now = nowMs();
            clampSState = nextClampS;
            stateRevision++;
            if (prevClampS == 1 && nextClampS == 0) {
                /* Hold off WLAN enforcement briefly after ignition-off so ConMan
                 * tear-down and DSIPowerManagement standby finish without races. */
                clampSOffSettleSinceMs = now;
                shouldEval = true;
            } else if (prevClampS == 0 && nextClampS == 1) {
                clampSOffSettleSinceMs = Long.MIN_VALUE;
                wakeGraceSinceMs = now;
                shouldEval = true;
            }
            if (shouldEval) {
                warnChanged = consumeSsidWarningChangeLocked(now);
            }
        }
        notifySsidWarningIfChanged(warnChanged);
        if (shouldEval) evaluateAndDispatch();
    }

    /** Trigger a single evaluation pass (e.g. from the retry timer or host tests). */
    public static void evaluateNow() {
        evaluateAndDispatch();
    }

    static DSIWLANListener attachForTest(DSIWLAN dsi) {
        return attachDsi(dsi, null, new Integer(0), null);
    }

    static void detachForTest(DSIWLAN dsi) {
        detachDsi(dsi, null);
    }

    static boolean hasPendingRetryForTest() {
        synchronized (LOCK) {
            return pendingRetryAtMs != Long.MIN_VALUE;
        }
    }

    public static void configureForTest(int installedState, String instPath, String rdyPath,
                                        long initialClockMs, boolean disableTimer) {
        ServiceTracker oldTracker;
        DSIWLAN oldDsi;
        DSIWLANListener oldListener;
        ServiceRegistration oldReg;
        synchronized (LOCK) {
            savedFw = null;
            oldTracker = tracker;
            tracker = null;
            oldDsi = activeDsi;
            oldListener = activeListener;
            oldReg = activeListenerReg;
            resetDsiStateLocked();
            lastSsidWarningLatched = false;
            cancelRetryTimerLocked();
            installedOverride = installedState;
            installedPath = instPath;
            readyPath = rdyPath;
            installedCached = false;
            installedCheckedAtMs = Long.MIN_VALUE;
            clockOverrideMs = initialClockMs;
            powerStandby = false;
            clampSState = -1;
            stateRevision = 0;
            clampSOffSettleSinceMs = Long.MIN_VALUE;
            wakeGraceSinceMs = Long.MIN_VALUE;
            disableTimerForTest = disableTimer;
        }
        clearDsiNotification(oldDsi, oldListener);
        unregisterListener(oldReg);
        if (oldTracker != null) {
            try { oldTracker.close(); } catch (Throwable t) { /* ignore */ }
        }
    }

    public static void setClockForTest(long now) {
        clockOverrideMs = now;
    }

    private static DSIWLANListener attachDsi(DSIWLAN dsi, BundleContext bc,
                                             Integer instanceObj, ServiceTracker ownerTracker) {
        if (dsi == null) return null;
        DSIWLAN oldDsi;
        DSIWLANListener oldListener;
        ServiceRegistration oldReg;
        DSIWLANListener newListener = new GuardListener(dsi);
        long now = nowMs();
        boolean swapWarnChanged;
        synchronized (LOCK) {
            if (ownerTracker != null && tracker != ownerTracker) return null;
            if (activeDsi == dsi) return activeListener;
            oldDsi = activeDsi;
            oldListener = activeListener;
            oldReg = activeListenerReg;
            resetDsiStateLocked();
            activeDsi = dsi;
            activeListener = newListener;
            attachedAtMs = now;
            swapWarnChanged = consumeSsidWarningChangeLocked(now);
        }
        clearDsiNotification(oldDsi, oldListener);
        unregisterListener(oldReg);
        notifySsidWarningIfChanged(swapWarnChanged);

        ServiceRegistration newReg = null;
        if (bc != null) {
            try {
                Hashtable props = new Hashtable();
                props.put("DEVICE_NAME", DSIWLANListener.class.getName());
                props.put("DEVICE_INSTANCE", (instanceObj != null) ? instanceObj : new Integer(0));
                newReg = bc.registerService(DSIListener.class.getName(), newListener, props);
            } catch (Throwable t) {
                Log.w(TAG, "DSIWLAN response listener registerService failed: " + t);
            }
            boolean keepReg;
            synchronized (LOCK) {
                keepReg = (activeDsi == dsi && activeListener == newListener);
                if (keepReg) activeListenerReg = newReg;
            }
            if (!keepReg) {
                unregisterListener(newReg);
                return null;
            }
        }

        try {
            dsi.setNotification(WATCHED_ATTRS, newListener);
        } catch (Throwable t) {
            ServiceRegistration regToDrop = null;
            boolean warnChanged = false;
            synchronized (LOCK) {
                if (activeDsi == dsi && activeListener == newListener) {
                    regToDrop = activeListenerReg;
                    resetDsiStateLocked();
                    warnChanged = consumeSsidWarningChangeLocked(nowMs());
                }
            }
            unregisterListener(regToDrop);
            notifySsidWarningIfChanged(warnChanged);
            Log.w(TAG, "DSIWLAN setNotification failed: " + t);
            return null;
        }

        boolean stillActive;
        synchronized (LOCK) {
            stillActive = (activeDsi == dsi && activeListener == newListener);
        }
        if (!stillActive) {
            clearDsiNotification(dsi, newListener);
            return null;
        }
        Log.i(TAG, "attached to DSIWLAN");
        return newListener;
    }

    private static void detachDsi(DSIWLAN dsi, ServiceTracker ownerTracker) {
        DSIWLAN oldDsi = null;
        DSIWLANListener oldListener = null;
        ServiceRegistration oldReg = null;
        boolean warnChanged = false;
        synchronized (LOCK) {
            if (ownerTracker != null && tracker != ownerTracker) return;
            if (activeDsi == dsi) {
                oldDsi = activeDsi;
                oldListener = activeListener;
                oldReg = activeListenerReg;
                resetDsiStateLocked();
                warnChanged = consumeSsidWarningChangeLocked(nowMs());
            }
        }
        clearDsiNotification(oldDsi, oldListener);
        unregisterListener(oldReg);
        notifySsidWarningIfChanged(warnChanged);
    }

    private static void clearDsiNotification(DSIWLAN dsi, DSIWLANListener listener) {
        if (dsi == null || listener == null) return;
        try {
            dsi.clearNotification(WATCHED_ATTRS, listener);
        } catch (Throwable t) { /* ignore */ }
    }

    private static void unregisterListener(ServiceRegistration reg) {
        if (reg == null) return;
        try {
            reg.unregister();
        } catch (Throwable t) { /* ignore */ }
    }

    private static void resetDsiStateLocked() {
        activeDsi = null;
        activeListener = null;
        activeListenerReg = null;
        attachedAtMs = Long.MIN_VALUE;
        settleSinceMs = Long.MIN_VALUE;
        rfOffSettleSinceMs = Long.MIN_VALUE;
        rfOffObservedAtMs = Long.MIN_VALUE;
        startupStateSeen = false;
        startupState = -1;
        wlanEnabledSeen = false;
        wlanEnabled = true;
        roleSeen = false;
        role = -1;
        rfActiveSeen = false;
        rfActive = -1;
        cachedProfile = null;
        unsafeProfileWarned = false;
        lastLoggedSuppressedHotspotError = -1;
        stateRevision++;
        resetGatesLocked();
        cancelRetryLocked();
    }

    private static void resetGatesLocked() {
        roleGate.reset();
        rfGate.reset();
        profileGate.reset();
        inFlightKind = CMD_NONE;
        inFlightId = 0L;
        inFlightSinceMs = Long.MIN_VALUE;
    }

    private static void cancelRetryLocked() {
        if (pendingRetryTask != null) {
            try { pendingRetryTask.cancel(); } catch (Throwable t) { /* ignore */ }
            pendingRetryTask = null;
        }
        pendingRetryAtMs = Long.MIN_VALUE;
    }

    private static void cancelRetryTimerLocked() {
        cancelRetryLocked();
        if (retryTimer != null) {
            try { retryTimer.cancel(); } catch (Throwable t) { /* ignore */ }
            retryTimer = null;
        }
    }

    private static TimerTask newRetryTask(final DSIWLAN dsi) {
        return new TimerTask() {
            public void run() {
                try {
                    synchronized (LOCK) {
                        if (pendingRetryTask != this) return;
                        pendingRetryTask = null;
                        pendingRetryAtMs = Long.MIN_VALUE;
                        if (activeDsi != dsi) return;
                    }
                    evaluateAndDispatch();
                } catch (Throwable t) {
                    Log.w(TAG, "retry timer failed: " + t);
                }
            }
        };
    }

    private static void scheduleRetryLocked(long now, long delayMs) {
        if (delayMs <= 0L || activeDsi == null) return;
        long targetAt = now + delayMs;
        if (pendingRetryAtMs != Long.MIN_VALUE
                && pendingRetryAtMs >= now && pendingRetryAtMs <= targetAt) {
            return;
        }
        cancelRetryLocked();
        if (disableTimerForTest) {
            pendingRetryAtMs = targetAt;
            return;
        }
        final DSIWLAN dsi = activeDsi;
        try {
            if (retryTimer == null) retryTimer = new Timer(true);
            TimerTask task = newRetryTask(dsi);
            pendingRetryAtMs = targetAt;
            pendingRetryTask = task;
            retryTimer.schedule(task, delayMs);
        } catch (Throwable t) {
            pendingRetryTask = null;
            pendingRetryAtMs = Long.MIN_VALUE;
            try { if (retryTimer != null) retryTimer.cancel(); } catch (Throwable ignored) { /* ignore */ }
            retryTimer = null;
            try {
                retryTimer = new Timer(true);
                TimerTask retryTask = newRetryTask(dsi);
                pendingRetryAtMs = targetAt;
                pendingRetryTask = retryTask;
                retryTimer.schedule(retryTask, delayMs);
            } catch (Throwable t2) {
                pendingRetryTask = null;
                pendingRetryAtMs = Long.MIN_VALUE;
                try { if (retryTimer != null) retryTimer.cancel(); } catch (Throwable ignored) { /* ignore */ }
                retryTimer = null;
                Log.w(TAG, "scheduleRetry failed: " + t2);
            }
        }
    }

    private static boolean isPausedLocked() {
        if (startupStateSeen && startupState != DSIWLAN.STARTUPSTATES_SUS_READY) return true;
        if (wlanEnabledSeen && !wlanEnabled) return true;
        if (rfActiveSeen && isBlockedRfState(rfActive)) return true;
        return false;
    }

    private static boolean isKindNeededLocked(int kind) {
        if (kind == CMD_ROLE) {
            return roleSeen && !isApRole(role);
        }
        if (kind == CMD_RF) {
            return roleSeen && isApRole(role)
                && rfActiveSeen && rfActive == DSIWLAN.RFSTATES_RF_OFF;
        }
        if (kind == CMD_PROFILE) {
            return roleSeen && isApRole(role)
                && rfActiveSeen && rfActive == DSIWLAN.RFSTATES_RF_ON
                && cachedProfile != null && !cachedProfile.sSIDBroadcast
                && isSafeProfileToUpdate(cachedProfile);
        }
        return false;
    }

    private static CmdGate gateForLocked(int kind) {
        if (kind == CMD_ROLE) return roleGate;
        if (kind == CMD_RF) return rfGate;
        if (kind == CMD_PROFILE) return profileGate;
        return null;
    }

    private static String kindName(int kind) {
        if (kind == CMD_ROLE) return "setRole(AP)";
        if (kind == CMD_RF) return "setRFActive(true)";
        if (kind == CMD_PROFILE) return "setProfile(sSIDBroadcast=true)";
        return "none";
    }

    private static void evaluateAndDispatch() {
        if (!CarPlaySettingsUi.isWirelessCarPlayLoaded()
                || !CarPlaySettingsUi.isWirelessCarPlayEnabled()) {
            synchronized (LOCK) { cancelRetryLocked(); }
            return;
        }
        if (!isWirelessInstalled(nowMs(), false)) {
            synchronized (LOCK) { cancelRetryLocked(); }
            return;
        }

        DSIWLAN targetDsi = null;
        DSIWLANListener targetListener = null;
        int cmd = CMD_NONE;
        long myFlightId = 0L;
        int snapRev = 0;
        long prevGateLastSentMs = Long.MIN_VALUE;
        Profile profileToSend = null;
        boolean logUnsafeProfile = false;
        String logExhaustedName = null;
        int logExhaustedFails = 0;
        int logExhaustedAttempts = 0;
        boolean logForceRole = false;
        int logPrevRole = -1;
        boolean logClampSOff = false;
        long logRfOffAgeMs = -1L;
        boolean warnChanged = false;

        synchronized (LOCK) {
            /* Read the decision clock under LOCK after blocking I/O so an older
             * evaluation can never observe a timestamp earlier than a newer hold. */
            long now = nowMs();
            if (pendingRetryAtMs != Long.MIN_VALUE && now >= pendingRetryAtMs) {
                cancelRetryLocked();
            }
            if (activeDsi == null || powerStandby || CarPlaySettingsUi.isPowerStandby()
                    || !CarPlaySettingsUi.isWirelessCarPlayEnabled()) {
                cancelRetryLocked();
                warnChanged = consumeSsidWarningChangeLocked(now);
            } else if (isPausedLocked()) {
                reconcileDeferredTimerLocked(now);
                warnChanged = consumeSsidWarningChangeLocked(now);
            } else if (!wlanEnabledSeen || !startupStateSeen) {
                long graceRem = remainingWindowMs(attachedAtMs, now, INITIAL_SNAPSHOT_GRACE_MS);
                if (graceRem > 0L) {
                    if (roleSeen || rfActiveSeen || cachedProfile != null) {
                        scheduleRetryLocked(now, graceRem);
                    }
                    warnChanged = consumeSsidWarningChangeLocked(now);
                } else {
                    if (attachedAtMs != Long.MIN_VALUE && now >= attachedAtMs) {
                        attachedAtMs = Long.MIN_VALUE;
                    }
                    if (inFlightKind != CMD_NONE) {
                        long flightRem = remainingWindowMs(inFlightSinceMs, now, CMD_THROTTLE_MS);
                        if (flightRem > 0L) {
                            scheduleRetryLocked(now, flightRem);
                            warnChanged = consumeSsidWarningChangeLocked(now);
                        } else {
                            inFlightKind = CMD_NONE;
                            inFlightId = 0L;
                            inFlightSinceMs = Long.MIN_VALUE;
                        }
                    }
                }
            } else if (inFlightKind != CMD_NONE) {
                long flightRem = remainingWindowMs(inFlightSinceMs, now, CMD_THROTTLE_MS);
                if (flightRem > 0L) {
                    scheduleRetryLocked(now, flightRem);
                    warnChanged = consumeSsidWarningChangeLocked(now);
                } else {
                    inFlightKind = CMD_NONE;
                    inFlightId = 0L;
                    inFlightSinceMs = Long.MIN_VALUE;
                }
            }
            if (activeDsi == null || powerStandby || CarPlaySettingsUi.isPowerStandby()
                    || isPausedLocked() || !CarPlaySettingsUi.isWirelessCarPlayEnabled()
                    || ((!wlanEnabledSeen || !startupStateSeen)
                        && remainingWindowMs(attachedAtMs, now, INITIAL_SNAPSHOT_GRACE_MS) > 0L)
                    || inFlightKind != CMD_NONE) {
                /* Wait for precondition/in-flight command; notify UI if warning state changed. */
            } else {
            /* Rebase active holds if clock ever steps backward so a rollback
             * cannot bypass wake/ignition/RF-off holds (independent of CmdGate). */
            long wakeRem;
            if (wakeGraceSinceMs != Long.MIN_VALUE && now < wakeGraceSinceMs) {
                wakeGraceSinceMs = now;
                wakeRem = WAKE_GRACE_MS;
            } else {
                wakeRem = remainingWindowMs(wakeGraceSinceMs, now, WAKE_GRACE_MS);
                if (wakeRem == 0L) wakeGraceSinceMs = Long.MIN_VALUE;
            }
            long clampRem;
            if (clampSOffSettleSinceMs != Long.MIN_VALUE && now < clampSOffSettleSinceMs) {
                clampSOffSettleSinceMs = now;
                clampRem = CLAMP_S_OFF_SETTLE_MS;
            } else {
                clampRem = remainingWindowMs(clampSOffSettleSinceMs, now, CLAMP_S_OFF_SETTLE_MS);
                if (clampRem == 0L) clampSOffSettleSinceMs = Long.MIN_VALUE;
            }
            long settleRem;
            if (settleSinceMs != Long.MIN_VALUE && now < settleSinceMs) {
                settleSinceMs = now;
                settleRem = SETTLE_DELAY_MS;
            } else {
                settleRem = remainingWindowMs(settleSinceMs, now, SETTLE_DELAY_MS);
                if (settleRem == 0L) settleSinceMs = Long.MIN_VALUE;
            }
            long rfOffRem;
            if (rfOffSettleSinceMs != Long.MIN_VALUE && now < rfOffSettleSinceMs) {
                rfOffSettleSinceMs = now;
                rfOffRem = RF_OFF_SETTLE_DELAY_MS;
            } else {
                rfOffRem = remainingWindowMs(rfOffSettleSinceMs, now, RF_OFF_SETTLE_DELAY_MS);
                if (rfOffRem == 0L) rfOffSettleSinceMs = Long.MIN_VALUE;
            }
            long powerHoldRem = (wakeRem > clampRem) ? wakeRem : clampRem;
            long holdRem = powerHoldRem;
            if (settleRem > holdRem) holdRem = settleRem;
            boolean needRole = isKindNeededLocked(CMD_ROLE);
            boolean needRf = isKindNeededLocked(CMD_RF);
            boolean needProfile = isKindNeededLocked(CMD_PROFILE);
            if (!needRole && needRf && rfOffRem > holdRem) {
                holdRem = rfOffRem;
            }
            if (holdRem > 0L) {
                long nextDelay = Long.MAX_VALUE;
                if (needRole || needRf || needProfile) {
                    nextDelay = holdRem;
                }
                if (powerHoldRem > 0L && hasHiddenProfileBlockedByHoldLocked()
                        && powerHoldRem < nextDelay) {
                    /* Wake at the earlier power-hold expiry so the hidden-SSID warning
                     * refreshes on time without shortening any longer RF/settle hold. */
                    nextDelay = powerHoldRem;
                }
                if (nextDelay != Long.MAX_VALUE) {
                    scheduleRetryLocked(now, nextDelay);
                } else {
                    cancelRetryLocked();
                }
            } else {
            boolean keptRetry = false;
            if (roleSeen && !isApRole(role)) {
                if (roleGate.isExhausted()) {
                    if (!roleGate.exhaustedLogged) {
                        roleGate.exhaustedLogged = true;
                        logExhaustedName = kindName(CMD_ROLE);
                        logExhaustedFails = roleGate.failures;
                        logExhaustedAttempts = roleGate.attempts;
                    }
                } else {
                    long rem = roleGate.remainingThrottleMs(now);
                    if (rem > 0L) {
                        scheduleRetryLocked(now, rem);
                        keptRetry = true;
                    } else {
                        prevGateLastSentMs = roleGate.lastSentMs;
                        roleGate.recordSent(now);
                        myFlightId = ++nextInFlightId;
                        inFlightKind = CMD_ROLE;
                        inFlightId = myFlightId;
                        inFlightSinceMs = now;
                        targetDsi = activeDsi;
                        targetListener = activeListener;
                        cmd = CMD_ROLE;
                        snapRev = stateRevision;
                        logClampSOff = (clampSState == 0);
                        logForceRole = true;
                        logPrevRole = role;
                        scheduleRetryLocked(now, CMD_THROTTLE_MS);
                        keptRetry = true;
                    }
                }
            } else if (roleSeen && isApRole(role)
                    && rfActiveSeen && rfActive == DSIWLAN.RFSTATES_RF_OFF) {
                if (rfGate.isExhausted()) {
                    if (!rfGate.exhaustedLogged) {
                        rfGate.exhaustedLogged = true;
                        logExhaustedName = kindName(CMD_RF);
                        logExhaustedFails = rfGate.failures;
                        logExhaustedAttempts = rfGate.attempts;
                    }
                } else {
                    long rem = rfGate.remainingThrottleMs(now);
                    if (rem > 0L) {
                        scheduleRetryLocked(now, rem);
                        keptRetry = true;
                    } else {
                        prevGateLastSentMs = rfGate.lastSentMs;
                        rfGate.recordSent(now);
                        myFlightId = ++nextInFlightId;
                        inFlightKind = CMD_RF;
                        inFlightId = myFlightId;
                        inFlightSinceMs = now;
                        targetDsi = activeDsi;
                        targetListener = activeListener;
                        cmd = CMD_RF;
                        snapRev = stateRevision;
                        logClampSOff = (clampSState == 0);
                        if (rfOffObservedAtMs != Long.MIN_VALUE && now >= rfOffObservedAtMs) {
                            logRfOffAgeMs = now - rfOffObservedAtMs;
                        }
                        scheduleRetryLocked(now, CMD_THROTTLE_MS);
                        keptRetry = true;
                    }
                }
            } else if (roleSeen && isApRole(role)
                    && rfActiveSeen && rfActive == DSIWLAN.RFSTATES_RF_ON
                    && cachedProfile != null && !cachedProfile.sSIDBroadcast) {
                if (!isSafeProfileToUpdate(cachedProfile)) {
                    if (!unsafeProfileWarned) {
                        unsafeProfileWarned = true;
                        logUnsafeProfile = true;
                    }
                } else if (profileGate.isExhausted()) {
                    if (!profileGate.exhaustedLogged) {
                        profileGate.exhaustedLogged = true;
                        logExhaustedName = kindName(CMD_PROFILE);
                        logExhaustedFails = profileGate.failures;
                        logExhaustedAttempts = profileGate.attempts;
                    }
                } else {
                    long rem = profileGate.remainingThrottleMs(now);
                    if (rem > 0L) {
                        scheduleRetryLocked(now, rem);
                        keptRetry = true;
                    } else {
                        profileToSend = cloneProfile(cachedProfile, true);
                        prevGateLastSentMs = profileGate.lastSentMs;
                        profileGate.recordSent(now);
                        myFlightId = ++nextInFlightId;
                        inFlightKind = CMD_PROFILE;
                        inFlightId = myFlightId;
                        inFlightSinceMs = now;
                        targetDsi = activeDsi;
                        targetListener = activeListener;
                        cmd = CMD_PROFILE;
                        snapRev = stateRevision;
                        logClampSOff = (clampSState == 0);
                        scheduleRetryLocked(now, CMD_THROTTLE_MS);
                        keptRetry = true;
                    }
                }
            }
            if (!keptRetry) {
                cancelRetryLocked();
            }
            }
            warnChanged = consumeSsidWarningChangeLocked(now);
            }
        }

        notifySsidWarningIfChanged(warnChanged);

        if (logUnsafeProfile) {
            Log.w(TAG, "skipping setProfile(sSIDBroadcast=true): profile SSID, cryptoModel, or active key invalid");
        }
        if (logExhaustedName != null) {
            Log.w(TAG, "giving up on " + logExhaustedName + " after failures="
                + logExhaustedFails + " attempts=" + logExhaustedAttempts);
        }
        if (targetDsi == null || cmd == CMD_NONE) return;

        /* Revalidate immediately before external DSI IPC (zero blocking Log/BT locks
         * between this check and targetDsi.set*). Only roll back our exact reservation
         * identity so a stale evaluator cannot clobber a newer replacement command. */
        boolean stillValid;
        boolean rollbackWarnChanged = false;
        boolean rollbackReeval = false;
        synchronized (LOCK) {
            long revalNow = nowMs();
            boolean standbyNow = powerStandby || CarPlaySettingsUi.isPowerStandby();
            stillValid = (activeDsi == targetDsi && activeListener == targetListener
                && inFlightKind == cmd && inFlightId == myFlightId
                && stateRevision == snapRev
                && !standbyNow && !isPausedLocked()
                && CarPlaySettingsUi.isWirelessCarPlayEnabled());
            if (!stillValid && activeDsi == targetDsi && activeListener == targetListener
                    && inFlightKind == cmd && inFlightId == myFlightId) {
                CmdGate g = gateForLocked(cmd);
                if (g != null) g.rollbackSent(prevGateLastSentMs);
                inFlightKind = CMD_NONE;
                inFlightId = 0L;
                inFlightSinceMs = Long.MIN_VALUE;
                if (standbyNow || isPausedLocked() || !CarPlaySettingsUi.isWirelessCarPlayEnabled()) {
                    reconcileDeferredTimerLocked(revalNow);
                } else if (anyOtherKindNeededLocked(CMD_NONE)) {
                    rollbackReeval = true;
                }
                rollbackWarnChanged = consumeSsidWarningChangeLocked(revalNow);
            }
        }
        notifySsidWarningIfChanged(rollbackWarnChanged);
        if (!stillValid) {
            if (rollbackReeval) evaluateAndDispatch();
            return;
        }

        try {
            if (cmd == CMD_ROLE) {
                targetDsi.setRole(DSIWLAN.ROLES_ROLE_AP);
                if (logForceRole) {
                    Log.i(TAG, "enforcing WLAN role=AP (was " + logPrevRole + " clampSOff=" + logClampSOff + ")");
                }
            } else if (cmd == CMD_RF) {
                targetDsi.setRFActive(true);
                Log.i(TAG, "enforcing WLAN RF=ON (clampSOff=" + logClampSOff + " rfOffAgeMs=" + logRfOffAgeMs + ")");
            } else if (cmd == CMD_PROFILE && profileToSend != null) {
                targetDsi.setProfile(profileToSend);
                Log.i(TAG, "enforcing WLAN sSIDBroadcast=true (clampSOff=" + logClampSOff + ")");
            }
        } catch (Throwable t) {
            Log.w(TAG, kindName(cmd) + " threw: " + t);
            String exhaustName = null;
            int exhaustFails = 0;
            int exhaustAttempts = 0;
            boolean catchWarnChanged = false;
            synchronized (LOCK) {
                if (activeDsi == targetDsi && activeListener == targetListener
                        && inFlightKind == cmd && inFlightId == myFlightId) {
                    long catchNow = nowMs();
                    CmdGate g = gateForLocked(cmd);
                    if (g != null) g.onFailureResponse();
                    inFlightKind = CMD_NONE;
                    inFlightId = 0L;
                    inFlightSinceMs = Long.MIN_VALUE;
                    boolean awake = !powerStandby && !CarPlaySettingsUi.isPowerStandby() && !isPausedLocked();
                    if (g != null && !g.isExhausted() && awake && isKindNeededLocked(cmd)) {
                        scheduleRetryLocked(catchNow, CMD_THROTTLE_MS);
                    } else if (awake && anyOtherKindNeededLocked(cmd)) {
                        scheduleRetryLocked(catchNow, SETTLE_DELAY_MS);
                    } else {
                        reconcileDeferredTimerLocked(catchNow);
                    }
                    if (g != null && g.isExhausted() && !g.exhaustedLogged) {
                        g.exhaustedLogged = true;
                        exhaustName = kindName(cmd);
                        exhaustFails = g.failures;
                        exhaustAttempts = g.attempts;
                    }
                    catchWarnChanged = consumeSsidWarningChangeLocked(catchNow);
                }
            }
            notifySsidWarningIfChanged(catchWarnChanged);
            if (exhaustName != null) {
                Log.w(TAG, "giving up on " + exhaustName + " after failures="
                    + exhaustFails + " attempts=" + exhaustAttempts);
            }
        }
    }

    private static void handleCommandResponse(DSIWLAN dsi, DSIWLANListener listener,
                                              int kind, int resultCode, boolean isAsyncEx) {
        boolean ok = (!isAsyncEx && resultCode == DSIWLAN.RESULT_RESULT_OK);
        boolean matched = false;
        String exhaustName = null;
        int exhaustFails = 0;
        int exhaustAttempts = 0;
        boolean warnChanged = false;
        boolean reevalOther = false;
        synchronized (LOCK) {
            if (activeDsi != dsi || activeListener != listener) return;
            /* Ignore responses broadcast for stock AbstractWlanApplication commands. */
            if (inFlightKind != kind) return;
            long now = nowMs();
            matched = true;
            inFlightKind = CMD_NONE;
            inFlightId = 0L;
            inFlightSinceMs = Long.MIN_VALUE;
            CmdGate g = gateForLocked(kind);
            if (g != null) {
                if (ok) {
                    g.onSuccessResponse();
                } else {
                    g.onFailureResponse();
                }
                boolean awake = !powerStandby && !CarPlaySettingsUi.isPowerStandby() && !isPausedLocked();
                if (!g.isExhausted() && awake && isKindNeededLocked(kind)) {
                    long retryDelay = g.remainingThrottleMs(now);
                    if (retryDelay <= 0L) retryDelay = CMD_THROTTLE_MS;
                    scheduleRetryLocked(now, retryDelay);
                } else if (awake && anyOtherKindNeededLocked(kind)) {
                    /* Another recovery step (e.g. RF_OFF arriving while setProfile was in flight)
                     * became eligible before this response returned; re-evaluate instead of
                     * cancelling the sole timer and stranding recovery. */
                    reevalOther = true;
                } else {
                    reconcileDeferredTimerLocked(now);
                }
                if (g.isExhausted() && !g.exhaustedLogged) {
                    g.exhaustedLogged = true;
                    exhaustName = kindName(kind);
                    exhaustFails = g.failures;
                    exhaustAttempts = g.attempts;
                }
            }
            warnChanged = consumeSsidWarningChangeLocked(now);
        }
        notifySsidWarningIfChanged(warnChanged);
        if (matched && !ok) {
            Log.w(TAG, kindName(kind) + (isAsyncEx ? " asyncException code=" : " response code=") + resultCode);
        }
        if (exhaustName != null) {
            Log.w(TAG, "giving up on " + exhaustName + " after failures="
                + exhaustFails + " attempts=" + exhaustAttempts);
        }
        if (reevalOther) {
            evaluateAndDispatch();
        }
    }

    private static final class GuardListener implements DSIWLANListener {
        private final DSIWLAN dsi;

        GuardListener(DSIWLAN dsi) {
            this.dsi = dsi;
        }

        public void updateStartupState(int state, int validFlag) {
            try {
                if (validFlag != VALID_FLAG) return;
                boolean warnChanged;
                boolean shouldEval = true;
                synchronized (LOCK) {
                    if (activeDsi != dsi || activeListener != this) return;
                    boolean becameReady = startupStateSeen
                        && startupState != DSIWLAN.STARTUPSTATES_SUS_READY
                        && state == DSIWLAN.STARTUPSTATES_SUS_READY;
                    startupStateSeen = true;
                    startupState = state;
                    stateRevision++;
                    if (becameReady) {
                        resetGatesLocked();
                    }
                    if (state != DSIWLAN.STARTUPSTATES_SUS_READY) {
                        reconcileDeferredTimerLocked(nowMs());
                        shouldEval = false;
                    }
                    warnChanged = consumeSsidWarningChangeLocked(nowMs());
                }
                notifySsidWarningIfChanged(warnChanged);
                if (shouldEval) evaluateAndDispatch();
            } catch (Throwable t) { /* never into DSI thread */ }
        }

        public void updateWlanEnabled(boolean enabled, int validFlag) {
            try {
                if (validFlag != VALID_FLAG) return;
                boolean warnChanged;
                boolean shouldEval = true;
                synchronized (LOCK) {
                    if (activeDsi != dsi || activeListener != this) return;
                    long now = nowMs();
                    boolean becameEnabled = wlanEnabledSeen && !wlanEnabled && enabled;
                    wlanEnabledSeen = true;
                    wlanEnabled = enabled;
                    stateRevision++;
                    if (becameEnabled) {
                        resetGatesLocked();
                    }
                    if (!enabled) {
                        reconcileDeferredTimerLocked(now);
                        shouldEval = false;
                    }
                    warnChanged = consumeSsidWarningChangeLocked(now);
                }
                notifySsidWarningIfChanged(warnChanged);
                if (shouldEval) evaluateAndDispatch();
            } catch (Throwable t) { /* never into DSI thread */ }
        }

        public void updateRole(int newRole, int validFlag) {
            try {
                if (validFlag != VALID_FLAG) return;
                boolean warnChanged;
                synchronized (LOCK) {
                    if (activeDsi != dsi || activeListener != this) return;
                    long now = nowMs();
                    boolean changed = (!roleSeen || role != newRole);
                    roleSeen = true;
                    role = newRole;
                    stateRevision++;
                    if (isApRole(newRole)) {
                        roleGate.onSatisfied();
                        if (inFlightKind == CMD_ROLE) {
                            inFlightKind = CMD_NONE;
                            inFlightId = 0L;
                            inFlightSinceMs = Long.MIN_VALUE;
                        }
                    } else if (changed) {
                        settleSinceMs = now;
                    }
                    warnChanged = consumeSsidWarningChangeLocked(now);
                }
                notifySsidWarningIfChanged(warnChanged);
                evaluateAndDispatch();
            } catch (Throwable t) { /* never into DSI thread */ }
        }

        public void updateRFActive(int state, int validFlag) {
            try {
                if (validFlag != VALID_FLAG) return;
                boolean warnChanged;
                boolean shouldEval = true;
                synchronized (LOCK) {
                    if (activeDsi != dsi || activeListener != this) return;
                    long now = nowMs();
                    boolean changed = (!rfActiveSeen || rfActive != state);
                    boolean wasBlocked = rfActiveSeen && isBlockedRfState(rfActive);
                    boolean nowBlocked = isBlockedRfState(state);
                    rfActiveSeen = true;
                    rfActive = state;
                    stateRevision++;
                    if (wasBlocked && !nowBlocked) {
                        resetGatesLocked();
                    }
                    if (nowBlocked) {
                        rfOffSettleSinceMs = Long.MIN_VALUE;
                        rfOffObservedAtMs = Long.MIN_VALUE;
                        reconcileDeferredTimerLocked(now);
                        shouldEval = false;
                    } else if (state == DSIWLAN.RFSTATES_RF_ON) {
                        rfOffSettleSinceMs = Long.MIN_VALUE;
                        rfOffObservedAtMs = Long.MIN_VALUE;
                        rfGate.onSatisfied();
                        if (inFlightKind == CMD_RF) {
                            inFlightKind = CMD_NONE;
                            inFlightId = 0L;
                            inFlightSinceMs = Long.MIN_VALUE;
                        }
                    } else if (changed && state == DSIWLAN.RFSTATES_RF_OFF) {
                        settleSinceMs = now;
                        rfOffSettleSinceMs = now;
                        rfOffObservedAtMs = now;
                    }
                    warnChanged = consumeSsidWarningChangeLocked(now);
                }
                notifySsidWarningIfChanged(warnChanged);
                if (shouldEval) evaluateAndDispatch();
            } catch (Throwable t) { /* never into DSI thread */ }
        }

        public void updateProfile(Profile profile, int validFlag) {
            try {
                boolean warnChanged;
                boolean shouldEval = true;
                synchronized (LOCK) {
                    if (activeDsi != dsi || activeListener != this) return;
                    long now = nowMs();
                    stateRevision++;
                    if (validFlag != VALID_FLAG || profile == null) {
                        cachedProfile = null;
                        if (inFlightKind == CMD_PROFILE) {
                            reconcileDeferredTimerLocked(now);
                        }
                        shouldEval = (inFlightKind == CMD_NONE
                            && !powerStandby && !CarPlaySettingsUi.isPowerStandby()
                            && !isPausedLocked()
                            && CarPlaySettingsUi.isWirelessCarPlayEnabled()
                            && anyOtherKindNeededLocked(CMD_PROFILE));
                    } else {
                        boolean becameHidden = (cachedProfile == null || cachedProfile.sSIDBroadcast)
                            && !profile.sSIDBroadcast;
                        cachedProfile = cloneProfile(profile, profile.sSIDBroadcast);
                        if (profile.sSIDBroadcast) {
                            profileGate.onSatisfied();
                            unsafeProfileWarned = false;
                            if (inFlightKind == CMD_PROFILE) {
                                inFlightKind = CMD_NONE;
                                inFlightId = 0L;
                                inFlightSinceMs = Long.MIN_VALUE;
                            }
                        } else if (becameHidden) {
                            settleSinceMs = now;
                        }
                    }
                    warnChanged = consumeSsidWarningChangeLocked(now);
                }
                notifySsidWarningIfChanged(warnChanged);
                if (shouldEval) evaluateAndDispatch();
            } catch (Throwable t) { /* never into DSI thread */ }
        }

        public void responseSetRole(int resultCode) {
            try { handleCommandResponse(dsi, this, CMD_ROLE, resultCode, false); }
            catch (Throwable t) { /* ignore */ }
        }

        public void responseSetRFActive(int resultCode) {
            try { handleCommandResponse(dsi, this, CMD_RF, resultCode, false); }
            catch (Throwable t) { /* ignore */ }
        }

        public void responseSetProfile(int resultCode) {
            try { handleCommandResponse(dsi, this, CMD_PROFILE, resultCode, false); }
            catch (Throwable t) { /* ignore */ }
        }

        public void asyncException(int errorCode, String errorMsg, int requestType) {
            try {
                if (requestType == DSIWLAN.RT_SETROLE) {
                    handleCommandResponse(dsi, this, CMD_ROLE, errorCode, true);
                } else if (requestType == DSIWLAN.RT_SETRFACTIVE) {
                    handleCommandResponse(dsi, this, CMD_RF, errorCode, true);
                } else if (requestType == DSIWLAN.RT_SETPROFILE) {
                    handleCommandResponse(dsi, this, CMD_PROFILE, errorCode, true);
                }
            } catch (Throwable t) { /* ignore */ }
        }

        public void updateNodeList(Node[] nodes, int validFlag) {}
        public void updateTrustedNetworks(String[] a, String[] b, int[] c, int validFlag) {}
        public void updateDiscoveredNetwork(DiscoveredNetwork net, int validFlag) {}
        public void updateConnectedNetwork(String a, String b, int c, int validFlag) {}
        public void responseFactoryReset(int resultCode) {}
        public void responseNetworkSearch(int a, int b) {}
        public void responseAbortSearch(int a) {}
        public void responseConnectNetwork(String a, String b, int c) {}
        public void responseDisconnectNetwork(String a, String b, int c) {}
        public void responseDeleteTrustedNetwork(String a, String b, int c) {}
        public void responseActivateWps(int a) {}
        public void updateWPSRunning(int state, int validFlag) {}
        public void updateWPSStoppedAndConnecting(String a, String b, int validFlag) {}
    }
}
