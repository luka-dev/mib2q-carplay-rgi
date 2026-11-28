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
import org.osgi.framework.BundleContext;
import org.osgi.framework.ServiceReference;
import org.osgi.util.tracker.ServiceTracker;
import org.osgi.util.tracker.ServiceTrackerCustomizer;

public final class CarPlayBtProfileGuard {
    private static final String TAG = "CarPlayBtGuard";

    public static final String DEFAULT_POLICY_PATH = "/mnt/persist/carplay/wireless_policy.conf";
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

    private static final Map lastDisconnectMs = new HashMap();
    private static final Map hfpFirstSeenMs = new HashMap();
    private static final Map disconnectedProfiles = new HashMap();
    private static final Map disconnectedRawAddr = new HashMap();
    private static final Map disconnectedRole = new HashMap();
    private static Timer graceTimer;
    private static TimerTask pendingRecheckTask;
    private static TimerTask pendingRestoreTask;
    private static long nextRecheckAtMs = 0L;
    private static final long RESTORE_DEBOUNCE_MS = 2000L;
    private static volatile int carPlayActiveOverride = -1; /* -1 = use CarPlayApp.isActive(), 0/1 = test */

    private CarPlayBtProfileGuard() {}

    /** Package/test seam to override CarPlay active state in host unit tests. */
    public static void setCarPlayActiveForTest(int state) {
        carPlayActiveOverride = state;
    }

    private static boolean isCarPlaySessionActive() {
        int ov = carPlayActiveOverride;
        if (ov >= 0) return ov != 0;
        return CarPlayApp.isWirelessEstablished();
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
            hfpFirstSeenMs.clear();
            disconnectedProfiles.clear();
            disconnectedRawAddr.clear();
            disconnectedRole.clear();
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
        List restoreOps = null;
        synchronized (LOCK) {
            if (pendingRestoreTask != null) {
                try { pendingRestoreTask.cancel(); } catch (Throwable t) { /* ignore */ }
                pendingRestoreTask = null;
            }
            policyMtime = Long.MIN_VALUE;
            rfcommMtime = Long.MIN_VALUE;
            lastDisconnectMs.clear();
            dsi = activeDsi;
            devices = cachedDevices;
            if (dsi != null && !disconnectedProfiles.isEmpty()) {
                restoreOps = new ArrayList();
                collectRestoreOpsLocked(false, restoreOps);
            }
        }
        executeRestoreOps(dsi, restoreOps);
        if (dsi != null && devices != null) {
            handleTrustedDevices(dsi, devices, 1, System.currentTimeMillis());
        }
    }

    /** Called by CarPlayApp after CarPlay deactivates so profiles we disconnected for
     *  the CarPlay session are restored cleanly after a short debounce. */
    public static void onCarPlayDeactivated() {
        synchronized (LOCK) {
            scheduleRestoreLocked();
        }
    }

    private static void scheduleRestoreLocked() {
        if (disconnectedProfiles.isEmpty() || activeDsi == null) return;
        final DSIBluetooth dsi = activeDsi;
        if (pendingRestoreTask != null) {
            try { pendingRestoreTask.cancel(); } catch (Throwable t) { /* ignore */ }
            pendingRestoreTask = null;
        }
        try {
            if (graceTimer == null) graceTimer = new Timer(true);
            final TimerTask task = new TimerTask() {
                public void run() {
                    List restoreOps = null;
                    synchronized (LOCK) {
                        if (pendingRestoreTask == this) pendingRestoreTask = null;
                        if (activeDsi != dsi) return;
                        if (!disconnectedProfiles.isEmpty()) {
                            restoreOps = new ArrayList();
                            collectRestoreOpsLocked(!isCarPlaySessionActive(), restoreOps);
                        }
                    }
                    executeRestoreOps(dsi, restoreOps);
                }
            };
            pendingRestoreTask = task;
            graceTimer.schedule(task, RESTORE_DEBOUNCE_MS);
        } catch (Throwable t) {
            pendingRestoreTask = null;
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

    private static void collectRestoreOpsLocked(boolean restoreAll, List out) {
        if (disconnectedProfiles.isEmpty()) return;
        refreshLocked();
        Iterator it = disconnectedProfiles.entrySet().iterator();
        while (it.hasNext()) {
            Map.Entry e = (Map.Entry) it.next();
            String norm = (String) e.getKey();
            Integer maskObj = (Integer) e.getValue();
            if (!restoreAll && norm != null && isActiveCarPlayPeerLocked(norm)) {
                continue;
            }
            String rawAddr = (String) disconnectedRawAddr.get(norm);
            Integer roleObj = (Integer) disconnectedRole.get(norm);
            it.remove();
            if (norm != null) {
                disconnectedRawAddr.remove(norm);
                disconnectedRole.remove(norm);
            }
            if (norm == null || maskObj == null || rawAddr == null || deniedMacs.contains(norm)) continue;
            int mask = maskObj.intValue();
            int role = roleObj != null ? roleObj.intValue() : DSIBluetooth.DEVICEROLE_PRIO;
            for (int b = 0; b < ALL_BLOCKED_BITS.length; b++) {
                int bit = ALL_BLOCKED_BITS[b];
                if ((mask & bit) != 0) {
                    out.add(new PendingServiceOp(rawAddr, norm, bit, role));
                }
            }
        }
    }

    private static void executeRestoreOps(DSIBluetooth dsi, List ops) {
        if (dsi == null || ops == null || ops.isEmpty()) return;
        for (int i = 0; i < ops.size(); i++) {
            PendingServiceOp op = (PendingServiceOp) ops.get(i);
            try {
                dsi.requestConnectService(op.rawAddr, op.bit, op.role);
                Log.i(TAG, "restored BT service type=" + op.bit + " for former CarPlay peer " + op.norm);
            } catch (Throwable t) {
                Log.w(TAG, "requestConnectService failed: " + t);
            }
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
        if (pendingRestoreTask != null) {
            try { pendingRestoreTask.cancel(); } catch (Throwable t) { /* ignore */ }
            pendingRestoreTask = null;
        }
        disconnectedProfiles.clear();
        disconnectedRawAddr.clear();
        disconnectedRole.clear();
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
            knownMacs.clear();
            deniedMacs.clear();
            lastUsedMac = null;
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

    private static final int ALL_BLOCKED_MASK = IMMEDIATE_BLOCK_MASK | HFP_MASK;

    /** Public/testable handler for ATTR_INCOMINGSERVICEREQUEST. */
    public static void handleIncomingServiceRequest(DSIBluetooth dsi, RequestIncomingService req,
                                                    int validFlag, long nowMs) {
        if (dsi == null || req == null || validFlag != 1) return;
        String rawAddr = req.getBtDeviceAddress();
        String norm = normalizeCanonicalMac(rawAddr);
        if (norm == null) return;
        int svc = req.getBtServiceType();
        if (!isCarPlaySessionActive()) return;
        boolean blockNow = false;
        synchronized (LOCK) {
            refreshLocked();
            if (!isActiveCarPlayPeerLocked(norm)) return;
            if ((svc & ALL_BLOCKED_MASK) != 0) {
                blockNow = true;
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
        List restoreOps = null;
        List disconnectOps = null;
        synchronized (LOCK) {
            cachedDevices = devices;
            refreshLocked();
            if (cpActive && !disconnectedProfiles.isEmpty()) {
                restoreOps = new ArrayList();
                collectRestoreOpsLocked(false, restoreOps);
            }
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
                 * reconnected before HMI started and daemon's initial probes slept). */
                if (active != 0 && !cpActive && !isRfcommActiveLocked(norm) && wirelessDaemonReady) {
                    signalBtWakeLocked(norm, nowMs);
                }
                /* Never disconnect A2DP/HFP/PBAP before CarPlay is actually active:
                 * cutting the last BT profile drops the Blue SDK ACL before iOS can
                 * open RFCOMM ch 4 (and breaks BT audio if CarPlay isn't running).
                 * While active, only disconnect the active CarPlay peer (not a
                 * passenger's previously paired phone in known=). */
                if (!cpActive || !isActiveCarPlayPeerLocked(norm)) {
                    continue;
                }
                int toDrop = active & ALL_BLOCKED_MASK;
                if (toDrop != 0) {
                    int role = d.getDeviceRole();
                    for (int b = 0; b < ALL_BLOCKED_BITS.length; b++) {
                        int bit = ALL_BLOCKED_BITS[b];
                        if ((toDrop & bit) != 0 && shouldSendDisconnectLocked(norm, bit, nowMs)) {
                            if (disconnectOps == null) disconnectOps = new ArrayList();
                            disconnectOps.add(new PendingServiceOp(rawAddr, norm, bit, role));
                        }
                    }
                }
            }
            pruneStaleEntriesLocked(nowMs);
        }
        executeRestoreOps(dsi, restoreOps);
        executeDisconnectOps(dsi, disconnectOps);
    }

    private static String resolveActiveSessionMacLocked() {
        if (carPlayActiveOverride >= 0) return null;
        String addr = CarPlayApp.activeWirelessDeviceAddress();
        if (addr == null) return null;
        String trimmed = addr.trim();
        if (trimmed.length() == 0) return null;
        String mapped = (String) addressToMac.get(trimmed.toLowerCase());
        if (mapped != null) return mapped;
        String fromSdk = normalizeSdkPeerKey(trimmed);
        if (fromSdk != null) return fromSdk;
        return normalizeCanonicalMac(trimmed);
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

    private static void executeDisconnectOps(DSIBluetooth dsi, List ops) {
        if (dsi == null || ops == null || ops.isEmpty()) return;
        for (int i = 0; i < ops.size(); i++) {
            PendingServiceOp op = (PendingServiceOp) ops.get(i);
            synchronized (LOCK) {
                if (activeDsi != null && activeDsi != dsi) return;
                if (!isCarPlaySessionActive() || !isActiveCarPlayPeerLocked(op.norm)) continue;
            }
            try {
                dsi.requestDisconnectService(op.rawAddr, op.bit);
            } catch (Throwable t) {
                Log.w(TAG, "requestDisconnectService failed: " + t);
                continue;
            }
            List lateRestoreOps = null;
            synchronized (LOCK) {
                if (activeDsi != null && activeDsi != dsi) return;
                Integer prev = (Integer) disconnectedProfiles.get(op.norm);
                int nextMask = (prev != null ? prev.intValue() : 0) | op.bit;
                disconnectedProfiles.put(op.norm, new Integer(nextMask));
                disconnectedRawAddr.put(op.norm, op.rawAddr);
                disconnectedRole.put(op.norm, new Integer(op.role));
                if (!isCarPlaySessionActive()) {
                    /* Heal race where onCarPlayDeactivated() returned early while
                     * disconnectedProfiles was still empty before this disconnect completed. */
                    if (activeDsi == dsi) scheduleRestoreLocked();
                } else if (!isActiveCarPlayPeerLocked(op.norm)) {
                    /* Peer switched mid-disconnect: immediately restore the former peer. */
                    lateRestoreOps = new ArrayList();
                    collectRestoreOpsLocked(false, lateRestoreOps);
                }
            }
            Log.i(TAG, "disconnected BT service type=" + op.bit + " for CarPlay peer " + op.norm);
            executeRestoreOps(dsi, lateRestoreOps);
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
