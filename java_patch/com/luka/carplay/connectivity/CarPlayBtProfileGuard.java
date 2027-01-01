/*
 * Per-MAC CarPlay-Only Bluetooth Profile Guard.
 *
 * Tracks stock org.dsi.ifc.bluetooth.DSIBluetooth via a standalone OSGi
 * ServiceTracker (zero stock Bluetooth class shadowing).
 *
 * For phones previously authorized for Wireless CarPlay (last_used= / known=
 * in /mnt/persist/carplay/wireless_policy.conf):
 *   - While CarPlay is NOT active (CarPlayApp.isActive() == false): NEVER
 *     reject or disconnect Bluetooth profiles (A2DP/AVRCP, HFP, PBAP, MAP,
 *     SIMAP, HEADSET). Keeping BT profiles intact preserves the Blue SDK ACL
 *     so iOS reliably completes SDP -> RFCOMM ch 4 -> 0x5703 -> 0x4300 ->
 *     Wireless CarPlay auto-connect, and ensures normal BT audio/calls work
 *     whenever CarPlay is not running.
 *   - As soon as CarPlay activates (CarPlayApp.onActivate() ->
 *     onCarPlayActivated()) and while CarPlayApp.isActive() == true:
 *     immediately disconnects and rejects all stock BT profiles (A2DP/AVRCP,
 *     HFP, PBAP, MAP/MAP2, SIMAP, HEADSET) for the CarPlay phone so stock BT
 *     audio/telephony never collides with CarPlay.
 *   - One step earlier when hands-free (HFP) is up while the wireless session is starting and
 *     its iAP2 RFCOMM link is open (that link holds the ACL): the profiles go right away.
 *     With HFP among them the iPhone takes about 2 s to close them, and when that falls into
 *     the first seconds of music it pauses the music about a second later.
 *   - A profile that has just connected takes 5 to 9 s to go (seen in a car), so the music waits
 *     for the profiles: see areServicesLeaving() and CarPlayAutoPlay.
 *   - Unblocks Bluetooth completely (never blocks) for:
 *       * non-CarPlay phones (passengers, work phones not in known=/last_used=)
 *       * phones in denied=
 *       * phones written to /tmp/carplay_bt_fallback by the daemon
 *       * whenever Wireless CarPlay is turned OFF.
 *
 * Java 1.4 / Foundation 1.1 compatible (no generics, no autoboxing).
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.connectivity;

import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.core.TransportDevicePolicy;
import com.luka.carplay.framework.Log;
import de.audi.atip.base.IFrameworkAccess;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.Timer;
import java.util.TimerTask;
import org.dsi.ifc.bluetooth.DSIBluetooth;
import org.dsi.ifc.bluetooth.DSIBluetoothListener;
import org.dsi.ifc.bluetooth.DiscoveredDevice;
import org.dsi.ifc.bluetooth.MasterRoleRequestStruct;
import org.dsi.ifc.bluetooth.PasskeyStateStruct;
import org.dsi.ifc.bluetooth.ReconnectInfo;
import org.dsi.ifc.bluetooth.RequestIncomingService;
import org.dsi.ifc.bluetooth.ServiceRequestStateStruct;
import org.dsi.ifc.bluetooth.TrustedDevice;
import org.dsi.ifc.powermanagement.ClampSignal;
import org.dsi.ifc.powermanagement.DSIPowerManagement;
import org.dsi.ifc.powermanagement.DSIPowerManagementListener;
import org.osgi.framework.BundleContext;
import org.osgi.framework.ServiceReference;
import org.osgi.util.tracker.ServiceTracker;
import org.osgi.util.tracker.ServiceTrackerCustomizer;

public final class CarPlayBtProfileGuard {
    private static final String TAG = "CarPlayBtGuard";

    public static final String DEFAULT_POLICY_PATH = "/mnt/persist/carplay/wireless_policy.conf";
    /* Production reads wireless_carplay directly from CarPlaySettingsUi in-process;
     * settingsPath stays null unless a host unit test injects a fixture path. */
    public static final String DEFAULT_SETTINGS_PATH = null;
    public static final String DEFAULT_FALLBACK_PATH = "/tmp/carplay_bt_fallback";
    public static final String DEFAULT_RFCOMM_PATH = "/tmp/carplay_rfcomm_active";
    public static final String DEFAULT_READY_PATH = "/tmp/carplay_wireless_ready";
    public static final String DEFAULT_BT_WAKE_PATH = "/tmp/carplay_bt_wake";
    public static final String DEFAULT_BT_PROBE_PATH = "/tmp/carplay_bt_probe";

    public static final long DISCONNECT_THROTTLE_MS = 3000L;
    public static final long DISCONNECT_RETRY_DELAY_MS = 2000L;
    public static final long DISCONNECT_VERIFY_DELAY_MS = 3500L;
    /** The first request often comes while the service is still connecting and does nothing, without
     *  an answer (car log): ask again sooner, once. */
    public static final long DISCONNECT_FIRST_VERIFY_DELAY_MS = 1500L;
    public static final long DISCONNECT_NEXT_BIT_DELAY_MS = 250L;
    public static final int MAX_DISCONNECT_RETRIES = 6;
    public static final int MAX_DISCONNECT_STEPS = 16;
    public static final int MAX_RESTORE_DEFERRALS = 12;
    public static final long BT_WAKE_THROTTLE_MS = 15000L;
    public static final long NEW_PROBE_COOLDOWN_MS = 60000L;
    public static final long FORGOTTEN_UNSEEN_TTL_MS = 15000L;
    public static final long BEACON_CMD_THROTTLE_MS = 10000L;

    private static final int[] WATCHED_ATTRS = new int[]{
        DSIBluetooth.ATTR_ACCESSIBLEMODE,
        DSIBluetooth.ATTR_BTSTATE,
        DSIBluetooth.ATTR_TRUSTEDDEVICES,
        DSIBluetooth.ATTR_INCOMINGSERVICEREQUEST
    };

    private static final int[] ALL_BLOCKED_BITS = new int[]{
        DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SINK,
        DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE,
        DSIBluetooth.SERVICETYPE_ADRDL,
        DSIBluetooth.SERVICETYPE_MAP,
        DSIBluetooth.SERVICETYPE_MAP2,
        DSIBluetooth.SERVICETYPE_TELEPHONY_SIMAP,
        DSIBluetooth.SERVICETYPE_TELEPHONY_HEADSET,
        DSIBluetooth.SERVICETYPE_TELEPHONY_HFP,
        DSIBluetooth.SERVICETYPE_TELEPHONY_HFP_HF
    };

    private static final int ALL_BLOCKED_MASK =
        DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SINK
        | DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE
        | DSIBluetooth.SERVICETYPE_ADRDL
        | DSIBluetooth.SERVICETYPE_MAP
        | DSIBluetooth.SERVICETYPE_MAP2
        | DSIBluetooth.SERVICETYPE_TELEPHONY_SIMAP
        | DSIBluetooth.SERVICETYPE_TELEPHONY_HEADSET
        | DSIBluetooth.SERVICETYPE_TELEPHONY_HFP
        | DSIBluetooth.SERVICETYPE_TELEPHONY_HFP_HF;

    private static final int MAX_BEACON_READY_RETRIES = 20;

    private static final class BeaconState {
        int btState = -1;
        int accessibleMode = -1;
        boolean discoverable = false;
        boolean active = false;
        int lastTarget = -1;
        long lastCmdMs = 0L;
        int readyWaitRetries = 0;

        void reset() {
            btState = -1;
            accessibleMode = -1;
            discoverable = false;
            active = false;
            lastTarget = -1;
            lastCmdMs = 0L;
            readyWaitRetries = 0;
        }

        void onBtOff() {
            active = false;
            lastTarget = -1;
        }

        boolean isThrottled(int target, long nowMs) {
            return lastTarget == target
                && lastCmdMs != 0L
                && nowMs >= lastCmdMs
                && (nowMs - lastCmdMs) < BEACON_CMD_THROTTLE_MS;
        }

        long remainingThrottleMs(long nowMs) {
            long rem = BEACON_CMD_THROTTLE_MS - (nowMs - lastCmdMs);
            return rem > 0L ? rem : 0L;
        }

        void recordCommand(int target, long nowMs) {
            if (target == DSIBluetooth.AM_GENERAL_ACCESSIBLE) {
                active = true;
            }
            lastTarget = target;
            lastCmdMs = nowMs;
        }
    }

    private static final class DisconnectedDeviceState {
        String rawAddr;
        int role;
        int profileMask;

        DisconnectedDeviceState(String rawAddr, int role, int profileMask) {
            this.rawAddr = rawAddr;
            this.role = role;
            this.profileMask = profileMask;
        }
    }

    private static final Object LOCK = new Object();
    private static final Object PROBE_IO_LOCK = new Object();
    private static final int[] POWER_WATCHED_ATTRS = new int[]{
        DSIPowerManagement.ATTR_POWERMANAGEMENTSTATE,
        DSIPowerManagement.ATTR_CLAMPSIGNAL
    };
    private static final long POWER_WAKE_THROTTLE_MS = 2000L;

    public interface WakeEventSink {
        void onWakeEvent(String payload);
    }

    private static long btSignalSeq = 0L;
    private static ServiceTracker tracker;
    private static DSIBluetooth activeDsi;
    private static DSIBluetoothListener activeListener;
    private static TrustedDevice[] cachedDevices;
    private static ServiceTracker powerTracker;
    private static DSIPowerManagement activePowerDsi;
    private static DSIPowerManagementListener activePowerListener;

    private static String policyPath = DEFAULT_POLICY_PATH;
    private static String settingsPath = DEFAULT_SETTINGS_PATH;
    private static String fallbackPath = DEFAULT_FALLBACK_PATH;
    private static String rfcommPath = DEFAULT_RFCOMM_PATH;
    private static String readyPath = DEFAULT_READY_PATH;
    private static String btWakePath = DEFAULT_BT_WAKE_PATH;
    private static String btProbePath = DEFAULT_BT_PROBE_PATH;
    private static long lastBtWakeMs = 0L;
    private static final BeaconState beacon = new BeaconState();

    private static long policyMtime = Long.MIN_VALUE;
    private static long settingsMtime = Long.MIN_VALUE;
    private static long fallbackMtime = Long.MIN_VALUE;
    private static long rfcommMtime = Long.MIN_VALUE;
    private static long readyMtime = Long.MIN_VALUE;
    private static boolean wirelessDaemonReady = false;
    private static boolean requireReadyFile = true;

    private static boolean policyWirelessEnabled = true;
    private static boolean settingsHasWireless = false;
    private static boolean settingsWirelessEnabled = true;

    private static final Set knownMacs = new HashSet();
    private static final Set deniedMacs = new HashSet();
    private static final Set fallbackMacs = new HashSet();
    private static final Map addressToMac = new HashMap();
    private static String lastUsedMac = null;
    private static volatile String rfcommActiveMac = null;

    private static final class PendingServiceOp {
        final String rawAddr;
        final String norm;
        final int bit;
        final int role;
        PendingServiceOp(String rawAddr, String norm, int bit, int role) {
            this.rawAddr = rawAddr;
            this.norm = norm;
            this.bit = bit;
            this.role = role;
        }
    }

    private static final class ForgottenEntry {
        final long createdWallMs;
        long firstObservedMs = -1L;
        boolean seenActive = false;

        ForgottenEntry(long createdWallMs) {
            this.createdWallMs = createdWallMs;
        }

        boolean isUnseenExpired(long nowMs) {
            if (seenActive) return false;
            if (nowMs >= createdWallMs) {
                return (nowMs - createdWallMs) >= FORGOTTEN_UNSEEN_TTL_MS;
            }
            if (firstObservedMs < 0L) {
                firstObservedMs = nowMs;
                return false;
            }
            return (nowMs - firstObservedMs) >= FORGOTTEN_UNSEEN_TTL_MS;
        }
    }

    private static final Map lastDisconnectMs = new HashMap();
    /* Services last logged as connected, per known CarPlay phone (norm -> Integer). */
    private static final Map loggedActiveServices = new HashMap();
    /* Early drop while a wireless session starts: whose, and since when (0 = none). */
    private static final int HFP_MASK = DSIBluetooth.SERVICETYPE_TELEPHONY_HFP
        | DSIBluetooth.SERVICETYPE_TELEPHONY_HFP_HF;
    private static final long EARLY_DROP_WINDOW_MS = 15000L;
    private static final long EARLY_RECHECK_MS = 500L;
    private static final int MAX_EARLY_RECHECKS = 20;
    private static String earlyDropMac = null;
    private static long earlyDropAtMs = 0L;
    private static int earlyRechecks = 0;
    private static volatile boolean startingForTest = false;
    private static final Set activeKnownBtMacs = new HashSet();
    private static final Set activeUnknownBtMacs = new HashSet();
    private static boolean trustedSnapshotSeen = false;
    private static final Set knownTrustedMacs = new HashSet();
    private static final Set pendingNewPairMacs = new HashSet();
    private static final Map forgottenBtMacs = new HashMap();
    private static final Map lastNewProbeMs = new HashMap();
    private static final Map disconnectedDevices = new HashMap();
    private static final int TIMER_KIND_RESTORE = 0;
    private static final int TIMER_KIND_RECHECK = 1;
    private static final int TIMER_KIND_DISCONNECT = 2;

    private static Timer graceTimer;
    private static TimerTask pendingRecheckTask;
    private static TimerTask pendingRestoreTask;
    private static TimerTask pendingDisconnectTask;
    private static long nextRecheckAtMs = 0L;
    private static long nextRestoreAtMs = 0L;
    private static long nextDisconnectAtMs = 0L;
    private static boolean pendingDisconnectIsStep = false;
    private static int disconnectFailureCount = 0;
    private static int disconnectStepCount = 0;
    private static boolean disconnectSerialized = false;
    private static String ackedDisconnectMac = null;
    private static int ackedDisconnectMask = 0;
    private static int restoreDeferralCount = 0;
    private static final long RESTORE_DEBOUNCE_MS = 5000L;
    private static int lastPowerState = -1;
    private static boolean powerStandby = false;
    private static final Object STANDBY_PUBLISH_LOCK = new Object();
    private static int lastClampSState = -1;
    private static int lastBtWakeState = -1;
    private static long lastPowerWakeMs = 0L;
    private static WakeEventSink wakeEventSink = null;
    private static volatile int carPlayActiveOverride = -1; /* -1 = use CarPlayApp.isActive(), 0/1 = test */

    private CarPlayBtProfileGuard() {}

    /** Package/test seam to observe wake events without a bound TCP client. */
    public static void setWakeEventSinkForTest(WakeEventSink sink) {
        synchronized (LOCK) {
            wakeEventSink = sink;
        }
    }

    /** Package/test seam to override CarPlay active state in host unit tests. */
    public static void setCarPlayActiveForTest(int state) {
        carPlayActiveOverride = state;
    }

    /** Package/test seam to bind a mock DSIBluetooth as activeDsi for re-evaluation tests. */
    public static void setActiveDsiForTest(DSIBluetooth dsi) {
        synchronized (LOCK) {
            activeDsi = dsi;
        }
    }

    private static boolean isCarPlaySessionActive() {
        int ov = carPlayActiveOverride;
        if (ov >= 0) return ov != 0;
        return CarPlayApp.isWirelessEstablished();
    }

    private static boolean isWirelessSessionStarting() {
        return carPlayActiveOverride >= 0 ? startingForTest : CarPlayApp.isWirelessActivating();
    }

    /** Test seam: a wireless session that is ACTIVATING (use with setCarPlayActiveForTest(0)). */
    public static void setWirelessStartingForTest(boolean starting) {
        startingForTest = starting;
    }

    /** The CarPlay phone still has Bluetooth audio, hands-free or the like open, and it is going.
     *  Music that starts now is paused by the iPhone when that closes, or plays into it. */
    public static boolean areServicesLeaving() {
        synchronized (LOCK) {
            if (cachedDevices == null || !(isCarPlaySessionActive() || isWirelessSessionStarting())) return false;
            for (int i = 0; i < cachedDevices.length; i++) {
                TrustedDevice d = cachedDevices[i];
                if (d == null || (d.getActiveServiceTypes() & ALL_BLOCKED_MASK) == 0) continue;
                if (isActiveCarPlayPeerLocked(normalizeCanonicalMac(d.getDeviceAddress()))) return true;
            }
            return false;
        }
    }

    private static void resetEarlyDropLocked() {
        earlyDropMac = null;
        earlyDropAtMs = 0L;
        earlyRechecks = 0;
    }

    /** An early drop was made for this phone and the session it was made for is still coming
     *  up.  Bounded, so a start that never finishes gives the phone its profiles back. */
    private static boolean isEarlyDropOpenLocked(String norm, long nowMs) {
        return norm != null && norm.equals(earlyDropMac) && isWirelessSessionStarting()
            && nowMs >= earlyDropAtMs && nowMs - earlyDropAtMs < EARLY_DROP_WINDOW_MS;
    }

    /** May the profiles of this phone go before the session is ACTIVE?  See the file header. */
    private static boolean mayDropEarlyLocked(String norm, int active, long nowMs) {
        if (!isWirelessSessionStarting()) return false;
        if (norm.equals(earlyDropMac)) return isEarlyDropOpenLocked(norm, nowMs);
        if ((active & HFP_MASK) == 0 || CarPlaySettingsUi.isHfpCallActive()
                || !isRfcommActiveLocked(norm)
                || !isActiveCarPlayPeerLocked(norm)) {
            return false;
        }
        earlyDropMac = norm;
        earlyDropAtMs = nowMs;
        Log.w(TAG, "CarPlay is starting with hands-free up, dropping BT services early");
        return true;
    }

    private static boolean isAnyCarPlayActive() {
        int ov = carPlayActiveOverride;
        if (ov >= 0) return ov != 0;
        return CarPlayApp.isActive();
    }

    /** Package/test seam to point state files at temporary paths and reset caches. */
    public static void configurePathsForTest(String policy, String settings, String fallback, String rfcomm) {
        configurePathsForTest(policy, settings, fallback, rfcomm, null);
    }

    /** Package/test seam with optional wireless-ready marker path (when non-null, requires ready file). */
    public static void configurePathsForTest(String policy, String settings, String fallback,
                                             String rfcomm, String ready) {
        synchronized (LOCK) {
            policyPath = policy != null ? policy : DEFAULT_POLICY_PATH;
            settingsPath = settings != null ? settings : DEFAULT_SETTINGS_PATH;
            fallbackPath = fallback != null ? fallback : DEFAULT_FALLBACK_PATH;
            rfcommPath = rfcomm != null ? rfcomm : DEFAULT_RFCOMM_PATH;
            readyPath = ready != null ? ready : DEFAULT_READY_PATH;
            btWakePath = (rfcomm != null) ? (rfcomm + ".wake") : DEFAULT_BT_WAKE_PATH;
            btProbePath = (rfcomm != null) ? (rfcomm + ".probe") : DEFAULT_BT_PROBE_PATH;
            lastBtWakeMs = 0L;
            beacon.reset();
            policyMtime = Long.MIN_VALUE;
            settingsMtime = Long.MIN_VALUE;
            fallbackMtime = Long.MIN_VALUE;
            rfcommMtime = Long.MIN_VALUE;
            readyMtime = Long.MIN_VALUE;
            requireReadyFile = (ready != null);
            wirelessDaemonReady = !requireReadyFile;
            nextRecheckAtMs = 0L;
            nextRestoreAtMs = 0L;
            restoreDeferralCount = 0;
            resetDisconnectRetryStateLocked();
            if (pendingRecheckTask != null) {
                try { pendingRecheckTask.cancel(); } catch (Throwable t) { /* ignore */ }
                pendingRecheckTask = null;
            }
            if (pendingRestoreTask != null) {
                try { pendingRestoreTask.cancel(); } catch (Throwable t) { /* ignore */ }
                pendingRestoreTask = null;
            }
            policyWirelessEnabled = true;
            settingsHasWireless = false;
            settingsWirelessEnabled = true;
            knownMacs.clear();
            deniedMacs.clear();
            fallbackMacs.clear();
            addressToMac.clear();
            lastUsedMac = null;
            rfcommActiveMac = null;
            lastDisconnectMs.clear();
            loggedActiveServices.clear();
            resetEarlyDropLocked();
            startingForTest = false;
            activeKnownBtMacs.clear();
            activeUnknownBtMacs.clear();
            trustedSnapshotSeen = false;
            knownTrustedMacs.clear();
            pendingNewPairMacs.clear();
            forgottenBtMacs.clear();
            lastNewProbeMs.clear();
            disconnectedDevices.clear();
            activeDsi = null;
            cachedDevices = null;
            lastPowerState = -1;
            powerStandby = false;
            lastClampSState = -1;
            lastBtWakeState = -1;
            lastPowerWakeMs = 0L;
            wakeEventSink = null;
            carPlayActiveOverride = -1;
        }
    }

    /** Start tracking org.dsi.ifc.bluetooth.DSIBluetooth and DSIPowerManagement from HMI boot. Idempotent. */
    public static void start(IFrameworkAccess fw) {
        if (fw == null) return;
        try {
            final BundleContext bc = fw.getBundleCxt();
            if (bc == null) return;
            final ServiceTracker newTracker;
            final ServiceTracker newPowerTracker;
            synchronized (LOCK) {
                if (tracker != null || powerTracker != null) return;
                newTracker = new ServiceTracker(bc, DSIBluetooth.class.getName(), new ServiceTrackerCustomizer() {
                    public Object addingService(ServiceReference ref) {
                        Object svc = bc.getService(ref);
                        if (svc instanceof DSIBluetooth) {
                            attachDsi((DSIBluetooth) svc);
                        }
                        return svc;
                    }
                    public void modifiedService(ServiceReference ref, Object svc) {}
                    public void removedService(ServiceReference ref, Object svc) {
                        if (svc instanceof DSIBluetooth) {
                            detachDsi((DSIBluetooth) svc);
                        }
                        try { bc.ungetService(ref); } catch (Throwable t) { /* ignore */ }
                    }
                });
                newPowerTracker = new ServiceTracker(bc, DSIPowerManagement.class.getName(), new ServiceTrackerCustomizer() {
                    public Object addingService(ServiceReference ref) {
                        Object svc = bc.getService(ref);
                        if (svc instanceof DSIPowerManagement) {
                            attachPowerDsi((DSIPowerManagement) svc);
                        }
                        return svc;
                    }
                    public void modifiedService(ServiceReference ref, Object svc) {}
                    public void removedService(ServiceReference ref, Object svc) {
                        if (svc instanceof DSIPowerManagement) {
                            detachPowerDsi((DSIPowerManagement) svc);
                        }
                        try { bc.ungetService(ref); } catch (Throwable t) { /* ignore */ }
                    }
                });
                tracker = newTracker;
                powerTracker = newPowerTracker;
            }
            /* Open ServiceTrackers strictly outside LOCK to avoid ABBA inversion with OSGi locks. */
            newTracker.open();
            try {
                newPowerTracker.open();
            } catch (Throwable pt) {
                Log.w(TAG, "DSIPowerManagement tracker open failed: " + pt);
            }
            boolean stoppedConcurrently;
            boolean powerStoppedConcurrently;
            synchronized (LOCK) {
                stoppedConcurrently = (tracker != newTracker);
                powerStoppedConcurrently = (powerTracker != newPowerTracker);
            }
            if (stoppedConcurrently) {
                try { newTracker.close(); } catch (Throwable x) { /* ignore */ }
            }
            if (powerStoppedConcurrently) {
                try { newPowerTracker.close(); } catch (Throwable x) { /* ignore */ }
            }
            if (stoppedConcurrently && powerStoppedConcurrently) {
                return;
            }
            Log.i(TAG, "DSIBluetooth + DSIPowerManagement profile guard trackers started");
        } catch (Throwable t) {
            Log.w(TAG, "start failed: " + t);
        }
    }

    public static void stop() {
        ServiceTracker t;
        ServiceTracker pt;
        DSIBluetooth oldDsi;
        DSIBluetoothListener oldListener;
        DSIPowerManagement oldPowerDsi;
        DSIPowerManagementListener oldPowerListener;
        synchronized (LOCK) {
            t = tracker;
            tracker = null;
            pt = powerTracker;
            powerTracker = null;
            oldDsi = activeDsi;
            oldListener = activeListener;
            oldPowerDsi = activePowerDsi;
            oldPowerListener = activePowerListener;
            resetDsiStateLocked();
            resetPowerDsiStateLocked();
        }
        clearDsiNotification(oldDsi, oldListener);
        clearPowerDsiNotification(oldPowerDsi, oldPowerListener);
        if (t != null) {
            try { t.close(); } catch (Throwable x) { /* ignore */ }
        }
        if (pt != null) {
            try { pt.close(); } catch (Throwable x) { /* ignore */ }
        }
    }

    /** Called by CarPlaySettingsUi whenever Wireless CarPlay or BT Guard toggles change. */
    public static void onSettingsChanged() {
        DSIBluetooth dsi;
        synchronized (LOCK) {
            settingsMtime = Long.MIN_VALUE;
            policyMtime = Long.MIN_VALUE;
            dsi = activeDsi;
        }
        if (dsi != null) {
            evaluateTrustedDevices(dsi, null, System.currentTimeMillis());
        }
    }

    /** Called by CarPlayApp as soon as a CarPlay session activates so HFP (held only as
     *  the Blue SDK BT ACL anchor during RFCOMM bootstrap) is disconnected immediately. */
    public static void onCarPlayActivated() {
        DSIBluetooth dsi;
        List restoreOps = null;
        boolean stillActive;
        synchronized (LOCK) {
            stillActive = isCarPlaySessionActive();
            dsi = activeDsi;
            if (stillActive) {
                if (pendingRestoreTask != null) {
                    try { pendingRestoreTask.cancel(); } catch (Throwable t) { /* ignore */ }
                    pendingRestoreTask = null;
                    nextRestoreAtMs = 0L;
                }
                restoreDeferralCount = 0;
                policyMtime = Long.MIN_VALUE;
                rfcommMtime = Long.MIN_VALUE;
                lastDisconnectMs.clear();
                resetEarlyDropLocked();
                resetDisconnectRetryStateLocked();
                if (dsi != null && !disconnectedDevices.isEmpty()) {
                    restoreOps = new ArrayList();
                    collectRestoreOpsLocked(false, restoreOps);
                }
            } else if (!disconnectedDevices.isEmpty() && pendingRestoreTask == null) {
                scheduleRestoreLocked();
            }
        }
        executeRestoreOps(dsi, restoreOps);
        long now = System.currentTimeMillis();
        if (stillActive && dsi != null) {
            evaluateTrustedDevices(dsi, null, now);
        } else if (dsi != null) {
            syncBeaconMode(dsi, now);
        }
    }

    /** Called by CarPlayApp after CarPlay deactivates so profiles we disconnected for
     *  the CarPlay session are restored cleanly after a short debounce and any brand-new
     *  phone paired over BT while CarPlay was active gets probed immediately. */
    public static void onCarPlayDeactivated() {
        DSIBluetooth dsi;
        synchronized (LOCK) {
            dsi = activeDsi;
            if (!isWirelessSessionStarting()) resetEarlyDropLocked();
            if (!isCarPlaySessionActive()) {
                resetDisconnectRetryStateLocked();
                restoreDeferralCount = 0;
                scheduleRestoreLocked();
            }
        }
        if (dsi != null) {
            evaluateTrustedDevices(dsi, null, System.currentTimeMillis());
        }
    }

    private static void cancelDisconnectTaskLocked() {
        if (pendingDisconnectTask != null) {
            try { pendingDisconnectTask.cancel(); } catch (Throwable t) { /* ignore */ }
            pendingDisconnectTask = null;
        }
        nextDisconnectAtMs = 0L;
        pendingDisconnectIsStep = false;
    }

    private static void resetDisconnectRetryStateLocked() {
        cancelDisconnectTaskLocked();
        disconnectFailureCount = 0;
        disconnectStepCount = 0;
        disconnectSerialized = false;
        ackedDisconnectMac = null;
        ackedDisconnectMask = 0;
    }

    private static TimerTask newRestoreTask(final DSIBluetooth dsi) {
        return new TimerTask() {
            public void run() {
                try {
                    List restoreOps = null;
                    synchronized (LOCK) {
                        if (pendingRestoreTask != this) return;
                        pendingRestoreTask = null;
                        nextRestoreAtMs = 0L;
                        if (activeDsi != dsi) return;
                        if (!disconnectedDevices.isEmpty()) {
                            restoreOps = new ArrayList();
                            boolean cpActive = isCarPlaySessionActive();
                            boolean deferredAny = collectRestoreOpsLocked(!cpActive, restoreOps);
                            if (deferredAny && !disconnectedDevices.isEmpty()) {
                                /* A peer was deferred while reconnecting (RFCOMM / ACTIVATING);
                                 * re-arm up to MAX_RESTORE_DEFERRALS so aborted reconnects or
                                 * stale RFCOMM markers still recover cleanly without spinning. */
                                restoreDeferralCount++;
                                scheduleRestoreLocked();
                            } else if (disconnectedDevices.isEmpty()) {
                                restoreDeferralCount = 0;
                            }
                        }
                    }
                    executeRestoreOps(dsi, restoreOps);
                } catch (Throwable t) {
                    Log.w(TAG, "restore timer failed: " + t);
                }
            }
        };
    }

    /** Replace a broken/cancelled graceTimer while preserving any armed sibling jobs
     *  (restore, general recheck, disconnect retry) so replacing the shared timer never
     *  silently drops another pending timer. */
    private static boolean replaceGraceTimerLocked(DSIBluetooth dsi,
                                                   int kind,
                                                   boolean disconnectIsStep,
                                                   long delayMs,
                                                   long targetAtMs) {
        long now = System.currentTimeMillis();
        boolean keepRestore = (kind != TIMER_KIND_RESTORE)
            && pendingRestoreTask != null && !disconnectedDevices.isEmpty();
        long savedRestoreAt = nextRestoreAtMs;
        boolean keepRecheck = (kind != TIMER_KIND_RECHECK)
            && pendingRecheckTask != null && nextRecheckAtMs > 0L;
        long savedRecheckAt = nextRecheckAtMs;
        boolean keepDisconnect = (kind != TIMER_KIND_DISCONNECT)
            && pendingDisconnectTask != null && nextDisconnectAtMs > 0L
            && isCarPlaySessionActive();
        long savedDisconnectAt = nextDisconnectAtMs;
        boolean savedDisconnectIsStep = pendingDisconnectIsStep;

        try { if (graceTimer != null) graceTimer.cancel(); } catch (Throwable ignored) { /* ignore */ }
        graceTimer = null;
        pendingRestoreTask = null;
        nextRestoreAtMs = 0L;
        pendingRecheckTask = null;
        nextRecheckAtMs = 0L;
        pendingDisconnectTask = null;
        nextDisconnectAtMs = 0L;
        pendingDisconnectIsStep = false;

        try {
            graceTimer = new Timer(true);
            if (kind == TIMER_KIND_RESTORE) {
                TimerTask retryTask = newRestoreTask(dsi);
                pendingRestoreTask = retryTask;
                nextRestoreAtMs = targetAtMs;
                graceTimer.schedule(retryTask, delayMs);
            } else if (kind == TIMER_KIND_RECHECK) {
                TimerTask retryTask = newRecheckTask(dsi);
                pendingRecheckTask = retryTask;
                nextRecheckAtMs = targetAtMs;
                graceTimer.schedule(retryTask, delayMs);
            } else {
                TimerTask retryTask = newDisconnectTask(dsi, disconnectIsStep);
                pendingDisconnectTask = retryTask;
                nextDisconnectAtMs = targetAtMs;
                pendingDisconnectIsStep = disconnectIsStep;
                graceTimer.schedule(retryTask, delayMs);
            }
        } catch (Throwable t2) {
            try { if (graceTimer != null) graceTimer.cancel(); } catch (Throwable ignored) { /* ignore */ }
            graceTimer = null;
            pendingRestoreTask = null;
            nextRestoreAtMs = 0L;
            pendingRecheckTask = null;
            nextRecheckAtMs = 0L;
            pendingDisconnectTask = null;
            nextDisconnectAtMs = 0L;
            pendingDisconnectIsStep = false;
            Log.w(TAG, "replaceGraceTimer(" + kind + ") failed: " + t2);
            return false;
        }

        if (activeDsi == dsi) {
            if (keepRestore) {
                long d = Math.max(1L, savedRestoreAt - now);
                try {
                    TimerTask t = newRestoreTask(dsi);
                    pendingRestoreTask = t;
                    nextRestoreAtMs = savedRestoreAt > 0L ? savedRestoreAt : (now + d);
                    graceTimer.schedule(t, d);
                } catch (Throwable t3) {
                    pendingRestoreTask = null;
                    nextRestoreAtMs = 0L;
                    Log.w(TAG, "rearm sibling restore task failed: " + t3);
                }
            }
            if (keepRecheck) {
                long d = Math.max(1L, savedRecheckAt - now);
                try {
                    TimerTask t = newRecheckTask(dsi);
                    pendingRecheckTask = t;
                    nextRecheckAtMs = savedRecheckAt;
                    graceTimer.schedule(t, d);
                } catch (Throwable t3) {
                    pendingRecheckTask = null;
                    nextRecheckAtMs = 0L;
                    Log.w(TAG, "rearm sibling recheck task failed: " + t3);
                }
            }
            if (keepDisconnect) {
                long d = Math.max(1L, savedDisconnectAt - now);
                try {
                    TimerTask t = newDisconnectTask(dsi, savedDisconnectIsStep);
                    pendingDisconnectTask = t;
                    nextDisconnectAtMs = savedDisconnectAt;
                    pendingDisconnectIsStep = savedDisconnectIsStep;
                    graceTimer.schedule(t, d);
                } catch (Throwable t3) {
                    pendingDisconnectTask = null;
                    nextDisconnectAtMs = 0L;
                    pendingDisconnectIsStep = false;
                    Log.w(TAG, "rearm sibling disconnect task failed: " + t3);
                }
            }
        }
        return true;
    }

    private static void scheduleRestoreLocked() {
        if (disconnectedDevices.isEmpty() || activeDsi == null) return;
        final DSIBluetooth dsi = activeDsi;
        if (pendingRestoreTask != null) {
            try { pendingRestoreTask.cancel(); } catch (Throwable t) { /* ignore */ }
            pendingRestoreTask = null;
            nextRestoreAtMs = 0L;
        }
        long targetAtMs = System.currentTimeMillis() + RESTORE_DEBOUNCE_MS;
        try {
            if (graceTimer == null) graceTimer = new Timer(true);
            TimerTask task = newRestoreTask(dsi);
            pendingRestoreTask = task;
            nextRestoreAtMs = targetAtMs;
            graceTimer.schedule(task, RESTORE_DEBOUNCE_MS);
        } catch (Throwable t) {
            replaceGraceTimerLocked(dsi, TIMER_KIND_RESTORE, false, RESTORE_DEBOUNCE_MS, targetAtMs);
        }
    }

    /** Test seam for synchronous profile restoration check. */
    public static void restoreDisconnectedProfilesForTest(DSIBluetooth dsi) {
        if (dsi == null) return;
        List restoreOps = new ArrayList();
        synchronized (LOCK) {
            collectRestoreOpsLocked(!isCarPlaySessionActive(), restoreOps);
        }
        executeRestoreOps(dsi, restoreOps);
    }

    private static boolean isTrustedDevicePresentLocked(String norm) {
        if (cachedDevices == null) return true;
        for (int i = 0; i < cachedDevices.length; i++) {
            TrustedDevice d = cachedDevices[i];
            if (d == null) continue;
            if (norm.equals(normalizeCanonicalMac(d.getDeviceAddress()))) {
                return true;
            }
        }
        return false;
    }

    private static boolean collectRestoreOpsLocked(boolean restoreAll, List out) {
        if (disconnectedDevices.isEmpty()) return false;
        refreshLocked();
        boolean deferredAny = false;
        Iterator it = disconnectedDevices.entrySet().iterator();
        while (it.hasNext()) {
            Map.Entry e = (Map.Entry) it.next();
            String norm = (String) e.getKey();
            DisconnectedDeviceState saved = (DisconnectedDeviceState) e.getValue();
            if (!restoreAll && norm != null && isActiveCarPlayPeerLocked(norm)) {
                continue;
            }
            if (isEarlyDropOpenLocked(norm, System.currentTimeMillis())) {
                deferredAny = true;
                continue;
            }
            if (norm == null || saved == null || saved.rawAddr == null
                    || deniedMacs.contains(norm) || !isTrustedDevicePresentLocked(norm)) {
                it.remove();
                continue;
            }
            /* Defer restore only for a peer that is still CarPlay-managed (wireless ON, not
             * in bt_fallback, not denied) and actively reconnecting via RFCOMM / ACTIVATING.
             * Cap deferrals so a stale RFCOMM marker can never spin or block BT indefinitely. */
            if (isBlockedDeviceLocked(norm) && isPeerReconnectingLocked(norm)
                    && restoreDeferralCount < MAX_RESTORE_DEFERRALS) {
                deferredAny = true;
                continue;
            }
            it.remove();
            int mask = saved.profileMask;
            int savedRole = saved.role;
            for (int b = 0; b < ALL_BLOCKED_BITS.length; b++) {
                int bit = ALL_BLOCKED_BITS[b];
                if ((mask & bit) != 0) {
                    /* Match stock BaseBluetoothConnection.getDeviceRoleForService:
                     * A2DP (SERVICETYPE_A2DP_AVRCP_SOURCE=65536, and SINK=32768) connects with
                     * DEVICEROLE_NONE (0); other services use their device role (default PRIO). */
                    int svcRole = (bit == DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE
                                   || bit == DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SINK)
                        ? DSIBluetooth.DEVICEROLE_NONE
                        : (savedRole != DSIBluetooth.DEVICEROLE_NONE ? savedRole : DSIBluetooth.DEVICEROLE_PRIO);
                    out.add(new PendingServiceOp(saved.rawAddr, norm, bit, svcRole));
                }
            }
        }
        return deferredAny;
    }

    private static void executeRestoreOps(DSIBluetooth dsi, List ops) {
        if (dsi == null || ops == null || ops.isEmpty()) return;
        for (int i = 0; i < ops.size(); i++) {
            PendingServiceOp op = (PendingServiceOp) ops.get(i);
            try {
                dsi.requestConnectService(op.rawAddr, op.bit, op.role);
                Log.w(TAG, "restored BT service type=" + op.bit + " for former CarPlay peer " + op.norm);
            } catch (Throwable t) {
                Log.w(TAG, "requestConnectService failed: " + t);
            }
        }
    }

    private static void clearPowerDsiNotification(DSIPowerManagement dsi, DSIPowerManagementListener listener) {
        if (dsi != null && listener != null) {
            try { dsi.clearNotification(POWER_WATCHED_ATTRS, listener); } catch (Throwable t) { /* ignore */ }
        }
    }

    private static void attachPowerDsi(DSIPowerManagement dsi) {
        DSIPowerManagement oldDsi;
        DSIPowerManagementListener oldListener;
        DSIPowerManagementListener newListener = new PowerListener();
        synchronized (LOCK) {
            if (activePowerDsi == dsi) return;
            oldDsi = activePowerDsi;
            oldListener = activePowerListener;
            resetPowerDsiStateLocked();
            activePowerDsi = dsi;
            activePowerListener = newListener;
        }
        clearPowerDsiNotification(oldDsi, oldListener);
        try {
            dsi.setNotification(POWER_WATCHED_ATTRS, newListener);
            Log.i(TAG, "attached to DSIPowerManagement");
        } catch (Throwable t) {
            Log.w(TAG, "DSIPowerManagement setNotification failed: " + t);
        }
    }

    private static void detachPowerDsi(DSIPowerManagement dsi) {
        DSIPowerManagement oldDsi = null;
        DSIPowerManagementListener oldListener = null;
        synchronized (LOCK) {
            if (activePowerDsi == dsi) {
                oldDsi = activePowerDsi;
                oldListener = activePowerListener;
                resetPowerDsiStateLocked();
            }
        }
        clearPowerDsiNotification(oldDsi, oldListener);
    }

    private static void resetPowerDsiStateLocked() {
        activePowerDsi = null;
        activePowerListener = null;
        lastPowerState = -1;
        lastClampSState = -1;
    }

    private static void clearDsiNotification(DSIBluetooth dsi, DSIBluetoothListener listener) {
        if (dsi != null && listener != null) {
            try { dsi.clearNotification(WATCHED_ATTRS, listener); } catch (Throwable t) { /* ignore */ }
        }
    }

    private static void attachDsi(final DSIBluetooth dsi) {
        DSIBluetooth oldDsi;
        DSIBluetoothListener oldListener;
        DSIBluetoothListener newListener = new GuardListener(dsi);
        synchronized (LOCK) {
            if (activeDsi == dsi) return;
            oldDsi = activeDsi;
            oldListener = activeListener;
            resetDsiStateLocked();
            activeDsi = dsi;
            activeListener = newListener;
        }
        clearDsiNotification(oldDsi, oldListener);
        try {
            dsi.setNotification(WATCHED_ATTRS, newListener);
            Log.i(TAG, "attached to DSIBluetooth");
        } catch (Throwable t) {
            Log.w(TAG, "DSIBluetooth setNotification failed: " + t);
        }
    }

    private static void detachDsi(DSIBluetooth dsi) {
        DSIBluetooth oldDsi = null;
        DSIBluetoothListener oldListener = null;
        synchronized (LOCK) {
            if (activeDsi == dsi) {
                oldDsi = activeDsi;
                oldListener = activeListener;
                resetDsiStateLocked();
            }
        }
        clearDsiNotification(oldDsi, oldListener);
    }

    private static void resetDsiStateLocked() {
        activeDsi = null;
        activeListener = null;
        cachedDevices = null;
        beacon.reset();
        lastBtWakeState = -1;
        activeKnownBtMacs.clear();
        activeUnknownBtMacs.clear();
        trustedSnapshotSeen = false;
        knownTrustedMacs.clear();
        pendingNewPairMacs.clear();
        forgottenBtMacs.clear();
        lastNewProbeMs.clear();
        nextRecheckAtMs = 0L;
        nextRestoreAtMs = 0L;
        restoreDeferralCount = 0;
        resetDisconnectRetryStateLocked();
        if (pendingRecheckTask != null) {
            try { pendingRecheckTask.cancel(); } catch (Throwable t) { /* ignore */ }
            pendingRecheckTask = null;
        }
        if (pendingRestoreTask != null) {
            try { pendingRestoreTask.cancel(); } catch (Throwable t) { /* ignore */ }
            pendingRestoreTask = null;
        }
        disconnectedDevices.clear();
        if (graceTimer != null) {
            try { graceTimer.cancel(); } catch (Throwable t) { /* ignore */ }
            graceTimer = null;
        }
    }

    /** Convert SI/btstack SDK-order key ("bt:06:05:04:03:02:01") to canonical
     *  uppercase BT MAC ("01:02:03:04:05:06"), matching DSIBluetooth. */
    public static String normalizeSdkPeerKey(String sdkKey) {
        if (sdkKey == null) return null;
        String s = sdkKey.trim();
        if (!s.startsWith("bt:") || s.length() != 20) return null;
        String hex = s.substring(3);
        if (!isValidMacSyntax(hex)) return null;
        StringBuffer rev = new StringBuffer(17);
        for (int i = 5; i >= 0; i--) {
            int off = i * 3;
            rev.append(Character.toUpperCase(hex.charAt(off)));
            rev.append(Character.toUpperCase(hex.charAt(off + 1)));
            if (i > 0) rev.append(':');
        }
        String out = rev.toString();
        if ("00:00:00:00:00:00".equals(out) || "FF:FF:FF:FF:FF:FF".equals(out)) return null;
        return out;
    }

    /** Normalize a conventional Bluetooth MAC string ("aa:bb:cc:dd:ee:ff" or "aa-bb-..." -> "AA:BB:CC:DD:EE:FF"). */
    public static String normalizeCanonicalMac(String mac) {
        if (mac == null) return null;
        String s = mac.trim();
        if (!isValidMacSyntax(s)) return null;
        String out = s.toUpperCase().replace('-', ':');
        if ("00:00:00:00:00:00".equals(out) || "FF:FF:FF:FF:FF:FF".equals(out)) return null;
        return out;
    }

    /** Suppress new-peer BT probing while a phone deleted in MMI stays connected over BT.
     *  If the phone was already disconnected over BT when deleted, the unseen entry expires
     *  after FORGOTTEN_UNSEEN_TTL_MS so a later fresh MMI re-pairing still triggers CarPlay. */
    public static void suppressNewProbeForMac(String btKeyOrMac) {
        if (btKeyOrMac == null) return;
        String norm = normalizeSdkPeerKey(btKeyOrMac);
        if (norm == null) norm = normalizeCanonicalMac(btKeyOrMac);
        if (norm == null) return;
        synchronized (LOCK) {
            forgottenBtMacs.put(norm, new ForgottenEntry(System.currentTimeMillis()));
            knownMacs.remove(norm);
            activeKnownBtMacs.remove(norm);
            activeUnknownBtMacs.remove(norm);
            pendingNewPairMacs.remove(norm);
            lastNewProbeMs.remove(norm);
            if (norm.equals(lastUsedMac)) {
                lastUsedMac = null;
            }
            if (norm.equals(rfcommActiveMac)) {
                rfcommActiveMac = null;
            }
        }
    }

    /** Resolve a 32-char SI uniqueID digest (or bt: key) to canonical SI SDK key via cached BT devices. */
    public static String findSdkKeyForAddress(String addrOrDigest) {
        if (addrOrDigest == null) return null;
        String trimmed = addrOrDigest.trim();
        if (trimmed.length() == 20 && trimmed.substring(0, 3).equalsIgnoreCase("bt:")) {
            return "bt:" + trimmed.substring(3).toUpperCase();
        }
        String lower = trimmed.toLowerCase();
        synchronized (LOCK) {
            if (cachedDevices != null) {
                for (int i = 0; i < cachedDevices.length; i++) {
                    TrustedDevice d = cachedDevices[i];
                    if (d == null) continue;
                    String norm = normalizeCanonicalMac(d.getDeviceAddress());
                    if (norm == null) continue;
                    String reversed = normalizeSdkPeerKey("bt:" + norm);
                    if (reversed != null) {
                        String sdkKey = "bt:" + reversed;
                        if (lower.equals(TransportDevicePolicy.siWirelessUniqueId(sdkKey))) {
                            return sdkKey;
                        }
                    }
                    String fwdKey = "bt:" + norm;
                    if (lower.equals(TransportDevicePolicy.siWirelessUniqueId(fwdKey))) {
                        return fwdKey;
                    }
                }
            }
        }
        return null;
    }

    private static boolean isValidMacSyntax(String s) {
        if (s == null || s.length() != 17) return false;
        char sep = s.charAt(2);
        if (sep != ':' && sep != '-') return false;
        for (int i = 0; i < 17; i++) {
            char c = s.charAt(i);
            if ((i % 3) == 2) {
                if (c != sep) return false;
            } else {
                boolean hex = (c >= '0' && c <= '9')
                    || (c >= 'a' && c <= 'f')
                    || (c >= 'A' && c <= 'F');
                if (!hex) return false;
            }
        }
        return true;
    }

    private static String readSmallFile(String path) {
        FileInputStream in = null;
        try {
            in = new FileInputStream(path);
            byte[] buf = new byte[8192];
            int total = 0;
            int n;
            while (total < buf.length && (n = in.read(buf, total, buf.length - total)) > 0) {
                total += n;
            }
            return new String(buf, 0, total, "ISO-8859-1");
        } catch (Throwable t) {
            return null;
        } finally {
            try { if (in != null) in.close(); } catch (Throwable t) { /* ignore */ }
        }
    }

    private static long fileStamp(String path) {
        try {
            File f = new File(path);
            if (!f.exists()) return -1L;
            return f.lastModified() ^ (f.length() << 20);
        } catch (Throwable t) {
            return -1L;
        }
    }

    private static void refreshLocked() {
        long pm = fileStamp(policyPath);
        if (pm != policyMtime) {
            policyMtime = pm;
            policyWirelessEnabled = true;
            knownMacs.clear();
            deniedMacs.clear();
            lastUsedMac = null;
            if (pm != -1L) {
                String text = readSmallFile(policyPath);
                if (text != null) parsePolicyLocked(text);
            }
        }

        if (settingsPath == null) {
            settingsHasWireless = true;
            settingsWirelessEnabled = CarPlaySettingsUi.isWirelessCarPlayEnabled();
        } else {
            long sm = fileStamp(settingsPath);
            if (sm != settingsMtime) {
                settingsMtime = sm;
                settingsHasWireless = false;
                settingsWirelessEnabled = true;
                if (sm != -1L) {
                    String text = readSmallFile(settingsPath);
                    if (text != null) parseSettingsLocked(text);
                }
            }
        }

        long fm = fileStamp(fallbackPath);
        if (fm != fallbackMtime) {
            fallbackMtime = fm;
            fallbackMacs.clear();
            if (fm != -1L) {
                String text = readSmallFile(fallbackPath);
                if (text != null) parseMacListLocked(text, fallbackMacs);
            }
        }

        long rm = fileStamp(rfcommPath);
        if (rm != rfcommMtime) {
            rfcommMtime = rm;
            rfcommActiveMac = null;
            if (rm != -1L) {
                String text = readSmallFile(rfcommPath);
                if (text != null) {
                    String line = firstLine(text);
                    rfcommActiveMac = normalizeCanonicalMac(line);
                }
            }
        }

        if (requireReadyFile) {
            long dm = fileStamp(readyPath);
            if (dm != readyMtime) {
                readyMtime = dm;
                boolean wasReady = wirelessDaemonReady;
                wirelessDaemonReady = (dm != -1L);
                if (wasReady != wirelessDaemonReady) {
                    beacon.readyWaitRetries = 0;
                }
            }
        }
    }

    private static String firstLine(String text) {
        int nl = text.indexOf('\n');
        String line = nl >= 0 ? text.substring(0, nl) : text;
        return line.trim();
    }

    private static void registerAddressMappingLocked(String sdkKey, String mac) {
        if (sdkKey == null || mac == null) return;
        String trimmed = sdkKey.trim();
        if (trimmed.length() == 0) return;
        addressToMac.put(trimmed.toLowerCase(), mac);
        String md5 = TransportDevicePolicy.siWirelessUniqueId(trimmed);
        if (md5 != null) addressToMac.put(md5, mac);
    }

    private static void parsePolicyLocked(String text) {
        addressToMac.clear();
        int start = 0;
        int len = text.length();
        while (start < len) {
            int nl = text.indexOf('\n', start);
            String line = (nl >= 0 ? text.substring(start, nl) : text.substring(start)).trim();
            start = nl >= 0 ? nl + 1 : len;
            if (line.length() == 0) continue;
            if (line.startsWith("wireless=")) {
                policyWirelessEnabled = !"0".equals(line.substring(9).trim());
            } else if (line.startsWith("last_used=")) {
                String rawKey = line.substring(10);
                String mac = normalizeSdkPeerKey(rawKey);
                if (mac != null) {
                    lastUsedMac = mac;
                    knownMacs.add(mac);
                    registerAddressMappingLocked(rawKey, mac);
                }
            } else if (line.startsWith("known=")) {
                String rawKey = line.substring(6);
                String mac = normalizeSdkPeerKey(rawKey);
                if (mac != null) {
                    knownMacs.add(mac);
                    registerAddressMappingLocked(rawKey, mac);
                }
            } else if (line.startsWith("denied=")) {
                String mac = normalizeSdkPeerKey(line.substring(7));
                if (mac != null) deniedMacs.add(mac);
            }
        }
    }

    private static void parseSettingsLocked(String text) {
        int start = 0;
        int len = text.length();
        while (start < len) {
            int nl = text.indexOf('\n', start);
            String line = (nl >= 0 ? text.substring(start, nl) : text.substring(start)).trim();
            start = nl >= 0 ? nl + 1 : len;
            if (line.startsWith("wireless_carplay=")) {
                settingsHasWireless = true;
                settingsWirelessEnabled = !"0".equals(line.substring(17).trim());
            }
        }
    }

    private static void parseMacListLocked(String text, Set out) {
        int start = 0;
        int len = text.length();
        while (start < len) {
            int nl = text.indexOf('\n', start);
            String line = (nl >= 0 ? text.substring(start, nl) : text.substring(start)).trim();
            start = nl >= 0 ? nl + 1 : len;
            String mac = normalizeCanonicalMac(line);
            if (mac != null) out.add(mac);
        }
    }

    /** True iff Bluetooth audio/telephony profiles should be suppressed for `deviceAddress`. */
    public static boolean isBlockedDevice(String deviceAddress) {
        String norm = normalizeCanonicalMac(deviceAddress);
        if (norm == null) return false;
        synchronized (LOCK) {
            refreshLocked();
            return isBlockedDeviceLocked(norm);
        }
    }

    /** True when the stock Bluetooth OBEX password popup (cMPOPUPBLUETOOTHOBEXMAIN)
     *  should be auto-rejected without showing UI.
     *  iOS returns OBEX Unauthorized (0x41) to stock btstack PBAP phonebook pulls
     *  during fresh pairing / Wireless CarPlay handover or while CarPlay is active;
     *  btstack misinterprets 0x41 as requiring an OBEX password that does not exist
     *  on iPhones. Auto-rejecting keeps CarPlay and Wireless pairing uninterrupted
     *  while preserving stock behavior for unrelated BT phones outside CarPlay. */
    public static boolean shouldSuppressObexAuth(String deviceName) {
        return shouldSuppressObexAuth(deviceName, System.currentTimeMillis());
    }

    public static boolean shouldSuppressObexAuth(String deviceName, long nowMs) {
        if (isAnyCarPlayActive()) {
            return true;
        }
        String wanted = (deviceName != null) ? deviceName.trim() : "";
        synchronized (LOCK) {
            refreshLocked();
            boolean wirelessOn = settingsHasWireless ? settingsWirelessEnabled : policyWirelessEnabled;
            if (!wirelessOn) {
                return false;
            }
            String activeRfcomm = rfcommActiveMac;
            TrustedDevice[] devices = cachedDevices;
            boolean matchedByName = false;
            if (wanted.length() > 0 && devices != null) {
                for (int i = 0; i < devices.length; i++) {
                    TrustedDevice d = devices[i];
                    if (d == null) continue;
                    String dn = d.getDeviceName();
                    if (dn == null || !wanted.equals(dn.trim())) continue;
                    String norm = normalizeCanonicalMac(d.getDeviceAddress());
                    if (norm == null) continue;
                    matchedByName = true;
                    if (norm.equals(activeRfcomm)) {
                        return true;
                    }
                    if (!deniedMacs.contains(norm) && !fallbackMacs.contains(norm)
                            && (knownMacs.contains(norm)
                                || norm.equals(lastUsedMac)
                                || pendingNewPairMacs.contains(norm)
                                || isRecentNewProbeLocked(norm, nowMs))) {
                        return true;
                    }
                }
            }
            /* If Wireless CarPlay RFCOMM handover is actively running and either
             * deviceName was empty or ATTR_TRUSTEDDEVICES hasn't reported the freshly
             * paired device yet, suppress so fresh-pair handover is never interrupted. */
            return activeRfcomm != null && !matchedByName;
        }
    }

    private static boolean isRecentNewProbeLocked(String norm, long nowMs) {
        Long ts = (Long) lastNewProbeMs.get(norm);
        return ts != null && nowMs >= ts.longValue()
            && (nowMs - ts.longValue()) < NEW_PROBE_COOLDOWN_MS;
    }

    private static boolean isRfcommActiveLocked(String normMac) {
        return normMac != null && normMac.equals(rfcommActiveMac);
    }

    private static boolean scheduleRecheckLocked(final DSIBluetooth dsi, long delayMs) {
        if (dsi == null || dsi != activeDsi) return false;
        long now = System.currentTimeMillis();
        long target = now + delayMs;
        /* Deduplicate pending timer callbacks so timers never multiply recursively. */
        if (pendingRecheckTask != null && nextRecheckAtMs > now && nextRecheckAtMs <= target) {
            return false;
        }
        if (pendingRecheckTask != null) {
            try { pendingRecheckTask.cancel(); } catch (Throwable t) { /* ignore */ }
            pendingRecheckTask = null;
            nextRecheckAtMs = 0L;
        }
        try {
            if (graceTimer == null) {
                graceTimer = new Timer(true);
            }
            TimerTask task = newRecheckTask(dsi);
            nextRecheckAtMs = target;
            pendingRecheckTask = task;
            graceTimer.schedule(task, delayMs);
            return true;
        } catch (Throwable t) {
            return replaceGraceTimerLocked(dsi, TIMER_KIND_RECHECK, false, delayMs, target);
        }
    }

    private static TimerTask newRecheckTask(final DSIBluetooth dsi) {
        return new TimerTask() {
            public void run() {
                try {
                    DSIBluetooth cur;
                    synchronized (LOCK) {
                        if (pendingRecheckTask != this) return;
                        nextRecheckAtMs = 0L;
                        pendingRecheckTask = null;
                        cur = activeDsi;
                        rfcommMtime = Long.MIN_VALUE;
                        readyMtime = Long.MIN_VALUE;
                    }
                    if (cur == dsi) {
                        evaluateTrustedDevices(cur, null, System.currentTimeMillis());
                    }
                } catch (Throwable t) {
                    Log.w(TAG, "recheck timer failed: " + t);
                }
            }
        };
    }

    private static boolean scheduleDisconnectTaskLocked(final DSIBluetooth dsi, long delayMs, boolean isStep) {
        if (dsi == null || dsi != activeDsi || !isCarPlaySessionActive()) return false;
        if (delayMs < 1L) delayMs = 1L;
        long now = System.currentTimeMillis();
        long target = now + delayMs;
        if (pendingDisconnectTask != null && nextDisconnectAtMs > now && nextDisconnectAtMs <= target) {
            return false;
        }
        cancelDisconnectTaskLocked();
        try {
            if (graceTimer == null) {
                graceTimer = new Timer(true);
            }
            TimerTask task = newDisconnectTask(dsi, isStep);
            nextDisconnectAtMs = target;
            pendingDisconnectTask = task;
            pendingDisconnectIsStep = isStep;
            graceTimer.schedule(task, delayMs);
            return true;
        } catch (Throwable t) {
            return replaceGraceTimerLocked(dsi, TIMER_KIND_DISCONNECT, isStep, delayMs, target);
        }
    }

    private static TimerTask newDisconnectTask(final DSIBluetooth dsi, final boolean isStep) {
        return new TimerTask() {
            public void run() {
                try {
                    DSIBluetooth cur;
                    synchronized (LOCK) {
                        if (pendingDisconnectTask != this) return;
                        nextDisconnectAtMs = 0L;
                        pendingDisconnectTask = null;
                        pendingDisconnectIsStep = false;
                        cur = activeDsi;
                        if (cur != dsi || !isCarPlaySessionActive()) return;
                        if (isStep) {
                            disconnectStepCount++;
                        } else {
                            disconnectFailureCount++;
                            disconnectSerialized = true;
                        }
                    }
                    evaluateTrustedDevices(cur, null, System.currentTimeMillis());
                } catch (Throwable t) {
                    Log.w(TAG, "disconnect retry timer failed: " + t);
                }
            }
        };
    }

    private static int expandBlockedServiceMask(int svc) {
        if (svc == DSIBluetooth.SERVICETYPE_ALL) return ALL_BLOCKED_MASK;
        return svc & ALL_BLOCKED_MASK;
    }

    /** Public/testable handler for RP_RESPONSEDISCONNECTSERVICE.
     *  btstack's BtJobManager rejects BtJobStopService when another job (e.g. connect/PBAP
     *  or a concurrent disconnect) is running; without retrying on failure, A2DP/HFP stay
     *  connected until a ~120s btstack/PBAP update fires ATTR_TRUSTEDDEVICES mid-playback,
     *  causing iOS to pause music when A2DP finally drops. */
    public static void handleDisconnectServiceResponse(DSIBluetooth dsi, String addr, int svc,
                                                       int result, long nowMs) {
        if (dsi == null || result == DSIBluetooth.RESULT_INTERMEDIATE) return;
        String matchedNorm = null;
        boolean ok = (result == DSIBluetooth.RESULT_OK);
        synchronized (LOCK) {
            if (activeDsi != dsi || !isCarPlaySessionActive()) return;
            refreshLocked();
            String norm = resolveAddressToMacLocked(addr);
            if (norm == null || !isActiveCarPlayPeerLocked(norm)) return;
            int mask = expandBlockedServiceMask(svc);
            if (mask == 0 && svc != DSIBluetooth.SERVICETYPE_NONE) {
                /* Unrelated non-blocked service (e.g. SPP) — do not touch blocked-bit retry state. */
                return;
            }
            matchedNorm = norm;
            if (ok) {
                if (mask != 0) {
                    if (!norm.equals(ackedDisconnectMac)) {
                        ackedDisconnectMac = norm;
                        ackedDisconnectMask = mask;
                    } else {
                        ackedDisconnectMask |= mask;
                    }
                }
                if (!hasUnackedActiveBlockedBitLocked(norm)) {
                    cancelDisconnectTaskLocked();
                } else if (disconnectSerialized && disconnectStepCount < MAX_DISCONNECT_STEPS
                        && disconnectFailureCount < MAX_DISCONNECT_RETRIES) {
                    long delay = remainingDisconnectThrottleForUnackedBitsLocked(norm, nowMs);
                    scheduleDisconnectTaskLocked(dsi, delay, true);
                }
            } else {
                disconnectSerialized = true;
                if (norm.equals(ackedDisconnectMac) && mask != 0) {
                    ackedDisconnectMask &= ~mask;
                }
                /* Stamp a 2s backoff deadline rather than removing the throttle entry so
                 * unsolicited ATTR_TRUSTEDDEVICES cannot immediately storm concurrent retries. */
                int toBackoff = (mask != 0) ? mask : ALL_BLOCKED_MASK;
                long backoffStamp = nowMs - DISCONNECT_THROTTLE_MS + DISCONNECT_RETRY_DELAY_MS;
                for (int b = 0; b < ALL_BLOCKED_BITS.length; b++) {
                    int bit = ALL_BLOCKED_BITS[b];
                    if ((toBackoff & bit) != 0) {
                        lastDisconnectMs.put(norm + ":" + bit, new Long(backoffStamp));
                    }
                }
                if (disconnectFailureCount < MAX_DISCONNECT_RETRIES) {
                    scheduleDisconnectTaskLocked(dsi, DISCONNECT_RETRY_DELAY_MS, false);
                }
            }
        }
        if (matchedNorm != null) {
            if (ok) {
                Log.i(TAG, "disconnect BT service response OK type=" + svc + " for " + matchedNorm);
            } else {
                Log.w(TAG, "disconnect BT service FAILED type=" + svc + " result=" + result + " for " + matchedNorm);
            }
        }
    }

    /** Public/testable handler for ATTR_INCOMINGSERVICEREQUEST. */
    public static void handleIncomingServiceRequest(DSIBluetooth dsi, RequestIncomingService req,
                                                    int validFlag, long nowMs) {
        if (dsi == null || req == null || validFlag != 1) return;
        String rawAddr = req.getBtDeviceAddress();
        String norm = normalizeCanonicalMac(rawAddr);
        if (norm == null) return;
        int svc = req.getBtServiceType();
        boolean blockNow = false;
        synchronized (LOCK) {
            if (!isCarPlaySessionActive() && !isEarlyDropOpenLocked(norm, nowMs)) return;
            refreshLocked();
            if (!isActiveCarPlayPeerLocked(norm)) return;
            if ((svc & ALL_BLOCKED_MASK) != 0) {
                blockNow = true;
            }
        }
        if (blockNow) {
            try {
                dsi.requestAcceptIncomingServiceRequest(rawAddr, svc, false);
                Log.w(TAG, "rejected incoming BT service type=" + svc + " for CarPlay peer " + norm);
            } catch (Throwable t) {
                Log.w(TAG, "requestAcceptIncomingServiceRequest failed: " + t);
            }
        }
    }

    /** Public/testable handler for ATTR_ACCESSIBLEMODE. */
    public static void handleAccessibleMode(DSIBluetooth dsi, int mode, boolean discoverable,
                                            int validFlag, long nowMs) {
        if (dsi == null || validFlag != 1) return;
        synchronized (LOCK) {
            beacon.accessibleMode = mode;
            beacon.discoverable = discoverable;
        }
        syncBeaconMode(dsi, nowMs);
    }

    private static boolean isPowerOnState(int state) {
        return state == DSIPowerManagement.POWERSTATE_ON
            || state == DSIPowerManagement.POWERSTATE_ON_TEL;
    }

    private static boolean shouldSignalPowerWakeLocked(long nowMs) {
        refreshLocked();
        if (!policyWirelessEnabled || (settingsHasWireless && !settingsWirelessEnabled)) {
            return false;
        }
        if (lastPowerWakeMs != 0L && nowMs >= lastPowerWakeMs
                && (nowMs - lastPowerWakeMs) < POWER_WAKE_THROTTLE_MS) {
            return false;
        }
        lastPowerWakeMs = nowMs;
        lastBtWakeMs = 0L;
        return true;
    }

    private static void emitWakeEvent(String reason, long nowMs) {
        String payload = "wake=" + reason + "\n---\n";
        WakeEventSink sink;
        synchronized (LOCK) {
            sink = wakeEventSink;
        }
        try {
            CarPlaySettingsServer.getInstance().sendEvent(payload);
        } catch (Throwable t) {
            Log.w(TAG, "sendEvent wake failed: " + t);
        }
        if (sink != null) {
            try {
                sink.onWakeEvent(payload);
            } catch (Throwable t) {
                Log.w(TAG, "wake sink failed: " + t);
            }
        }
        Log.i(TAG, "sent wireless wake event (" + reason + ") at " + nowMs);
    }

    /** Public/testable handler for DSIPowerManagement ATTR_POWERMANAGEMENTSTATE. */
    public static void handlePowerManagementState(int state, int validFlag, long nowMs) {
        if (validFlag != 1) return;
        boolean fireWake = false;
        int standbyChange = -1;
        synchronized (LOCK) {
            int prev = lastPowerState;
            lastPowerState = state;
            if (prev != -1 && !isPowerOnState(prev) && isPowerOnState(state)) {
                fireWake = shouldSignalPowerWakeLocked(nowMs);
            }
            /* Only the power state enters standby: ClampS off alone is not standby (the
             * volume knob wakes the MMI to POWERSTATE_ON with ignition off). */
            boolean standby = !isPowerOnState(state);
            if (standby != powerStandby) {
                powerStandby = standby;
                standbyChange = standby ? 1 : 0;
            }
        }
        /* Publish standby=0 before the wake event so the daemon is unblocked first. */
        if (standbyChange != -1) {
            publishStandby(state, nowMs);
        }
        if (fireWake) {
            emitWakeEvent("power", nowMs);
        }
    }

    /** Public/testable handler for DSIPowerManagement ATTR_CLAMPSIGNAL. */
    public static void handleClampSignal(ClampSignal clampSignal, int validFlag, long nowMs) {
        if (validFlag != 1 || clampSignal == null) return;
        int next = clampSignal.isClampS() ? 1 : 0;
        boolean fireWake = false;
        boolean leftStandby = false;
        int prev;
        synchronized (LOCK) {
            prev = lastClampSState;
            lastClampSState = next;
            if (prev == 0 && next == 1) {
                fireWake = shouldSignalPowerWakeLocked(nowMs);
                /* Ignition wake can precede the POWERSTATE_ON callback: unblock early. */
                if (powerStandby) {
                    powerStandby = false;
                    leftStandby = true;
                }
            }
        }
        if (prev != next) {
            try {
                CarPlayWlanGuard.onClampSChanged(prev, next);
            } catch (Throwable t) { /* ignore */ }
        }
        if (leftStandby) {
            publishStandby(-1, nowMs);
        }
        if (fireWake) {
            emitWakeEvent("power", nowMs);
        }
    }

    /** True while DSIPowerManagement reports a non-ON state (MMI standby / off). */
    public static boolean isPowerStandby() {
        synchronized (LOCK) {
            return powerStandby;
        }
    }

    /** True when the last valid ClampS notification reported ignition off (0). */
    public static boolean isClampSOff() {
        synchronized (LOCK) {
            return lastClampSState == 0;
        }
    }

    private static void publishStandby(int state, long nowMs) {
        synchronized (STANDBY_PUBLISH_LOCK) {
            boolean standby;
            synchronized (LOCK) {
                standby = powerStandby;
            }
            Log.i(TAG, "MMI power standby=" + (standby ? 1 : 0) + " (powerState=" + state + ") at " + nowMs);
            try {
                CarPlaySettingsUi.setPowerStandby(standby);
            } catch (Throwable t) {
                Log.w(TAG, "standby publish failed: " + t);
            }
        }
    }

    /** Public/testable handler for ATTR_BTSTATE. */
    public static void handleBtState(DSIBluetooth dsi, int state, int validFlag, long nowMs) {
        if (dsi == null || validFlag != 1) return;
        boolean fireWake = false;
        synchronized (LOCK) {
            beacon.btState = state;
            if (state != DSIBluetooth.BTSTATE_ON) {
                beacon.onBtOff();
                activeKnownBtMacs.clear();
            }
            int prevBt = lastBtWakeState;
            lastBtWakeState = state;
            if (prevBt != -1 && prevBt != DSIBluetooth.BTSTATE_ON && state == DSIBluetooth.BTSTATE_ON) {
                fireWake = shouldSignalPowerWakeLocked(nowMs);
            }
        }
        if (fireWake) {
            emitWakeEvent("bt", nowMs);
        }
        syncBeaconMode(dsi, nowMs);
    }

    /** Keep Classic BT Discoverable (AM_GENERAL_ACCESSIBLE) active while Wireless CarPlay is
     *  enabled, wireless-daemon is ready, BT is ON, and no CarPlay session is active, so our
     *  EIR CarPlay UUID (ec884348-cd41-40a2-9727-575d50bf1fd3) stays visible in iOS Settings ->
     *  CarPlay -> Available Cars. Restore AM_CONNECTABLE_ONLY when CarPlay activates or wireless
     *  is turned OFF (only if we enabled discoverable ourselves). */
    public static void syncBeaconMode(DSIBluetooth dsi, long nowMs) {
        if (dsi == null) return;
        int targetMode = -1;
        synchronized (LOCK) {
            boolean anyCpActive = isAnyCarPlayActive();
            refreshLocked();
            if (beacon.btState != DSIBluetooth.BTSTATE_ON) {
                beacon.active = false;
                return;
            }
            boolean wirelessOn = settingsHasWireless ? settingsWirelessEnabled : policyWirelessEnabled;
            boolean wantBeacon = wirelessOn && wirelessDaemonReady && !anyCpActive;
            if (wirelessOn && !anyCpActive && !wirelessDaemonReady
                    && beacon.readyWaitRetries < MAX_BEACON_READY_RETRIES) {
                if (scheduleRecheckLocked(dsi, 3000L)) {
                    beacon.readyWaitRetries++;
                }
            }
            if (wantBeacon) {
                /* Only transition from AM_CONNECTABLE_ONLY (3) with discoverable=false; never
                 * override AM_NOT_ACCESSIBLE (1) / AM_UNSPECIFIED (0) or existing user visibility. */
                if (beacon.accessibleMode == DSIBluetooth.AM_CONNECTABLE_ONLY && !beacon.discoverable) {
                    if (!beacon.isThrottled(DSIBluetooth.AM_GENERAL_ACCESSIBLE, nowMs)) {
                        targetMode = DSIBluetooth.AM_GENERAL_ACCESSIBLE;
                        beacon.recordCommand(targetMode, nowMs);
                    } else {
                        scheduleRecheckLocked(dsi, beacon.remainingThrottleMs(nowMs) + 250L);
                    }
                }
            } else if (beacon.active) {
                boolean currentlyDiscoverable =
                    beacon.accessibleMode == DSIBluetooth.AM_GENERAL_ACCESSIBLE || beacon.discoverable;
                boolean enableInFlight = (beacon.lastTarget == DSIBluetooth.AM_GENERAL_ACCESSIBLE);
                if (!currentlyDiscoverable && !enableInFlight) {
                    /* Confirmed back to connectable-only with no enable command in flight. */
                    beacon.active = false;
                } else {
                    if (!beacon.isThrottled(DSIBluetooth.AM_CONNECTABLE_ONLY, nowMs)) {
                        targetMode = DSIBluetooth.AM_CONNECTABLE_ONLY;
                        beacon.recordCommand(targetMode, nowMs);
                    } else {
                        scheduleRecheckLocked(dsi, beacon.remainingThrottleMs(nowMs) + 250L);
                    }
                }
            }
        }
        if (targetMode >= 0) {
            try {
                dsi.setAccessibleMode(targetMode);
                Log.i(TAG, "CarPlay BT beacon setAccessibleMode(" + targetMode + ")");
            } catch (Throwable t) {
                synchronized (LOCK) {
                    if (targetMode == DSIBluetooth.AM_GENERAL_ACCESSIBLE) {
                        beacon.active = false;
                    }
                    beacon.lastTarget = -1;
                }
                Log.w(TAG, "setAccessibleMode(" + targetMode + ") failed: " + t);
            }
        }
    }

    /** Public/testable handler for ATTR_TRUSTEDDEVICES. */
    public static void handleTrustedDevices(DSIBluetooth dsi, TrustedDevice[] devices,
                                            int validFlag, long nowMs) {
        if (dsi == null || devices == null || validFlag != 1) return;
        logActiveServices(dsi, devices);
        evaluateTrustedDevices(dsi, devices, nowMs);
    }

    /** Log when the stock Bluetooth services of a known CarPlay phone really come up or go
     *  down.  requestDisconnectService only asks for it, and the iPhone may pause its music
     *  when a link goes, so the log has to show that moment next to the playback rate. */
    private static void logActiveServices(DSIBluetooth dsi, TrustedDevice[] devices) {
        for (int i = 0; i < devices.length; i++) {
            TrustedDevice d = devices[i];
            if (d == null) continue;
            String norm = normalizeCanonicalMac(d.getDeviceAddress());
            if (norm == null) continue;
            int active = d.getActiveServiceTypes();
            int before;
            boolean session;
            synchronized (LOCK) {
                if (activeDsi != null && activeDsi != dsi) return;
                refreshLocked();
                if (!knownMacs.contains(norm)) {
                    loggedActiveServices.remove(norm);
                    continue;
                }
                Integer prev = (Integer) loggedActiveServices.get(norm);
                before = prev == null ? 0 : prev.intValue();
                if (active == before) continue;
                loggedActiveServices.put(norm, new Integer(active));
                session = isCarPlaySessionActive();
            }
            Log.w(TAG, "BT services now " + active + " (up " + (active & ~before)
                + ", down " + (before & ~active) + ") carplay=" + session + " peer " + norm);
        }
    }

    /** Evaluate BT guard/wake/probe state. When {@code dsiDevices} is non-null (a live
     *  ATTR_TRUSTEDDEVICES update from DSI), {@code cachedDevices} is updated atomically;
     *  internal re-evaluations pass {@code null} to read the freshest {@code cachedDevices}
     *  under LOCK without risking clobbering a newer DSI snapshot. */
    private static void evaluateTrustedDevices(DSIBluetooth dsi, TrustedDevice[] dsiDevices, long nowMs) {
        if (dsi == null) return;
        List restoreOps = null;
        List disconnectOps = null;
        String probePathSnapshot = null;
        String probeMac = null;
        String wakePathSnapshot = null;
        String wakeMac = null;
        boolean hasDevices = false;
        synchronized (LOCK) {
            if (activeDsi != null && activeDsi != dsi) return;
            boolean cpActive = isCarPlaySessionActive();
            boolean anyCpActive = isAnyCarPlayActive();
            TrustedDevice[] devices;
            if (dsiDevices != null) {
                cachedDevices = dsiDevices;
                devices = dsiDevices;
            } else {
                if (activeDsi != dsi) return;
                devices = cachedDevices;
            }
            if (devices != null) {
                hasDevices = true;
                refreshLocked();
                boolean wirelessOn = settingsHasWireless ? settingsWirelessEnabled : policyWirelessEnabled;
                if (cpActive && !disconnectedDevices.isEmpty()) {
                    restoreOps = new ArrayList();
                    collectRestoreOpsLocked(false, restoreOps);
                }
                if (!forgottenBtMacs.isEmpty()) {
                    Iterator expIt = forgottenBtMacs.entrySet().iterator();
                    while (expIt.hasNext()) {
                        Map.Entry e = (Map.Entry) expIt.next();
                        ForgottenEntry fe = (ForgottenEntry) e.getValue();
                        if (fe == null || fe.isUnseenExpired(nowMs)) {
                            expIt.remove();
                        }
                    }
                }
                Set seenTrusted = (dsiDevices != null) ? new HashSet() : null;
                Set seenActiveKnown = new HashSet();
                Set seenActiveUnknown = new HashSet();
                Set seenForgotten = new HashSet();
                boolean hasDeferredUnknown = false;
                boolean earlyRecheck = false;
                long deferredWakeDelayMs = 0L;
                boolean sawActivePeerWithBlocked = false;
                long deferredDisconnectDelayMs = 0L;
                if (dsiDevices != null) {
                    /* Fresh live snapshot from btstack supersedes optimistic RESULT_OK acks. */
                    ackedDisconnectMac = null;
                    ackedDisconnectMask = 0;
                }
                for (int i = 0; i < devices.length; i++) {
                    TrustedDevice d = devices[i];
                    if (d == null) continue;
                    String rawAddr = d.getDeviceAddress();
                    String norm = normalizeCanonicalMac(rawAddr);
                    if (norm == null) continue;
                    if (seenTrusted != null) {
                        seenTrusted.add(norm);
                    }
                    boolean newlyPaired = (dsiDevices != null) && trustedSnapshotSeen
                        && !knownTrustedMacs.contains(norm);
                    int active = d.getActiveServiceTypes();
                    if (!isBlockedDeviceLocked(norm)) {
                        if (knownMacs.contains(norm)) {
                            forgottenBtMacs.remove(norm);
                            pendingNewPairMacs.remove(norm);
                        } else {
                            ForgottenEntry fe = (ForgottenEntry) forgottenBtMacs.get(norm);
                            if (active != 0 && fe != null) {
                                fe.seenActive = true;
                                seenForgotten.add(norm);
                            }
                            if (newlyPaired && !deniedMacs.contains(norm)
                                    && !forgottenBtMacs.containsKey(norm)) {
                                pendingNewPairMacs.add(norm);
                            }
                        }
                        /* MMI-initiated brand-new BT phone probe: when a phone not yet in known=/denied=
                         * is freshly paired into ATTR_TRUSTEDDEVICES (even if active==0 initially) or
                         * connects via stock Bluetooth, trigger a bounded CarPlay SDP+RFCOMM probe so
                         * iPhones prompt "Use CarPlay?" immediately without waiting for iOS to initiate. */
                        boolean isPendingNewPair = pendingNewPairMacs.contains(norm);
                        if (wirelessOn && !knownMacs.contains(norm) && !deniedMacs.contains(norm)
                                && (!fallbackMacs.contains(norm) || isPendingNewPair)
                                && !forgottenBtMacs.containsKey(norm)) {
                            if (active != 0) {
                                seenActiveUnknown.add(norm);
                            }
                            if (active != 0 || isPendingNewPair) {
                                boolean eligibleNow = wirelessDaemonReady && !powerStandby
                                    && !anyCpActive && !isRfcommActiveLocked(norm)
                                    && (isPendingNewPair || !activeUnknownBtMacs.contains(norm));
                                if (eligibleNow) {
                                    if (probeMac == null) {
                                        Long prevProbe = (Long) lastNewProbeMs.get(norm);
                                        boolean inCooldown = prevProbe != null
                                            && nowMs >= prevProbe.longValue()
                                            && (nowMs - prevProbe.longValue()) < NEW_PROBE_COOLDOWN_MS;
                                        if (active != 0) {
                                            activeUnknownBtMacs.add(norm);
                                        }
                                        pendingNewPairMacs.remove(norm);
                                        if (!inCooldown) {
                                            lastNewProbeMs.put(norm, new Long(nowMs));
                                            probePathSnapshot = btProbePath;
                                            probeMac = norm;
                                        }
                                    } else {
                                        /* Second unknown phone in same snapshot: defer until first probe finishes. */
                                        hasDeferredUnknown = true;
                                    }
                                }
                            }
                        }
                        /* A known CarPlay peer in BT fallback stays unblocked for BT audio,
                         * yet must still signal bt_wake on a fresh BT reconnect (0 -> active)
                         * without repeating every 15s while continuously idle on BT. */
                        if (fallbackMacs.contains(norm) && wirelessOn && knownMacs.contains(norm)
                                && !deniedMacs.contains(norm) && (active != 0 || newlyPaired)) {
                            if (activeKnownBtMacs.contains(norm) || cpActive || isRfcommActiveLocked(norm)) {
                                if (active != 0) seenActiveKnown.add(norm);
                            } else if (wirelessDaemonReady && !powerStandby) {
                                if (wakeMac == null && shouldSignalBtWakeLocked(nowMs)) {
                                    wakePathSnapshot = btWakePath;
                                    wakeMac = norm;
                                    if (active != 0) seenActiveKnown.add(norm);
                                } else {
                                    long waitMs = wakeMac == null
                                        ? remainingBtWakeThrottleMsLocked(nowMs)
                                        : BT_WAKE_THROTTLE_MS;
                                    if (waitMs > 0L && (deferredWakeDelayMs == 0L || waitMs < deferredWakeDelayMs)) {
                                        deferredWakeDelayMs = waitMs;
                                    }
                                }
                            }
                        }
                        continue;
                    }
                    activeUnknownBtMacs.remove(norm);
                    pendingNewPairMacs.remove(norm);
                    forgottenBtMacs.remove(norm);
                    if (active != 0) {
                        seenActiveKnown.add(norm);
                    }
                    /* Signal wireless-daemon whenever a known CarPlay phone appears on BT
                     * without an active CarPlay/RFCOMM session (e.g. cold boot or fresh MMI
                     * re-pairing where iPhone is in known= and daemon's initial probes slept). */
                    if ((active != 0 || newlyPaired) && !cpActive && !isRfcommActiveLocked(norm)
                            && wirelessDaemonReady && !powerStandby) {
                        if (wakeMac == null && shouldSignalBtWakeLocked(nowMs)) {
                            wakePathSnapshot = btWakePath;
                            wakeMac = norm;
                        }
                    }
                    /* Never disconnect A2DP/HFP/PBAP before CarPlay is actually active:
                     * cutting the last BT profile drops the Blue SDK ACL before iOS can
                     * open RFCOMM ch 4 (and breaks BT audio if CarPlay isn't running).
                     * While active, only disconnect the active CarPlay peer (not a
                     * passenger's previously paired phone in known=). */
                    if (!cpActive) {
                        if (!mayDropEarlyLocked(norm, active, nowMs)) {
                            /* Hands-free can come up just before the RFCOMM marker does. */
                            if ((active & HFP_MASK) != 0 && isWirelessSessionStarting()
                                    && !norm.equals(earlyDropMac)
                                    && earlyRechecks < MAX_EARLY_RECHECKS) {
                                earlyRechecks++;
                                earlyRecheck = true;
                            }
                            continue;
                        }
                    } else if (!isActiveCarPlayPeerLocked(norm)) {
                        continue;
                    }
                    int toDrop = active & ALL_BLOCKED_MASK;
                    if (dsiDevices == null && norm.equals(ackedDisconnectMac)) {
                        toDrop &= ~ackedDisconnectMask;
                    }
                    if (toDrop != 0) {
                        sawActivePeerWithBlocked = true;
                        int role = d.getDeviceRole();
                        /* On retries after a busy/failed disconnect, send one service at a time
                         * so btstack's BtJobManager never rejects concurrent BtJobStopService jobs. */
                        boolean oneAtATime = disconnectSerialized;
                        int addedForPeer = 0;
                        for (int b = 0; b < ALL_BLOCKED_BITS.length; b++) {
                            int bit = ALL_BLOCKED_BITS[b];
                            if ((toDrop & bit) != 0 && shouldSendDisconnectLocked(norm, bit, nowMs)) {
                                if (disconnectOps == null) disconnectOps = new ArrayList();
                                disconnectOps.add(new PendingServiceOp(rawAddr, norm, bit, role));
                                addedForPeer++;
                                if (oneAtATime) break;
                            }
                        }
                        if (addedForPeer == 0 && disconnectFailureCount < MAX_DISCONNECT_RETRIES
                                && disconnectStepCount < MAX_DISCONNECT_STEPS) {
                            long waitMs = remainingDisconnectThrottleForUnackedBitsLocked(norm, nowMs);
                            if (deferredDisconnectDelayMs == 0L || waitMs < deferredDisconnectDelayMs) {
                                deferredDisconnectDelayMs = waitMs;
                            }
                        }
                    }
                }
                if (dsiDevices != null && cpActive && !sawActivePeerWithBlocked) {
                    resetDisconnectRetryStateLocked();
                } else if (cpActive && disconnectOps == null && deferredDisconnectDelayMs > 0L) {
                    scheduleDisconnectTaskLocked(dsi, deferredDisconnectDelayMs, disconnectSerialized);
                }
                if (seenTrusted != null) {
                    knownTrustedMacs.clear();
                    knownTrustedMacs.addAll(seenTrusted);
                    trustedSnapshotSeen = true;
                    if (!pendingNewPairMacs.isEmpty()) {
                        Iterator pit = pendingNewPairMacs.iterator();
                        while (pit.hasNext()) {
                            if (!seenTrusted.contains(pit.next())) {
                                pit.remove();
                            }
                        }
                    }
                }
                long recheckDelayMs = earlyRecheck ? EARLY_RECHECK_MS
                    : hasDeferredUnknown ? 14000L : 0L;
                if (deferredWakeDelayMs > 0L
                        && (recheckDelayMs == 0L || deferredWakeDelayMs < recheckDelayMs)) {
                    recheckDelayMs = deferredWakeDelayMs;
                }
                if (recheckDelayMs > 0L) {
                    scheduleRecheckLocked(dsi, recheckDelayMs);
                }
                if (!activeKnownBtMacs.isEmpty()) {
                    Iterator kit = activeKnownBtMacs.iterator();
                    while (kit.hasNext()) {
                        if (!seenActiveKnown.contains(kit.next())) {
                            kit.remove();
                        }
                    }
                }
                if (!seenActiveKnown.isEmpty()) {
                    activeKnownBtMacs.addAll(seenActiveKnown);
                }
                /* Drop disconnected unknown phones from activeUnknownBtMacs so a later reconnect
                 * (after NEW_PROBE_COOLDOWN_MS) can probe again if needed. */
                if (!activeUnknownBtMacs.isEmpty()) {
                    Iterator uit = activeUnknownBtMacs.iterator();
                    while (uit.hasNext()) {
                        if (!seenActiveUnknown.contains(uit.next())) {
                            uit.remove();
                        }
                    }
                }
                if (!forgottenBtMacs.isEmpty()) {
                    Iterator fit = forgottenBtMacs.entrySet().iterator();
                    while (fit.hasNext()) {
                        Map.Entry e = (Map.Entry) fit.next();
                        ForgottenEntry fe = (ForgottenEntry) e.getValue();
                        if (fe == null || (!seenForgotten.contains(e.getKey()) && fe.seenActive)) {
                            fit.remove();
                        }
                    }
                }
                pruneStaleEntriesLocked(nowMs);
            }
        }
        if (hasDevices) {
            if (probeMac != null && probePathSnapshot != null) {
                writeSignalFile(probePathSnapshot, probeMac, nowMs, "BT probe for new peer ");
            }
            if (wakeMac != null && wakePathSnapshot != null) {
                writeSignalFile(wakePathSnapshot, wakeMac, nowMs, "BT wake for CarPlay peer ");
            }
            executeRestoreOps(dsi, restoreOps);
            executeDisconnectOps(dsi, disconnectOps);
        }
        syncBeaconMode(dsi, nowMs);
    }

    private static String resolveAddressToMacLocked(String addr) {
        if (addr == null) return null;
        String trimmed = addr.trim();
        if (trimmed.length() == 0) return null;
        String mapped = (String) addressToMac.get(trimmed.toLowerCase());
        if (mapped != null) return mapped;
        String fromSdk = normalizeSdkPeerKey(trimmed);
        if (fromSdk != null) return fromSdk;
        return normalizeCanonicalMac(trimmed);
    }

    private static String resolveActiveSessionMacLocked() {
        if (carPlayActiveOverride >= 0) return null;
        return resolveAddressToMacLocked(CarPlayApp.activeWirelessDeviceAddress());
    }

    private static boolean isPeerReconnectingLocked(String norm) {
        if (norm == null) return false;
        if (isRfcommActiveLocked(norm)) return true;
        if (carPlayActiveOverride < 0) {
            String activatingAddr = CarPlayApp.activeWirelessActivatingAddress();
            if (activatingAddr != null) {
                if (activatingAddr.length() > 0) {
                    String connectingMac = resolveAddressToMacLocked(activatingAddr);
                    return connectingMac != null && connectingMac.equals(norm);
                }
                return lastUsedMac != null && lastUsedMac.equals(norm);
            }
        }
        return carPlayActiveOverride >= 0 && startingForTest;
    }

    private static boolean hasUnackedActiveBlockedBitLocked(String norm) {
        if (cachedDevices == null || norm == null) return false;
        int acked = norm.equals(ackedDisconnectMac) ? ackedDisconnectMask : 0;
        for (int i = 0; i < cachedDevices.length; i++) {
            TrustedDevice d = cachedDevices[i];
            if (d == null) continue;
            if (!norm.equals(normalizeCanonicalMac(d.getDeviceAddress()))) continue;
            int remaining = (d.getActiveServiceTypes() & ALL_BLOCKED_MASK) & ~acked;
            if (remaining != 0) return true;
        }
        return false;
    }

    private static long remainingDisconnectThrottleForUnackedBitsLocked(String norm, long nowMs) {
        long best = Long.MAX_VALUE;
        if (cachedDevices == null || norm == null) return DISCONNECT_NEXT_BIT_DELAY_MS;
        int acked = norm.equals(ackedDisconnectMac) ? ackedDisconnectMask : 0;
        for (int i = 0; i < cachedDevices.length; i++) {
            TrustedDevice d = cachedDevices[i];
            if (d == null) continue;
            if (!norm.equals(normalizeCanonicalMac(d.getDeviceAddress()))) continue;
            int remaining = (d.getActiveServiceTypes() & ALL_BLOCKED_MASK) & ~acked;
            for (int b = 0; b < ALL_BLOCKED_BITS.length; b++) {
                int bit = ALL_BLOCKED_BITS[b];
                if ((remaining & bit) == 0) continue;
                Long prev = (Long) lastDisconnectMs.get(norm + ":" + bit);
                if (prev == null || nowMs < prev.longValue()) return DISCONNECT_NEXT_BIT_DELAY_MS;
                long rem = DISCONNECT_THROTTLE_MS - (nowMs - prev.longValue());
                if (rem <= 0L) return DISCONNECT_NEXT_BIT_DELAY_MS;
                long needed = rem + 50L;
                if (needed < DISCONNECT_NEXT_BIT_DELAY_MS) needed = DISCONNECT_NEXT_BIT_DELAY_MS;
                if (needed < best) {
                    best = needed;
                }
            }
        }
        return best == Long.MAX_VALUE ? DISCONNECT_NEXT_BIT_DELAY_MS : best;
    }

    private static boolean isActiveCarPlayPeerLocked(String norm) {
        if (!isBlockedDeviceLocked(norm)) return false;
        /* Prefer the actual established wireless CarPlay session peer over rfcommActiveMac,
         * because Phone A can keep BT RFCOMM open while Phone B runs synthetic Wi-Fi CarPlay. */
        String sessionMac = resolveActiveSessionMacLocked();
        if (sessionMac != null) return sessionMac.equals(norm);
        String active = rfcommActiveMac != null ? rfcommActiveMac : lastUsedMac;
        return active != null && active.equals(norm);
    }

    private static boolean isBlockedDeviceLocked(String norm) {
        boolean wirelessOn = settingsHasWireless ? settingsWirelessEnabled : policyWirelessEnabled;
        if (!wirelessOn) return false;
        if (!knownMacs.contains(norm)) return false;
        if (deniedMacs.contains(norm)) return false;
        if (fallbackMacs.contains(norm)) return false;
        return true;
    }

    private static boolean shouldSendDisconnectLocked(String norm, int serviceBit, long nowMs) {
        String key = norm + ":" + serviceBit;
        Long prev = (Long) lastDisconnectMs.get(key);
        if (prev != null && nowMs >= prev.longValue() && (nowMs - prev.longValue()) < DISCONNECT_THROTTLE_MS) {
            return false;
        }
        lastDisconnectMs.put(key, new Long(nowMs));
        return true;
    }

    private static void pruneStaleEntriesLocked(long nowMs) {
        if (lastDisconnectMs.size() > 32) {
            Iterator it = lastDisconnectMs.entrySet().iterator();
            while (it.hasNext()) {
                Map.Entry e = (Map.Entry) it.next();
                Long ts = (Long) e.getValue();
                if (ts == null || nowMs < ts.longValue() || (nowMs - ts.longValue()) > 60000L) {
                    it.remove();
                }
            }
        }
        if (lastNewProbeMs.size() > 32) {
            Iterator it = lastNewProbeMs.entrySet().iterator();
            while (it.hasNext()) {
                Map.Entry e = (Map.Entry) it.next();
                Long ts = (Long) e.getValue();
                if (ts == null || nowMs < ts.longValue() || (nowMs - ts.longValue()) > NEW_PROBE_COOLDOWN_MS) {
                    it.remove();
                }
            }
        }
    }

    private static boolean shouldSignalBtWakeLocked(long nowMs) {
        if (btWakePath == null) return false;
        if (lastBtWakeMs != 0L && nowMs >= lastBtWakeMs && (nowMs - lastBtWakeMs) < BT_WAKE_THROTTLE_MS) {
            return false;
        }
        lastBtWakeMs = nowMs;
        return true;
    }

    private static long remainingBtWakeThrottleMsLocked(long nowMs) {
        if (lastBtWakeMs == 0L || nowMs < lastBtWakeMs) return 0L;
        long rem = BT_WAKE_THROTTLE_MS - (nowMs - lastBtWakeMs);
        return rem > 0L ? (rem + 250L) : 0L;
    }

    private static void writeSignalFile(String path, String norm, long nowMs, String logPrefix) {
        synchronized (PROBE_IO_LOCK) {
            long seq = ++btSignalSeq;
            byte[] bytes;
            try {
                bytes = (norm + " " + nowMs + " " + seq + "\n").getBytes("ISO-8859-1");
            } catch (Throwable t) {
                return;
            }
            File dst = new File(path);
            File tmp = new File(path + ".tmp");
            FileOutputStream out = null;
            boolean renamed = false;
            try {
                out = new FileOutputStream(tmp);
                out.write(bytes);
                out.flush();
                out.close();
                out = null;
                renamed = tmp.renameTo(dst);
                if (!renamed) {
                    try { tmp.delete(); } catch (Throwable ig) { /* ignore */ }
                    out = new FileOutputStream(dst);
                    out.write(bytes);
                    out.flush();
                }
                Log.i(TAG, "signaled wireless-daemon " + logPrefix + norm);
            } catch (Throwable t) {
                try { tmp.delete(); } catch (Throwable ig) { /* ignore */ }
            } finally {
                try { if (out != null) out.close(); } catch (Throwable t) { /* ignore */ }
            }
        }
    }

    private static void executeDisconnectOps(DSIBluetooth dsi, List ops) {
        if (dsi == null || ops == null || ops.isEmpty()) return;
        boolean sentAny = false;
        boolean hadThrow = false;
        for (int i = 0; i < ops.size(); i++) {
            PendingServiceOp op = (PendingServiceOp) ops.get(i);
            synchronized (LOCK) {
                if (activeDsi != null && activeDsi != dsi) return;
                if (!(isCarPlaySessionActive() || isEarlyDropOpenLocked(op.norm, System.currentTimeMillis()))
                        || !isActiveCarPlayPeerLocked(op.norm)) {
                    lastDisconnectMs.remove(op.norm + ":" + op.bit);
                    continue;
                }
            }
            try {
                dsi.requestDisconnectService(op.rawAddr, op.bit);
                sentAny = true;
            } catch (Throwable t) {
                hadThrow = true;
                synchronized (LOCK) {
                    long backoffStamp = System.currentTimeMillis() - DISCONNECT_THROTTLE_MS + DISCONNECT_RETRY_DELAY_MS;
                    lastDisconnectMs.put(op.norm + ":" + op.bit, new Long(backoffStamp));
                }
                Log.w(TAG, "requestDisconnectService failed: " + t);
                continue;
            }
            List lateRestoreOps = null;
            synchronized (LOCK) {
                if (activeDsi != null && activeDsi != dsi) return;
                DisconnectedDeviceState saved = (DisconnectedDeviceState) disconnectedDevices.get(op.norm);
                if (saved == null) {
                    disconnectedDevices.put(op.norm, new DisconnectedDeviceState(op.rawAddr, op.role, op.bit));
                } else {
                    saved.rawAddr = op.rawAddr;
                    saved.role = op.role;
                    saved.profileMask |= op.bit;
                }
                if (!isCarPlaySessionActive()) {
                    /* Heal race where onCarPlayDeactivated() returned early while
                     * disconnectedDevices was still empty before this disconnect completed. */
                    if (activeDsi == dsi) scheduleRestoreLocked();
                } else if (!isActiveCarPlayPeerLocked(op.norm)) {
                    /* Peer switched mid-disconnect: immediately restore the former peer. */
                    lateRestoreOps = new ArrayList();
                    collectRestoreOpsLocked(false, lateRestoreOps);
                }
            }
            Log.w(TAG, "disconnected BT service type=" + op.bit + " for CarPlay peer " + op.norm);
            executeRestoreOps(dsi, lateRestoreOps);
        }
        if (sentAny || hadThrow) {
            synchronized (LOCK) {
                if (activeDsi == dsi && isCarPlaySessionActive()
                        && disconnectFailureCount < MAX_DISCONNECT_RETRIES) {
                    boolean needVerify = hadThrow;
                    if (!needVerify) {
                        for (int i = 0; i < ops.size(); i++) {
                            PendingServiceOp op = (PendingServiceOp) ops.get(i);
                            if (hasUnackedActiveBlockedBitLocked(op.norm)) {
                                needVerify = true;
                                break;
                            }
                        }
                    }
                    if (needVerify) {
                        long delay = hadThrow && !sentAny ? DISCONNECT_RETRY_DELAY_MS : DISCONNECT_VERIFY_DELAY_MS;
                        if (!hadThrow && disconnectFailureCount == 0 && !disconnectSerialized) {
                            delay = DISCONNECT_FIRST_VERIFY_DELAY_MS;
                            for (int i = 0; i < ops.size(); i++) {
                                PendingServiceOp op = (PendingServiceOp) ops.get(i);
                                String key = op.norm + ":" + op.bit;
                                Long sent = (Long) lastDisconnectMs.get(key);
                                if (sent != null) {
                                    lastDisconnectMs.put(key,
                                        new Long(sent.longValue() - DISCONNECT_THROTTLE_MS + delay - 100L));
                                }
                            }
                        }
                        scheduleDisconnectTaskLocked(dsi, delay, false);
                    }
                }
            }
        }
    }

    private static final class GuardListener implements DSIBluetoothListener {
        private final DSIBluetooth dsi;
        GuardListener(DSIBluetooth dsi) { this.dsi = dsi; }

        public void updateTrustedDevices(TrustedDevice[] devices, int validFlag) {
            handleTrustedDevices(this.dsi, devices, validFlag, System.currentTimeMillis());
        }
        public void updateIncomingServiceRequest(RequestIncomingService req, int validFlag) {
            handleIncomingServiceRequest(this.dsi, req, validFlag, System.currentTimeMillis());
        }
        public void asyncException(int errorCode, String errorMsg, int requestType) {}
        public void responseAbortConnectService(int result) {}
        public void responseAbortInquiry(int result) {}
        public void responseAcceptIncomingServiceRequest(int result) {}
        public void responseConnectService(String addr, String name, int svc, int inst, int result) {}
        public void responseConnectServiceToInstance(String addr, String name, int svc, int inst, int result) {}
        public void responseDisconnectService(String addr, int svc, int result) {
            handleDisconnectServiceResponse(this.dsi, addr, svc, result, System.currentTimeMillis());
        }
        public void responseGetServices(String addr, String name, int svcs, int result) {}
        public void responseInquiry(int result, int count) {}
        public void responsePasskeyResponse(String addr, String name, int result) {}
        public void responseRemoveAuthentication(String addr, String name, int result) {}
        public void responseRestoreFactorySettings(int result) {}
        public void responseSetA2DPUserSetting(int result) {}
        public void responseSetAccessibleMode(int result) {}
        public void responseSwitchBTState(int result) {}
        public void removeAuthenticationNoSupport(String addr, String name) {}
        public void updateAccessibleMode(int mode, boolean discoverable, int validFlag) {
            handleAccessibleMode(this.dsi, mode, discoverable, validFlag, System.currentTimeMillis());
        }
        public void updateBTState(int state, int validFlag) {
            handleBtState(this.dsi, state, validFlag, System.currentTimeMillis());
        }
        public void updateDiscoveredDevices(DiscoveredDevice dev, int validFlag) {}
        public void updateHUCandBTHSState(int state, int validFlag) {}
        public void updateMasterRoleRequestError(MasterRoleRequestStruct s, int validFlag) {}
        public void updatePasskeyState(PasskeyStateStruct s, int validFlag) {}
        public void updateReconnectIndicator(ReconnectInfo info, int validFlag) {}
        public void updateServiceRequestState(ServiceRequestStateStruct s, int validFlag) {}
        public void updateSupportedBTProfiles(int profiles, int validFlag) {}
        public void updateUserFriendlyName(String name, int validFlag) {}
        public void updateA2DPUserSetting(boolean enabled, int validFlag) {}
        public void updatePriorizedDeviceReconnect(boolean active, String addr, int validFlag) {}
        public void deviceDisonnectionInfo(String addr, String name, int reason) {}
        public void serviceRejectNoSupport(String addr, String name) {}
        public void responseReconnectSuspend(int result) {}
        public void responseSetPriorizedDeviceReconnect(int result) {}
    }

    private static final class PowerListener implements DSIPowerManagementListener {
        public void updatePowerManagementState(int state, int stateInfo, int validFlag) {
            handlePowerManagementState(state, validFlag, System.currentTimeMillis());
        }
        public void updatePowerManagementStateRight(int state, int stateInfo, int validFlag) {}
        public void updateBEMState(int state, int validFlag) {}
        public void updateTelMaxPopup(boolean show, int validFlag) {}
        public void updateTStandbyPopup(boolean show, int validFlag) {}
        public void updateClampSignal(ClampSignal clampSignal, int validFlag) {
            handleClampSignal(clampSignal, validFlag, System.currentTimeMillis());
        }
        public void updateRVCActive(boolean active, int validFlag) {}
        public void updateChildLockState(int state, int validFlag) {}
        public void updateLastOn(int time, int validFlag) {}
        public void updateSplashScreenAnimation(int anim, int validFlag) {}
        public void asyncException(int errorCode, String errorMsg, int requestType) {}
    }
}
