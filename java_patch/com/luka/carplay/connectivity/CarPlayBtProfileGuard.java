/*
 * Per-MAC CarPlay-Only Bluetooth Profile Guard.
 *
 * Tracks stock org.dsi.ifc.bluetooth.DSIBluetooth via a standalone OSGi
 * ServiceTracker (zero stock Bluetooth class shadowing).
 *
 * For phones previously authorized for Wireless CarPlay (last_used= / known=
 * in /mnt/persist/mhi2q-carplay/wireless_policy.conf):
 *   - Immediately rejects/disconnects A2DP/AVRCP, PBAP (ADRDL), MAP/MAP2,
 *     SIMAP, and HEADSET profiles so stock BT audio never steals focus or
 *     races Wireless CarPlay.
 *   - Protects next-morning Bluetooth ACL wake-up while acting as an OEM BT-stub
 *     (zero BT profiles, including HFP, even when CarPlay is not active):
 *       * Once iAP2 RFCOMM ch 3 opens (/tmp/carplay_rfcomm_active), btstack's
 *         graft holds a Blue SDK CMGR ACL reference (CMGR_CreateDataLink), so
 *         HFP is disconnected immediately (~0.5-0.8 s) WITHOUT dropping the ACL.
 *       * If RFCOMM does not open within 2.5 s (e.g. CarPlay inactive/off), HFP
 *         is still disconnected and immediate retries are rejected for 30 s so
 *         a CarPlay-registered phone stays strictly without HFP/A2DP/PBAP.
 *   - Unblocks Bluetooth completely (never blocks) for:
 *       * non-CarPlay phones (passengers, work phones not in known=/last_used=)
 *       * phones in denied=
 *       * phones written to /tmp/carplay_bt_fallback by the daemon (ONLY on
 *         explicit iOS 0x4300 refusal or 3x15s Wi-Fi connect failure while BT
 *         RFCOMM is alive — never when a phone dies or leaves the car)
 *       * whenever Wireless CarPlay or "CarPlay-Only Bluetooth" is turned OFF.
 *
 * Java 1.4 / Foundation 1.1 compatible (no generics, no autoboxing).
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.connectivity;

import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.framework.Log;
import de.audi.atip.base.IFrameworkAccess;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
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
import org.osgi.framework.BundleContext;
import org.osgi.framework.ServiceReference;
import org.osgi.util.tracker.ServiceTracker;
import org.osgi.util.tracker.ServiceTrackerCustomizer;

public final class CarPlayBtProfileGuard {
    private static final String TAG = "CarPlayBtGuard";

    public static final String DEFAULT_POLICY_PATH = "/mnt/persist/mhi2q-carplay/wireless_policy.conf";
    public static final String DEFAULT_SETTINGS_PATH = "/tmp/carplay_settings";
    public static final String DEFAULT_FALLBACK_PATH = "/tmp/carplay_bt_fallback";
    public static final String DEFAULT_RFCOMM_PATH = "/tmp/carplay_rfcomm_active";
    public static final String DEFAULT_READY_PATH = "/tmp/carplay_wireless_ready";
    public static final String DEFAULT_BT_WAKE_PATH = "/tmp/carplay_bt_wake";

    public static final long HFP_BOOTSTRAP_GRACE_MS = 2500L;
    public static final long HFP_GRACE_REARM_MS = 30000L;
    public static final long DISCONNECT_THROTTLE_MS = 3000L;
    public static final long BT_WAKE_THROTTLE_MS = 15000L;

    private static final int[] WATCHED_ATTRS = new int[]{
        DSIBluetooth.ATTR_TRUSTEDDEVICES,
        DSIBluetooth.ATTR_INCOMINGSERVICEREQUEST
    };

    private static final int[] IMMEDIATE_BITS = new int[]{
        DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SINK,
        DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE,
        DSIBluetooth.SERVICETYPE_ADRDL,
        DSIBluetooth.SERVICETYPE_MAP,
        DSIBluetooth.SERVICETYPE_MAP2,
        DSIBluetooth.SERVICETYPE_TELEPHONY_SIMAP,
        DSIBluetooth.SERVICETYPE_TELEPHONY_HEADSET
    };

    private static final int IMMEDIATE_BLOCK_MASK =
        DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SINK
        | DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE
        | DSIBluetooth.SERVICETYPE_ADRDL
        | DSIBluetooth.SERVICETYPE_MAP
        | DSIBluetooth.SERVICETYPE_MAP2
        | DSIBluetooth.SERVICETYPE_TELEPHONY_SIMAP
        | DSIBluetooth.SERVICETYPE_TELEPHONY_HEADSET;

    private static final int[] HFP_BITS = new int[]{
        DSIBluetooth.SERVICETYPE_TELEPHONY_HFP,
        DSIBluetooth.SERVICETYPE_TELEPHONY_HFP_HF
    };

    private static final int HFP_MASK =
        DSIBluetooth.SERVICETYPE_TELEPHONY_HFP
        | DSIBluetooth.SERVICETYPE_TELEPHONY_HFP_HF;

    private static final Object LOCK = new Object();
    private static ServiceTracker tracker;
    private static DSIBluetooth activeDsi;
    private static DSIBluetoothListener activeListener;
    private static TrustedDevice[] cachedDevices;

    private static String policyPath = DEFAULT_POLICY_PATH;
    private static String settingsPath = DEFAULT_SETTINGS_PATH;
    private static String fallbackPath = DEFAULT_FALLBACK_PATH;
    private static String rfcommPath = DEFAULT_RFCOMM_PATH;
    private static String readyPath = DEFAULT_READY_PATH;
    private static String btWakePath = DEFAULT_BT_WAKE_PATH;
    private static long lastBtWakeMs = 0L;

    private static long policyMtime = Long.MIN_VALUE;
    private static long settingsMtime = Long.MIN_VALUE;
    private static long fallbackMtime = Long.MIN_VALUE;
    private static long rfcommMtime = Long.MIN_VALUE;
    private static long readyMtime = Long.MIN_VALUE;
    private static boolean wirelessDaemonReady = false;
    private static boolean requireReadyFile = true;

    private static boolean policyWirelessEnabled = true;
    private static boolean policyBtGuardEnabled = true;
    private static boolean settingsHasWireless = false;
    private static boolean settingsWirelessEnabled = true;
    private static boolean settingsHasBtGuard = false;
    private static boolean settingsBtGuardEnabled = true;

    private static final Set knownMacs = new HashSet();
    private static final Set deniedMacs = new HashSet();
    private static final Set fallbackMacs = new HashSet();
    private static volatile String rfcommActiveMac = null;

    private static final Map lastDisconnectMs = new HashMap();
    private static final Map hfpFirstSeenMs = new HashMap();
    private static Timer graceTimer;
    private static TimerTask pendingRecheckTask;
    private static long nextRecheckAtMs = 0L;
    private static volatile int carPlayActiveOverride = -1; /* -1 = use CarPlayApp.isActive(), 0/1 = test */

    private CarPlayBtProfileGuard() {}

    /** Package/test seam to override CarPlay active state in host unit tests. */
    public static void setCarPlayActiveForTest(int state) {
        carPlayActiveOverride = state;
    }

    private static boolean isCarPlaySessionActive() {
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
            lastBtWakeMs = 0L;
            policyMtime = Long.MIN_VALUE;
            settingsMtime = Long.MIN_VALUE;
            fallbackMtime = Long.MIN_VALUE;
            rfcommMtime = Long.MIN_VALUE;
            readyMtime = Long.MIN_VALUE;
            requireReadyFile = (ready != null);
            wirelessDaemonReady = !requireReadyFile;
            nextRecheckAtMs = 0L;
            pendingRecheckTask = null;
            policyWirelessEnabled = true;
            policyBtGuardEnabled = true;
            settingsHasWireless = false;
            settingsWirelessEnabled = true;
            settingsHasBtGuard = false;
            settingsBtGuardEnabled = true;
            knownMacs.clear();
            deniedMacs.clear();
            fallbackMacs.clear();
            rfcommActiveMac = null;
            lastDisconnectMs.clear();
            hfpFirstSeenMs.clear();
            cachedDevices = null;
            carPlayActiveOverride = -1;
        }
    }

    /** Start tracking org.dsi.ifc.bluetooth.DSIBluetooth from HMI boot. Idempotent. */
    public static void start(IFrameworkAccess fw) {
        if (fw == null) return;
        try {
            final BundleContext bc = fw.getBundleCxt();
            if (bc == null) return;
            synchronized (LOCK) {
                if (tracker != null) return;
                tracker = new ServiceTracker(bc, DSIBluetooth.class.getName(), new ServiceTrackerCustomizer() {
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
                tracker.open();
            }
            Log.i(TAG, "DSIBluetooth profile guard tracker started");
        } catch (Throwable t) {
            Log.w(TAG, "start failed: " + t);
        }
    }

    public static void stop() {
        ServiceTracker t;
        synchronized (LOCK) {
            t = tracker;
            tracker = null;
            detachDsiLocked(activeDsi);
        }
        if (t != null) {
            try { t.close(); } catch (Throwable x) { /* ignore */ }
        }
    }

    /** Called by CarPlaySettingsUi whenever Wireless CarPlay or BT Guard toggles change. */
    public static void onSettingsChanged() {
        DSIBluetooth dsi;
        TrustedDevice[] devices;
        synchronized (LOCK) {
            settingsMtime = Long.MIN_VALUE;
            policyMtime = Long.MIN_VALUE;
            dsi = activeDsi;
            devices = cachedDevices;
        }
        if (dsi != null && devices != null) {
            handleTrustedDevices(dsi, devices, 1, System.currentTimeMillis());
        }
    }

    /** Called by CarPlayApp as soon as a CarPlay session activates so HFP (held only as
     *  the Blue SDK BT ACL anchor during RFCOMM bootstrap) is disconnected immediately. */
    public static void onCarPlayActivated() {
        DSIBluetooth dsi;
        TrustedDevice[] devices;
        synchronized (LOCK) {
            policyMtime = Long.MIN_VALUE;
            lastDisconnectMs.clear();
            dsi = activeDsi;
            devices = cachedDevices;
        }
        if (dsi != null && devices != null) {
            handleTrustedDevices(dsi, devices, 1, System.currentTimeMillis());
        }
    }

    private static void attachDsi(final DSIBluetooth dsi) {
        synchronized (LOCK) {
            if (activeDsi == dsi) return;
            detachDsiLocked(activeDsi);
            DSIBluetoothListener listener = new GuardListener(dsi);
            activeDsi = dsi;
            activeListener = listener;
            try {
                dsi.setNotification(WATCHED_ATTRS, listener);
                Log.i(TAG, "attached to DSIBluetooth");
            } catch (Throwable t) {
                Log.w(TAG, "DSIBluetooth setNotification failed: " + t);
            }
        }
    }

    private static void detachDsi(DSIBluetooth dsi) {
        synchronized (LOCK) {
            if (activeDsi == dsi) {
                detachDsiLocked(dsi);
            }
        }
    }

    private static void detachDsiLocked(DSIBluetooth dsi) {
        if (dsi != null && activeListener != null) {
            try { dsi.clearNotification(WATCHED_ATTRS, activeListener); } catch (Throwable t) { /* ignore */ }
        }
        activeDsi = null;
        activeListener = null;
        cachedDevices = null;
        nextRecheckAtMs = 0L;
        if (pendingRecheckTask != null) {
            try { pendingRecheckTask.cancel(); } catch (Throwable t) { /* ignore */ }
            pendingRecheckTask = null;
        }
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

    /** Normalize a conventional Bluetooth MAC string ("aa:bb:cc:dd:ee:ff" -> "AA:BB:CC:DD:EE:FF"). */
    public static String normalizeCanonicalMac(String mac) {
        if (mac == null) return null;
        String s = mac.trim();
        if (!isValidMacSyntax(s)) return null;
        String out = s.toUpperCase();
        if ("00:00:00:00:00:00".equals(out) || "FF:FF:FF:FF:FF:FF".equals(out)) return null;
        return out;
    }

    private static boolean isValidMacSyntax(String s) {
        if (s == null || s.length() != 17) return false;
        for (int i = 0; i < 17; i++) {
            char c = s.charAt(i);
            if ((i % 3) == 2) {
                if (c != ':') return false;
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
            policyBtGuardEnabled = true;
            knownMacs.clear();
            deniedMacs.clear();
            if (pm != -1L) {
                String text = readSmallFile(policyPath);
                if (text != null) parsePolicyLocked(text);
            }
        }

        long sm = fileStamp(settingsPath);
        if (sm != settingsMtime) {
            settingsMtime = sm;
            settingsHasWireless = false;
            settingsWirelessEnabled = true;
            settingsHasBtGuard = false;
            settingsBtGuardEnabled = true;
            if (sm != -1L) {
                String text = readSmallFile(settingsPath);
                if (text != null) parseSettingsLocked(text);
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
                /* Reset per-MAC HFP grace timestamps on daemon ready edge so a quick
                 * daemon restart never expires against a pre-restart timestamp. */
                if (!wasReady && wirelessDaemonReady) {
                    hfpFirstSeenMs.clear();
                }
            }
        }
    }

    private static String firstLine(String text) {
        int nl = text.indexOf('\n');
        String line = nl >= 0 ? text.substring(0, nl) : text;
        return line.trim();
    }

    private static void parsePolicyLocked(String text) {
        int start = 0;
        int len = text.length();
        while (start < len) {
            int nl = text.indexOf('\n', start);
            String line = (nl >= 0 ? text.substring(start, nl) : text.substring(start)).trim();
            start = nl >= 0 ? nl + 1 : len;
            if (line.length() == 0) continue;
            if (line.startsWith("wireless=")) {
                policyWirelessEnabled = !"0".equals(line.substring(9).trim());
            } else if (line.startsWith("bt_guard=")) {
                policyBtGuardEnabled = !"0".equals(line.substring(9).trim());
            } else if (line.startsWith("last_used=")) {
                String mac = normalizeSdkPeerKey(line.substring(10));
                if (mac != null) knownMacs.add(mac);
            } else if (line.startsWith("known=")) {
                String mac = normalizeSdkPeerKey(line.substring(6));
                if (mac != null) knownMacs.add(mac);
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
            } else if (line.startsWith("bt_carplay_guard=")) {
                settingsHasBtGuard = true;
                settingsBtGuardEnabled = !"0".equals(line.substring(17).trim());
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
            boolean wirelessOn = settingsHasWireless ? settingsWirelessEnabled : policyWirelessEnabled;
            boolean guardOn = settingsHasBtGuard ? settingsBtGuardEnabled : policyBtGuardEnabled;
            if (!wirelessOn || !guardOn) return false;
            if (!knownMacs.contains(norm)) return false;
            if (deniedMacs.contains(norm)) return false;
            if (fallbackMacs.contains(norm)) return false;
            return true;
        }
    }

    private static boolean isRfcommActiveLocked(String normMac) {
        return normMac != null && normMac.equals(rfcommActiveMac);
    }

    private static boolean hfpGraceElapsedLocked(String normMac, long nowMs) {
        /* Never start or burn the 2.5 s HFP bootstrap grace window before wireless-daemon
         * and uap0 are ready at early ignition boot (prevents losing the morning BT wake). */
        if (!wirelessDaemonReady) {
            return false;
        }
        Long first = (Long) hfpFirstSeenMs.get(normMac);
        if (first == null || nowMs < first.longValue() || (nowMs - first.longValue()) > HFP_GRACE_REARM_MS) {
            hfpFirstSeenMs.put(normMac, new Long(nowMs));
            return false;
        }
        return (nowMs - first.longValue()) >= HFP_BOOTSTRAP_GRACE_MS;
    }

    private static void scheduleRecheckLocked(final DSIBluetooth dsi, long delayMs) {
        if (dsi == null || dsi != activeDsi) return;
        long now = System.currentTimeMillis();
        long target = now + delayMs;
        /* Deduplicate pending timer callbacks so timers never multiply recursively. */
        if (pendingRecheckTask != null && nextRecheckAtMs > now && nextRecheckAtMs <= target) return;
        if (pendingRecheckTask != null) {
            try { pendingRecheckTask.cancel(); } catch (Throwable t) { /* ignore */ }
            pendingRecheckTask = null;
        }
        nextRecheckAtMs = target;
        try {
            if (graceTimer == null) {
                graceTimer = new Timer(true);
            }
            final TimerTask task = new TimerTask() {
                public void run() {
                    TrustedDevice[] devs;
                    DSIBluetooth cur;
                    synchronized (LOCK) {
                        if (pendingRecheckTask == this) {
                            nextRecheckAtMs = 0L;
                            pendingRecheckTask = null;
                        }
                        cur = activeDsi;
                        devs = cachedDevices;
                        rfcommMtime = Long.MIN_VALUE;
                        readyMtime = Long.MIN_VALUE;
                    }
                    if (cur == dsi && devs != null) {
                        handleTrustedDevices(cur, devs, 1, System.currentTimeMillis());
                    }
                }
            };
            pendingRecheckTask = task;
            graceTimer.schedule(task, delayMs);
        } catch (Throwable t) {
            nextRecheckAtMs = 0L;
            pendingRecheckTask = null;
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
            refreshLocked();
            if (!isBlockedDeviceLocked(norm)) return;
            if ((svc & IMMEDIATE_BLOCK_MASK) != 0) {
                blockNow = true;
            } else if ((svc & HFP_MASK) != 0) {
                /* btstack graft holds Blue SDK CMGR ACL refcount once RFCOMM ch 3
                 * opens, so HFP can be rejected immediately on RFCOMM active, CarPlay
                 * active, or once the 2.5 s bootstrap window has elapsed (OEM BT-stub). */
                if (isCarPlaySessionActive()
                        || isRfcommActiveLocked(norm)
                        || hfpGraceElapsedLocked(norm, nowMs)) {
                    blockNow = true;
                } else {
                    scheduleRecheckLocked(dsi, wirelessDaemonReady ? 800L : 2000L);
                }
            }
        }
        if (blockNow) {
            try {
                dsi.requestAcceptIncomingServiceRequest(rawAddr, svc, false);
                Log.i(TAG, "rejected incoming BT service type=" + svc + " for CarPlay peer " + norm);
            } catch (Throwable t) {
                Log.w(TAG, "requestAcceptIncomingServiceRequest failed: " + t);
            }
        }
    }

    /** Public/testable handler for ATTR_TRUSTEDDEVICES. */
    public static void handleTrustedDevices(DSIBluetooth dsi, TrustedDevice[] devices,
                                            int validFlag, long nowMs) {
        if (dsi == null || devices == null || validFlag != 1) return;
        boolean cpActive = isCarPlaySessionActive();
        synchronized (LOCK) {
            cachedDevices = devices;
            refreshLocked();
            for (int i = 0; i < devices.length; i++) {
                TrustedDevice d = devices[i];
                if (d == null) continue;
                String rawAddr = d.getDeviceAddress();
                String norm = normalizeCanonicalMac(rawAddr);
                if (norm == null) continue;
                if (!isBlockedDeviceLocked(norm)) {
                    hfpFirstSeenMs.remove(norm);
                    continue;
                }
                int active = d.getActiveServiceTypes();
                /* Signal wireless-daemon whenever a known CarPlay phone appears on BT
                 * without an active CarPlay/RFCOMM session (e.g. cold boot where iPhone
                 * reconnected A2DP before HMI started and daemon's initial probes slept). */
                if (active != 0 && !cpActive && !isRfcommActiveLocked(norm) && wirelessDaemonReady) {
                    signalBtWakeLocked(norm, nowMs);
                }
                /* Always block A2DP/AVRCP, PBAP (contacts), MAP, SIMAP, HEADSET immediately
                 * so a CarPlay-paired phone never syncs contacts or steals BT media. */
                int imm = active & IMMEDIATE_BLOCK_MASK;
                if (imm != 0) {
                    for (int b = 0; b < IMMEDIATE_BITS.length; b++) {
                        int bit = IMMEDIATE_BITS[b];
                        if ((imm & bit) != 0 && shouldSendDisconnectLocked(norm, bit, nowMs)) {
                            disconnectQuietly(dsi, rawAddr, norm, bit);
                        }
                    }
                }
                /* HFP OEM-stub policy:
                 * - Disconnect immediately once RFCOMM ch 3 is active (btstack graft holds
                 *   CMGR ACL refcount) or CarPlay is active.
                 * - Otherwise allow at most 2.5 s for iPhone SDP -> RFCOMM ch 3, then cut HFP
                 *   so the phone stays strictly without BT profiles even when CarPlay is off. */
                int hfp = active & HFP_MASK;
                if (hfp != 0) {
                    boolean canDropHfp = cpActive
                        || isRfcommActiveLocked(norm)
                        || hfpGraceElapsedLocked(norm, nowMs);
                    if (canDropHfp) {
                        for (int b = 0; b < HFP_BITS.length; b++) {
                            int bit = HFP_BITS[b];
                            if ((hfp & bit) != 0 && shouldSendDisconnectLocked(norm, bit, nowMs)) {
                                disconnectQuietly(dsi, rawAddr, norm, bit);
                            }
                        }
                    } else {
                        scheduleRecheckLocked(dsi, 800L);
                        scheduleRecheckLocked(dsi, HFP_BOOTSTRAP_GRACE_MS + 150L);
                    }
                }
            }
            pruneStaleEntriesLocked(nowMs);
        }
    }

    private static boolean isBlockedDeviceLocked(String norm) {
        boolean wirelessOn = settingsHasWireless ? settingsWirelessEnabled : policyWirelessEnabled;
        boolean guardOn = settingsHasBtGuard ? settingsBtGuardEnabled : policyBtGuardEnabled;
        if (!wirelessOn || !guardOn) return false;
        if (!knownMacs.contains(norm)) return false;
        if (deniedMacs.contains(norm)) return false;
        if (fallbackMacs.contains(norm)) return false;
        return true;
    }

    private static boolean shouldSendDisconnectLocked(String norm, int serviceBit, long nowMs) {
        String key = norm + ":" + serviceBit;
        Long prev = (Long) lastDisconnectMs.get(key);
        if (prev != null && (nowMs - prev.longValue()) < DISCONNECT_THROTTLE_MS) {
            return false;
        }
        lastDisconnectMs.put(key, new Long(nowMs));
        return true;
    }

    private static void pruneStaleEntriesLocked(long nowMs) {
        if (lastDisconnectMs.size() <= 32) return;
        Iterator it = lastDisconnectMs.entrySet().iterator();
        while (it.hasNext()) {
            Map.Entry e = (Map.Entry) it.next();
            Long ts = (Long) e.getValue();
            if (ts == null || (nowMs - ts.longValue()) > 60000L) {
                it.remove();
            }
        }
    }

    private static void signalBtWakeLocked(String norm, long nowMs) {
        if (btWakePath == null) return;
        if (lastBtWakeMs != 0L && nowMs >= lastBtWakeMs && (nowMs - lastBtWakeMs) < BT_WAKE_THROTTLE_MS) {
            return;
        }
        lastBtWakeMs = nowMs;
        FileOutputStream out = null;
        try {
            out = new FileOutputStream(btWakePath);
            String payload = norm + " " + nowMs + "\n";
            out.write(payload.getBytes("ISO-8859-1"));
            out.flush();
            Log.i(TAG, "signaled wireless-daemon BT wake for CarPlay peer " + norm);
        } catch (Throwable t) {
            /* best-effort */
        } finally {
            try { if (out != null) out.close(); } catch (Throwable t) { /* ignore */ }
        }
    }

    private static void disconnectQuietly(DSIBluetooth dsi, String rawAddr, String norm, int bit) {
        try {
            dsi.requestDisconnectService(rawAddr, bit);
            Log.i(TAG, "disconnected BT service type=" + bit + " for CarPlay peer " + norm);
        } catch (Throwable t) {
            Log.w(TAG, "requestDisconnectService failed: " + t);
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
        public void responseDisconnectService(String addr, int svc, int result) {}
        public void responseGetServices(String addr, String name, int svcs, int result) {}
        public void responseInquiry(int result, int count) {}
        public void responsePasskeyResponse(String addr, String name, int result) {}
        public void responseRemoveAuthentication(String addr, String name, int result) {}
        public void responseRestoreFactorySettings(int result) {}
        public void responseSetA2DPUserSetting(int result) {}
        public void responseSetAccessibleMode(int result) {}
        public void responseSwitchBTState(int result) {}
        public void removeAuthenticationNoSupport(String addr, String name) {}
        public void updateAccessibleMode(int mode, boolean discoverable, int validFlag) {}
        public void updateBTState(int state, int validFlag) {}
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
}
