package com.luka.carplay.core;

import com.luka.carplay.connectivity.CarPlayBtProfileGuard;
import com.luka.carplay.connectivity.CarPlaySettingsServer;
import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.framework.Log;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.InputStreamReader;
import java.lang.ref.WeakReference;
import java.util.ArrayList;
import java.util.Hashtable;
import de.audi.app.terminalmode.IContext;
import de.audi.app.terminalmode.device.TMDevice;
import de.audi.app.terminalmode.device.TMDeviceID;
import de.audi.atip.interapp.terminalmode.DefaultTerminalModeUpdateListener;
import de.audi.atip.interapp.terminalmode.TerminalModeDevice;
import de.audi.app.terminalmode.device.TMDeviceControl;
import de.audi.app.terminalmode.dsi.carplay.CarplayDSILifecycleController;
import de.audi.atip.utils.generics.GIterator;
import de.audi.atip.utils.generics.GList;
import de.audi.atip.utils.statemachine.StateMachine;
import org.dsi.ifc.smartphoneintegration.Device;

/** Presentation, initial checkbox defaults, and USB CarPlay handover / charge-only policy.
 * SI owns identities, availability and connection methods. */
public final class TransportDevicePolicy {
    private static final String TAG = "TransportPolicy";
    /** Matches stock DeviceManager.getSmartphoneTypes: CARPLAY (2) | CARPLAYVERIFIED (4). */
    private static final int CARPLAY_MASK = 6;
    private static final int USB = 1;
    private static final int WLAN = 2;
    private static final int REMEMBER_CHOICE = 3200034;
    private static final String WIRELESS_ADDR_PREFIX = "bt:";
    private static final String POLICY_PATH = "/mnt/persist/carplay/wireless_policy.conf";
    private static final Hashtable transports = new Hashtable();
    private static volatile String policyPathOverride;
    private static String cachedPolicyPath;
    private static long cachedPolicyMtime = -1L;
    private static long cachedPolicyLen = -1L;
    private static Hashtable cachedKnown = new Hashtable();
    private static Hashtable cachedDenied = new Hashtable();
    private static Hashtable cachedAllWireless = new Hashtable();
    private static Hashtable cachedDigestToBtKey = new Hashtable();
    private static final Hashtable forgottenTombstones = new Hashtable();
    private static final long FORGOTTEN_TOMBSTONE_MS = 15000L;
    private static final int MAX_FORGOTTEN_TOMBSTONES = 64;
    private static volatile TMDevice activeDeviceForTest;
    private static volatile boolean activeDeviceTestOverride;

    // RFC 1321 MD5 constants for matching stock SI DataProxy::addUniqueID (0x16EEF4):
    // MD5(uint16_le(vid=0x05ac) || uint16_le(pid=0x0000) || ascii_key).
    // Self-contained Java 1.4 implementation avoids JCA provider assumptions on J9 Foundation 1.1.
    private static final int[] MD5_SHIFT = {
        7, 12, 17, 22,  7, 12, 17, 22,  7, 12, 17, 22,  7, 12, 17, 22,
        5,  9, 14, 20,  5,  9, 14, 20,  5,  9, 14, 20,  5,  9, 14, 20,
        4, 11, 16, 23,  4, 11, 16, 23,  4, 11, 16, 23,  4, 11, 16, 23,
        6, 10, 15, 21,  6, 10, 15, 21,  6, 10, 15, 21,  6, 10, 15, 21
    };
    private static final int[] MD5_K = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee,
        0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
        0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa,
        0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed,
        0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
        0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
        0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039,
        0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
        0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391
    };
    private static final char[] HEX = "0123456789abcdef".toCharArray();

    private TransportDevicePolicy() { }

    /** Test hook: redirect wireless_policy.conf lookup (null restores default persist path). */
    public static synchronized void setPolicyPathForTest(String path) {
        policyPathOverride = path;
        cachedPolicyPath = null;
        cachedPolicyMtime = -1L;
        cachedPolicyLen = -1L;
        cachedKnown = new Hashtable();
        cachedDenied = new Hashtable();
        cachedAllWireless = new Hashtable();
        cachedDigestToBtKey = new Hashtable();
        forgottenTombstones.clear();
        activeDeviceForTest = null;
        activeDeviceTestOverride = false;
    }

    public static synchronized void setActiveDeviceForTest(TMDevice device, boolean override) {
        activeDeviceForTest = device;
        activeDeviceTestOverride = override;
    }

    private static TMDevice activeDeviceForPolicy() {
        return activeDeviceTestOverride ? activeDeviceForTest : CarPlayApp.activeDevice();
    }

    private static String normalizePhoneName(String name) {
        if (name == null) return "";
        String t = name.trim();
        if (t.length() == 0) return "";
        StringBuffer sb = new StringBuffer(t.length());
        boolean prevSpace = false;
        for (int i = 0; i < t.length(); i++) {
            char c = t.charAt(i);
            if (c == '\u2018' || c == '\u2019') c = '\'';
            if (Character.isWhitespace(c)) {
                if (!prevSpace) { sb.append(' '); prevSpace = true; }
            } else {
                sb.append(Character.toLowerCase(c));
                prevSpace = false;
            }
        }
        return sb.toString();
    }

    private static boolean isGenericPhoneName(String norm) {
        return norm.length() == 0 || "iphone".equals(norm)
            || "apple iphone".equals(norm) || "apple inc.-iphone".equals(norm);
    }

    private static boolean samePhoneName(String a, String b) {
        String na = normalizePhoneName(a);
        String nb = normalizePhoneName(b);
        return !isGenericPhoneName(na) && na.equals(nb);
    }

    /** True when a plugged-in wired USB CarPlay phone should take over from the currently
     *  active session. When Wireless CarPlay is active, only auto-switch if the plugged-in
     *  USB phone shares the same unique address or has a matching non-generic phone name
     *  (same phone -> wired handover; different phone, generic "iPhone", or unknown name
     *  -> keep Wireless CarPlay running, USB charge-only). */
    public static boolean shouldHandoverToUsb(TMDevice usbDevice, TMDevice activeDevice) {
        if (!isWiredCarPlayDevice(usbDevice) || !CarPlaySettingsUi.isUsbCarPlayEnabled()) {
            return false;
        }
        de.audi.app.terminalmode.device.TMDeviceID activeUid =
            activeDevice != null ? activeDevice.getUniqueID() : null;
        if (activeDevice != null && activeDevice.isValid()
                && activeDevice.isCarplayDevice()
                && activeUid != null && isWirelessAddress(activeUid.address)) {
            de.audi.app.terminalmode.device.TMDeviceID usbUid = usbDevice.getUniqueID();
            String usbAddr = usbUid != null ? usbUid.address : null;
            if (usbAddr != null && activeUid.address != null
                    && usbAddr.length() > 0 && usbAddr.equalsIgnoreCase(activeUid.address)) {
                return true;
            }
            return samePhoneName(activeDevice.getDevicename(), usbDevice.getDevicename());
        }
        return true;
    }

    /** Compute the 32-char lowercase hex MD5 that stock MHI2Q smartphone_integrator
     * DataProxy::addUniqueID (0x16EEF4) publishes as Device.deviceAddress for a WLAN phone:
     * MD5(0xAC, 0x05, 0x00, 0x00 || ISO-8859-1 bytes of key). */
    public static String siWirelessUniqueId(String key) {
        if (key == null || key.length() == 0) return null;
        byte[] keyBytes;
        try {
            keyBytes = key.getBytes("ISO-8859-1");
        } catch (Throwable t) {
            return null;
        }
        int msgLen = 4 + keyBytes.length;
        int numBlocks = ((msgLen + 8) >>> 6) + 1;
        byte[] buf = new byte[numBlocks << 6];
        buf[0] = (byte) 0xac;
        buf[1] = (byte) 0x05;
        buf[2] = 0;
        buf[3] = 0;
        System.arraycopy(keyBytes, 0, buf, 4, keyBytes.length);
        buf[msgLen] = (byte) 0x80;
        long bitLen = ((long) msgLen) << 3;
        int lenOff = buf.length - 8;
        for (int i = 0; i < 8; i++) {
            buf[lenOff + i] = (byte) ((bitLen >>> (i << 3)) & 0xffL);
        }
        int a0 = 0x67452301;
        int b0 = 0xefcdab89;
        int c0 = 0x98badcfe;
        int d0 = 0x10325476;
        int[] m = new int[16];
        for (int blk = 0; blk < buf.length; blk += 64) {
            for (int j = 0; j < 16; j++) {
                int o = blk + (j << 2);
                m[j] = (buf[o] & 0xff)
                     | ((buf[o + 1] & 0xff) << 8)
                     | ((buf[o + 2] & 0xff) << 16)
                     | ((buf[o + 3] & 0xff) << 24);
            }
            int a = a0, b = b0, c = c0, d = d0;
            for (int i = 0; i < 64; i++) {
                int f, g;
                if (i < 16) {
                    f = (b & c) | ((~b) & d);
                    g = i;
                } else if (i < 32) {
                    f = (d & b) | ((~d) & c);
                    g = (5 * i + 1) & 15;
                } else if (i < 48) {
                    f = b ^ c ^ d;
                    g = (3 * i + 5) & 15;
                } else {
                    f = c ^ (b | (~d));
                    g = (7 * i) & 15;
                }
                int tmp = a + f + MD5_K[i] + m[g];
                int s = MD5_SHIFT[i];
                int rot = (tmp << s) | (tmp >>> (32 - s));
                a = d;
                d = c;
                c = b;
                b = b + rot;
            }
            a0 += a;
            b0 += b;
            c0 += c;
            d0 += d;
        }
        char[] out = new char[32];
        int[] words = { a0, b0, c0, d0 };
        int pos = 0;
        for (int w = 0; w < 4; w++) {
            int v = words[w];
            for (int b = 0; b < 4; b++) {
                int bv = (v >>> (b << 3)) & 0xff;
                out[pos++] = HEX[bv >>> 4];
                out[pos++] = HEX[bv & 0x0f];
            }
        }
        return new String(out);
    }

    private static void recordPolicyKey(Hashtable set, Hashtable digestMap, String key) {
        if (key == null) return;
        String trimmed = key.trim();
        if (trimmed.length() == 0) return;
        String lower = trimmed.toLowerCase();
        set.put(lower, Boolean.TRUE);
        if (digestMap != null) digestMap.put(lower, trimmed);
        String digest = siWirelessUniqueId(trimmed);
        if (digest != null) {
            set.put(digest, Boolean.TRUE);
            if (digestMap != null) digestMap.put(digest, trimmed);
        }
        if (trimmed.length() > 3 && trimmed.substring(0, 3).equalsIgnoreCase(WIRELESS_ADDR_PREFIX)) {
            String canonical = WIRELESS_ADDR_PREFIX + trimmed.substring(3).toUpperCase();
            if (!canonical.equals(trimmed)) {
                String canonicalDigest = siWirelessUniqueId(canonical);
                if (canonicalDigest != null) {
                    set.put(canonicalDigest, Boolean.TRUE);
                    if (digestMap != null) digestMap.put(canonicalDigest, trimmed);
                }
            }
        }
    }

    private static void loadPolicyLocked(boolean force) {
        String override = policyPathOverride;
        String path = override != null ? override : POLICY_PATH;
        File file = new File(path);
        if (!file.isFile()) {
            cachedPolicyPath = path;
            cachedPolicyMtime = -1L;
            cachedPolicyLen = -1L;
            cachedKnown = new Hashtable();
            cachedDenied = new Hashtable();
            cachedAllWireless = new Hashtable();
            cachedDigestToBtKey = new Hashtable();
            return;
        }
        long mtime = file.lastModified();
        long len = file.length();
        if (!force && path.equals(cachedPolicyPath)
                && mtime == cachedPolicyMtime && len == cachedPolicyLen) {
            return;
        }
        Hashtable known = new Hashtable();
        Hashtable denied = new Hashtable();
        Hashtable all = new Hashtable();
        Hashtable digestMap = new Hashtable();
        BufferedReader reader = null;
        try {
            reader = new BufferedReader(new InputStreamReader(new FileInputStream(file), "ISO-8859-1"));
            String line;
            while ((line = reader.readLine()) != null) {
                line = line.trim();
                if (line.startsWith("denied=")) {
                    String k = line.substring(7).trim();
                    recordPolicyKey(denied, null, k);
                    recordPolicyKey(all, digestMap, k);
                } else if (line.startsWith("known=")) {
                    String k = line.substring(6).trim();
                    recordPolicyKey(known, null, k);
                    recordPolicyKey(all, digestMap, k);
                } else if (line.startsWith("last_used=")) {
                    String k = line.substring(10).trim();
                    recordPolicyKey(known, null, k);
                    recordPolicyKey(all, digestMap, k);
                }
            }
        } catch (Throwable t) {
            known = new Hashtable();
            denied = new Hashtable();
            all = new Hashtable();
            digestMap = new Hashtable();
        } finally {
            try { if (reader != null) reader.close(); } catch (Throwable ignored) { }
        }
        cachedPolicyPath = path;
        cachedPolicyMtime = mtime;
        cachedPolicyLen = len;
        cachedKnown = known;
        cachedDenied = denied;
        cachedAllWireless = all;
        cachedDigestToBtKey = digestMap;
    }

    /** True if {@code address} is recorded in wireless_policy.conf as known= or last_used=
     * and NOT listed in denied=.  Matches both raw bt: keys and the 32-char MD5 uniqueID
     * published by stock SI DataProxy::addUniqueID (0x16EEF4). */
    public static synchronized boolean isKnownWirelessAddress(String address) {
        if (address == null) return false;
        String target = address.trim().toLowerCase();
        if (target.length() == 0) return false;
        if (isForgottenAddress(target)) return false;
        loadPolicyLocked(false);
        if (cachedDenied.containsKey(target)) return false;
        return cachedKnown.containsKey(target);
    }

    /** Never mutate the DSI object shared with other native/HMI listeners.
     * Tracks USB vs WLAN transport per deviceAddress while preserving clean device names
     * (Connection Manager renders native Wi-Fi / USB icons via SmartphoneTransportIcons). */
    public static synchronized Device presentation(Device source) {
        if (source == null) return null;
        boolean carplay = (source.connectionMethod & CARPLAY_MASK) != 0;
        if (source.deviceAddress != null && source.deviceAddress.length() > 0) {
            if (carplay && (source.connectionType == USB || source.connectionType == WLAN)) {
                if (transports.size() >= 100 && !transports.containsKey(source.deviceAddress)) {
                    pruneTransportsLocked();
                }
                if (transports.size() < 100 || transports.containsKey(source.deviceAddress)) {
                    transports.put(source.deviceAddress, new Integer(source.connectionType));
                }
            } else {
                transports.remove(source.deviceAddress);
            }
        }
        return new Device(source.deviceID, source.deviceName, source.connectionType,
                          source.deviceAddress, source.connectionMethod);
    }

    private static void pruneTransportsLocked() {
        java.util.Enumeration keys = transports.keys();
        while (keys.hasMoreElements() && transports.size() >= 100) {
            Object k = keys.nextElement();
            Integer v = (Integer) transports.get(k);
            if (v != null && v.intValue() == USB) {
                transports.remove(k);
            }
        }
        if (transports.size() >= 100) {
            transports.clear();
        }
    }

    /** True if the device address belongs to Wireless CarPlay (recorded WLAN, bt: prefix,
     * or SI addUniqueID MD5 hash matching a persisted wireless_policy.conf entry). */
    public static synchronized boolean isWirelessAddress(String address) {
        if (address == null || address.length() == 0) return false;
        Integer transport = (Integer) transports.get(address);
        if (transport != null) return transport.intValue() == WLAN;
        if (address.length() >= 3 && address.substring(0, 3).equalsIgnoreCase(WIRELESS_ADDR_PREFIX)) {
            return true;
        }
        if (address.length() == 32) {
            loadPolicyLocked(false);
            return cachedAllWireless.containsKey(address.toLowerCase());
        }
        return false;
    }

    private static String extractAddress(String key) {
        if (key == null || key.length() == 0) return null;
        String marker = "address=";
        int start = key.indexOf(marker);
        if (start >= 0) {
            start += marker.length();
            int end = key.indexOf(',', start);
            if (end < 0) end = key.indexOf(']', start);
            return end > start ? key.substring(start, end) : key.substring(start);
        }
        return key;
    }

    /** Parse a CoMaRow COLUMN_KEY ("TMDeviceID [address=..., smartphoneType=...]") or raw address. */
    public static boolean isWirelessDeviceKey(String key) {
        String addr = extractAddress(key);
        return addr != null && isWirelessAddress(addr);
    }

    private static final Object REMINDER_LOCK = new Object();
    private static WeakReference lastReminderListener;
    private static TerminalModeDevice lastReminderDevice;
    private static final ArrayList stoppedReminderListeners = new ArrayList();

    private static boolean isStoppedReminderListenerLocked(Object listener) {
        if (listener == null) return false;
        boolean found = false;
        for (int i = stoppedReminderListeners.size() - 1; i >= 0; i--) {
            WeakReference ref = (WeakReference) stoppedReminderListeners.get(i);
            Object obj = ref != null ? ref.get() : null;
            if (obj == null) {
                stoppedReminderListeners.remove(i);
            } else if (obj == listener) {
                found = true;
            }
        }
        return found;
    }

    private static void markStoppedReminderListenerLocked(Object listener) {
        if (listener == null || isStoppedReminderListenerLocked(listener)) return;
        stoppedReminderListeners.add(new WeakReference(listener));
    }

    /** Clears tracked reminder listener state (tests only). */
    public static void resetReminderHookState() {
        synchronized (REMINDER_LOCK) {
            lastReminderListener = null;
            lastReminderDevice = null;
            stoppedReminderListeners.clear();
        }
    }

    /** Only the reminder listener treats projection as evidence of a phone left behind.
     * The independent phone-box and USB/Bluetooth checks remain in the stock handler. */
    public static boolean activeForPhoneReminder(TerminalModeDevice device) {
        return activeForPhoneReminder(device, null);
    }

    /** Hook entry point for ReminderPopupHandler$ReminderTMUpdateListener. Records the live
     *  listener and active device (weakly, cleared on inactive, ignored once stopped) so toggling
     *  the "Wired Phone Reminder Only" setting takes effect immediately for an active session. */
    public static boolean activeForPhoneReminder(TerminalModeDevice device,
                                                 DefaultTerminalModeUpdateListener listener) {
        if (listener != null) {
            synchronized (REMINDER_LOCK) {
                if (!isStoppedReminderListenerLocked(listener)) {
                    lastReminderListener = new WeakReference(listener);
                    lastReminderDevice = (device != null && device.isActive()) ? device : null;
                }
            }
        }
        if (device == null || !device.isActive()) return false;
        if (!CarPlaySettingsUi.isWiredReminderOnly()) return true;
        if (device.getConnectionMethod() != TerminalModeDevice.CONN_METHOD_CARPLAY) return true;
        Object token = device.getToken();
        return !(token instanceof TMDeviceID) || !isWirelessAddress(((TMDeviceID)token).address);
    }

    /** Top-of-method guard for ReminderPopupHandler$ReminderTMUpdateListener.updateActiveDeviceState:
     *  returns true once stopService() has torn down this listener so a late OSGi callback captured
     *  before unregister() exits before writing isTerminalModeActive or calling setExtendedPowerState. */
    public static boolean isReminderListenerStopped(DefaultTerminalModeUpdateListener listener) {
        if (listener == null) return false;
        synchronized (REMINDER_LOCK) {
            return isStoppedReminderListenerLocked(listener);
        }
    }

    /** Clears and tombstones tracked reminder listener state on
     *  WirelessChargingServiceProvider.stopService() (ReminderPopupHandler.deinit), serialized on
     *  the listener monitor (lock order: listener -> REMINDER_LOCK) so a late OSGi callback
     *  captured before unregister cannot re-register a stopped handler. */
    public static void onReminderServiceStopped(Object service) {
        if (!(service instanceof DefaultTerminalModeUpdateListener)) return;
        synchronized (service) {
            synchronized (REMINDER_LOCK) {
                markStoppedReminderListenerLocked(service);
                if (lastReminderListener != null && lastReminderListener.get() == service) {
                    lastReminderListener = null;
                    lastReminderDevice = null;
                }
            }
        }
    }

    /** Re-evaluates the live stock ReminderPopupHandler when the wired-only preference changes
     *  or finishes loading at boot so isTerminalModeActive and extended power stay accurate.
     *  Serialized on the listener monitor (matching ACC_SYNCHRONIZED on updateActiveDeviceState,
     *  lock order: listener -> REMINDER_LOCK) so a concurrent disconnect, listener replacement,
     *  or deinit can never be undone by a stale replay. */
    public static void onWiredReminderPolicyChanged() {
        DefaultTerminalModeUpdateListener listener = null;
        synchronized (REMINDER_LOCK) {
            if (lastReminderListener != null) {
                Object ref = lastReminderListener.get();
                if (ref instanceof DefaultTerminalModeUpdateListener
                        && !isStoppedReminderListenerLocked(ref)) {
                    listener = (DefaultTerminalModeUpdateListener) ref;
                } else {
                    lastReminderListener = null;
                    lastReminderDevice = null;
                }
            }
        }
        if (listener == null) return;
        synchronized (listener) {
            TerminalModeDevice device = null;
            synchronized (REMINDER_LOCK) {
                if (!isStoppedReminderListenerLocked(listener)
                        && lastReminderListener != null
                        && lastReminderListener.get() == listener
                        && lastReminderDevice != null
                        && lastReminderDevice.isActive()) {
                    device = lastReminderDevice;
                }
            }
            if (device != null) {
                try {
                    listener.updateActiveDeviceState(device);
                } catch (Throwable t) {
                    Log.w(TAG, "live phone reminder policy refresh failed: " + t);
                }
            }
        }
    }

    /** Used by CoMaDeviceSmartphone.getProperties():
     *  - Wired USB / AA / CarLife: preserve stock attached semantics.
     *  - Wireless CarPlay: treat an attached-but-idle peer as disconnected so MMI Connection
     *    Manager exposes Delete (2500340), while hiding Delete once a session is active. */
    public static boolean isSmartphonePropertyConnected(boolean isAttached, String addressOrKey,
                                                        boolean isActive) {
        if (isWirelessDeviceKey(addressOrKey)) {
            return isAttached && isActive;
        }
        return isAttached;
    }

    /** Resolve an SI uniqueID MD5 digest, COLUMN_KEY, or bt: key back to its canonical bt: SDK key. */
    public static synchronized String resolveWirelessBtKey(String addressOrKey) {
        String addr = extractAddress(addressOrKey);
        if (addr == null) return null;
        String trimmed = addr.trim();
        if (trimmed.length() == 0) return null;
        String lower = trimmed.toLowerCase();
        loadPolicyLocked(false);
        String resolved = (String) cachedDigestToBtKey.get(lower);
        if (resolved == null) {
            loadPolicyLocked(true);
            resolved = (String) cachedDigestToBtKey.get(lower);
        }
        if (resolved != null) return resolved;
        resolved = CarPlayBtProfileGuard.findSdkKeyForAddress(trimmed);
        if (resolved != null) return resolved;
        if (trimmed.length() == 20 && trimmed.substring(0, 3).equalsIgnoreCase(WIRELESS_ADDR_PREFIX)) {
            return WIRELESS_ADDR_PREFIX + trimmed.substring(3).toUpperCase();
        }
        return null;
    }

    private static void pruneForgottenTombstonesLocked(long now) {
        if (forgottenTombstones.isEmpty()) return;
        java.util.Enumeration keys = forgottenTombstones.keys();
        java.util.Vector expired = null;
        while (keys.hasMoreElements()) {
            Object k = keys.nextElement();
            Long until = (Long) forgottenTombstones.get(k);
            if (until == null || now >= until.longValue()) {
                if (expired == null) expired = new java.util.Vector();
                expired.addElement(k);
            }
        }
        if (expired != null) {
            for (int i = 0; i < expired.size(); i++) {
                forgottenTombstones.remove(expired.elementAt(i));
            }
        }
        while (forgottenTombstones.size() > MAX_FORGOTTEN_TOMBSTONES - 3) {
            Object oldestKey = null;
            long oldestUntil = Long.MAX_VALUE;
            java.util.Enumeration rem = forgottenTombstones.keys();
            while (rem.hasMoreElements()) {
                Object k = rem.nextElement();
                Long u = (Long) forgottenTombstones.get(k);
                long uv = u != null ? u.longValue() : Long.MIN_VALUE;
                if (oldestKey == null || uv < oldestUntil) {
                    oldestKey = k;
                    oldestUntil = uv;
                }
            }
            if (oldestKey == null) break;
            forgottenTombstones.remove(oldestKey);
        }
    }

    private static synchronized void markForgotten(String addr, String btKey) {
        long now = System.currentTimeMillis();
        pruneForgottenTombstonesLocked(now);
        Long until = new Long(now + FORGOTTEN_TOMBSTONE_MS);
        if (addr != null && addr.length() > 0) {
            String lower = addr.trim().toLowerCase();
            forgottenTombstones.put(lower, until);
            cachedKnown.remove(lower);
        }
        if (btKey != null && btKey.length() > 0) {
            String lowerBt = btKey.trim().toLowerCase();
            forgottenTombstones.put(lowerBt, until);
            cachedKnown.remove(lowerBt);
            String md5 = siWirelessUniqueId(btKey);
            if (md5 != null) {
                forgottenTombstones.put(md5, until);
                cachedKnown.remove(md5);
            }
        }
    }

    private static synchronized void clearForgotten(String addr) {
        if (addr == null || addr.length() == 0) return;
        String lower = addr.trim().toLowerCase();
        forgottenTombstones.remove(lower);
        String btKey = resolveWirelessBtKey(addr);
        if (btKey != null) {
            forgottenTombstones.remove(btKey.trim().toLowerCase());
            String md5 = siWirelessUniqueId(btKey);
            if (md5 != null) forgottenTombstones.remove(md5);
        }
    }

    private static synchronized boolean isForgottenAddress(String addr) {
        if (addr == null || addr.length() == 0) return false;
        String lower = addr.trim().toLowerCase();
        Long until = (Long) forgottenTombstones.get(lower);
        if (until == null) return false;
        if (System.currentTimeMillis() >= until.longValue()) {
            forgottenTombstones.remove(lower);
            return false;
        }
        return true;
    }

    private static synchronized boolean isForgottenDevice(TMDevice device) {
        if (device == null) return false;
        de.audi.app.terminalmode.device.TMDeviceID uid = device.getUniqueID();
        return uid != null && device.isCarplayDevice() && isForgottenAddress(uid.address);
    }

    /** Intercept Delete on an attached-but-inactive Wireless CarPlay phone in MMI Connection Manager:
     *  deletes the Java TMDeviceControl entry, suppresses immediate BT re-probe, and notifies
     *  wireless-daemon + libsi_adapter.so (SI_FORGET_PEER) to drop it cleanly. */
    public static boolean interceptAttachedDelete(
            TMDeviceControl.IDeviceControlToDeviceManager deviceManager,
            TMDeviceControl control) {
        if (control == null) return false;
        TMDevice device = control.getTmDevice();
        if (device == null || !wireless(device)) return false;
        TMDevice.ConnectionState cs = device.connectionState();
        if (cs != null
                && (cs.is(TMDevice.ConnectionState.ACTIVE)
                    || cs.is(TMDevice.ConnectionState.ACTIVATING)
                    || cs.is(TMDevice.ConnectionState.CONNECTED)
                    || cs.is(TMDevice.ConnectionState.CONNECTING))) {
            return false;
        }
        de.audi.app.terminalmode.device.TMDeviceID uid = device.getUniqueID();
        String addr = uid != null ? uid.address : null;
        String btKey = addr != null ? resolveWirelessBtKey(addr) : null;
        markForgotten(addr, btKey);
        String macOrKey = btKey != null ? btKey : addr;
        if (macOrKey != null && macOrKey.length() > 0) {
            CarPlayBtProfileGuard.suppressNewProbeForMac(macOrKey);
        }
        if (btKey != null) {
            CarPlaySettingsServer.getInstance().sendEvent("forget_peer=" + btKey + "\n---\n");
        }
        synchronized (liveDsiStates) {
            liveDsiStates.remove(control);
            controlMachines.remove(control);
            lastPhysicalDevices.remove(control);
        }
        Log.i(TAG, "Forgetting inactive wireless CarPlay device addr=" + addr + " btKey=" + btKey);
        if (deviceManager != null) {
            deviceManager.deleteMe(control);
        }
        return true;
    }

    private static synchronized boolean wireless(TMDevice device) {
        if (device == null) return false;
        de.audi.app.terminalmode.device.TMDeviceID uid = device.getUniqueID();
        return uid != null && device.isCarplayDevice() && isWirelessAddress(uid.address);
    }

    /* SI -> HMI DSI connection states (TMDeviceControl.setConnectionStateByDSIState). */
    public static final int DSI_STATE_DISCONNECTED = 0;
    public static final int DSI_STATE_CONNECTED = 1;
    public static final int DSI_STATE_STARTED = 2;
    public static final int DSI_STATE_STOPPED = 3;
    /* Stock TMDeviceControl$SM message codes (TMDeviceControl$TMDeviceControlState.processMessage). */
    private static final int SM_MSG_DEVICE_DISCOVERED = 1;
    private static final int SM_MSG_DEVICE_NOT_DISCOVERED = 4;
    private static final int SM_MSG_CONNECTED = 5;
    private static final int SM_MSG_STARTED = 6;
    private static final int SM_MSG_DEVICE_DISCOVERED_DEBOUNCED = 16;
    /** Wireless TMDeviceControl -> Integer last SI DSI state while SI reports a live session. */
    private static final Hashtable liveDsiStates = new Hashtable();
    /** Wireless TMDeviceControl -> its stock StateMachine (captured inside TMDeviceControl). */
    private static final Hashtable controlMachines = new Hashtable();
    /** Wireless TMDeviceControl -> last PhysicalDevice (for recovering NotDiscovered/Detaching). */
    private static final Hashtable lastPhysicalDevices = new Hashtable();

    public static boolean isReadyForConnectState(Object state) {
        return state != null && state.getClass().getName().endsWith("$ReadyForConnect");
    }

    public static boolean isConnectingState(Object state) {
        return state != null && state.getClass().getName().endsWith("$Connecting");
    }

    public static boolean isActiveState(Object state) {
        return state != null && state.getClass().getName().endsWith("$Active");
    }

    public static boolean isNotDiscoveredState(Object state) {
        return state != null && state.getClass().getName().endsWith("$NotDiscoveredState");
    }

    public static boolean isCleaningUpAndDetachingState(Object state) {
        return state != null && state.getClass().getName().endsWith("$CleaningUpAndDetaching");
    }

    /** SI reported STARTED while HMI already fell back to ReadyForConnect (stock ActivatingSubsystem
     *  10 s timeout, e.g. dio_manager admitted before uap0 was up). Stock ReadyForConnect has no
     *  connectionStateStarted(), so STARTED is dropped and CarPlay streams with no HMI screen. */
    public static boolean shouldReplayConnectedBeforeStarted(int dsiState, boolean readyForConnect,
                                                             boolean wirelessCarPlay) {
        return wirelessCarPlay && readyForConnect && dsiState == DSI_STATE_STARTED;
    }

    /** Manual/auto activation in ReadyForConnect while SI already owns a live session for this
     *  phone: stock Connecting would call DSI.connectDevice, which SI ignores for its active
     *  device, and then expire CONNECTING_TIMEOUT (30 s) and drop CarPlay. */
    public static boolean shouldResumeLiveSession(int lastDsiState, boolean readyForConnect,
                                                  boolean wirelessCarPlay) {
        return wirelessCarPlay && readyForConnect
            && (lastDsiState == DSI_STATE_CONNECTED || lastDsiState == DSI_STATE_STARTED);
    }

    private static Object currentStateSafe(StateMachine sm) {
        try {
            return sm != null ? sm.getCurrentState() : null;
        } catch (Throwable t) {
            return null;
        }
    }

    private static boolean inReadyForConnect(StateMachine sm) {
        return isReadyForConnectState(currentStateSafe(sm));
    }

    private static void clearStaleNotDiscovered(StateMachine sm, String address, String reason) {
        try {
            if (sm != null && sm.hasMessages(SM_MSG_DEVICE_NOT_DISCOVERED)) {
                Log.i(TAG, "Clearing stale deviceNotDiscovered (" + reason + ") for " + address);
                sm.removeMessages(SM_MSG_DEVICE_NOT_DISCOVERED);
            }
        } catch (Throwable ignored) { }
    }

    private static void pruneControlMapsLocked() {
        java.util.Enumeration keys = liveDsiStates.keys();
        while (keys.hasMoreElements()) {
            TMDeviceControl c = (TMDeviceControl) keys.nextElement();
            TMDevice d = c.getTmDevice();
            if (d == null || !d.isValid()) {
                liveDsiStates.remove(c);
                controlMachines.remove(c);
                lastPhysicalDevices.remove(c);
            }
        }
        if (liveDsiStates.size() > 32) {
            liveDsiStates.clear();
            controlMachines.clear();
        }
        keys = controlMachines.keys();
        while (keys.hasMoreElements()) {
            Object c = keys.nextElement();
            if (!liveDsiStates.containsKey(c)) {
                controlMachines.remove(c);
            }
        }
        keys = lastPhysicalDevices.keys();
        while (keys.hasMoreElements()) {
            TMDeviceControl c = (TMDeviceControl) keys.nextElement();
            TMDevice d = c.getTmDevice();
            if (d == null || !d.isValid()) {
                lastPhysicalDevices.remove(c);
            }
        }
        if (lastPhysicalDevices.size() > 32) {
            lastPhysicalDevices.clear();
        }
    }

    /** Inserted at the top of stock TMDeviceControl.deviceDiscovered(PhysicalDevice).
     *  Stock Connecting.deviceNotDiscovered() defers MSG_DEVICE_NOT_DISCOVERED (4), and
     *  inherited DiscoveredState.deviceDiscovered() does NOT clear that deferred message —
     *  so the next 1|CONNECTED transition to ActivatingSubsystem replays the stale detach and
     *  tears down into CleaningUpAndDetaching -> NotDiscoveredState while CarPlay streams live.
     *  Clearing deferred/queued code 4 on re-discovery disarms that poison pill. */
    public static void observeDeviceDiscovered(TMDeviceControl control, StateMachine sm,
                                               Object physicalDevice) {
        if (control == null || sm == null) return;
        TMDevice device = control.getTmDevice();
        if (!wireless(device)) {
            synchronized (liveDsiStates) {
                lastPhysicalDevices.remove(control);
            }
            return;
        }
        synchronized (liveDsiStates) {
            if (physicalDevice != null) {
                if (lastPhysicalDevices.size() >= 32 && !lastPhysicalDevices.containsKey(control)) {
                    pruneControlMapsLocked();
                }
                lastPhysicalDevices.put(control, physicalDevice);
            }
        }
        clearStaleNotDiscovered(sm, device.getUniqueID().address, "deviceDiscovered");
    }

    /** Inserted at the top of stock TMDeviceControl.setConnectionStateByDSIState(int). The stock
     *  switch still runs afterwards, so a replayed CONNECTED is queued before its STARTED. */
    public static void observeDsiConnectionState(TMDeviceControl control, StateMachine sm, int state) {
        if (control == null || sm == null) return;
        TMDevice device = control.getTmDevice();
        if (!wireless(device)) {
            synchronized (liveDsiStates) {
                liveDsiStates.remove(control);
                controlMachines.remove(control);
                lastPhysicalDevices.remove(control);
            }
            return;
        }
        Object phys;
        synchronized (liveDsiStates) {
            if (state == DSI_STATE_CONNECTED || state == DSI_STATE_STARTED) {
                if (liveDsiStates.size() >= 32 && !liveDsiStates.containsKey(control)) {
                    pruneControlMapsLocked();
                }
                liveDsiStates.put(control, new Integer(state));
                controlMachines.put(control, sm);
            } else {
                liveDsiStates.remove(control);
                controlMachines.remove(control);
            }
            phys = lastPhysicalDevices.get(control);
        }
        if (state != DSI_STATE_CONNECTED && state != DSI_STATE_STARTED) {
            return;
        }
        String addr = device.getUniqueID().address;
        clearStaleNotDiscovered(sm, addr, "DSI state " + state);
        Object curState = currentStateSafe(sm);
        if (shouldReplayConnectedBeforeStarted(
                state, isReadyForConnectState(curState) || isConnectingState(curState), true)) {
            Log.i(TAG, "SI STARTED while HMI is in " + curState.getClass().getName() + " for "
                + addr + "; replaying CONNECTED -> ActivatingSubsystem");
            sm.sendMessage(SM_MSG_CONNECTED);
        } else if (isNotDiscoveredState(curState) && phys != null && !isForgottenDevice(device)) {
            Log.i(TAG, "SI state " + state + " while HMI is in NotDiscoveredState for "
                + addr + "; re-discovering -> ReadyForConnect");
            sm.sendMessage(SM_MSG_DEVICE_DISCOVERED_DEBOUNCED, phys);
            if (state == DSI_STATE_STARTED && !isActiveState(currentStateSafe(sm))) {
                sm.sendMessage(SM_MSG_CONNECTED);
            }
        } else if (isCleaningUpAndDetachingState(curState) && phys != null && !isForgottenDevice(device)) {
            boolean alreadyQueued = false;
            try {
                alreadyQueued = sm.hasMessages(SM_MSG_DEVICE_DISCOVERED);
            } catch (Throwable ignored) { }
            if (!alreadyQueued) {
                Log.i(TAG, "SI state " + state + " while HMI is in CleaningUpAndDetaching for "
                    + addr + "; queueing re-discovery");
                sm.sendMessage(SM_MSG_DEVICE_DISCOVERED, phys);
            }
        }
    }

    /** Inserted at the top of stock ReadyForConnect.activate(). True = handled (skip Connecting). */
    public static boolean interceptReadyActivate(TMDeviceControl control) {
        if (control == null) return false;
        TMDevice device = control.getTmDevice();
        if (!wireless(device)) return false;
        Integer last;
        StateMachine sm;
        synchronized (liveDsiStates) {
            last = (Integer) liveDsiStates.get(control);
            sm = (StateMachine) controlMachines.get(control);
        }
        if (last == null || sm == null) return false;
        int lastState = last.intValue();
        if (!shouldResumeLiveSession(lastState, inReadyForConnect(sm), true)) return false;
        Log.i(TAG, "Activation while SI session is live (DSI state " + lastState + ") for "
            + device.getUniqueID().address + "; resuming without DSI.connectDevice");
        sm.sendMessage(SM_MSG_CONNECTED);
        if (lastState == DSI_STATE_STARTED) {
            sm.sendMessage(SM_MSG_STARTED);
        }
        return true;
    }

    /** True for a wired USB CarPlay iPhone (never WLAN / bt:, never Android Auto / MirrorLink). */
    public static synchronized boolean isWiredCarPlayDevice(TMDevice device) {
        if (device == null) return false;
        de.audi.app.terminalmode.device.TMDeviceID uid = device.getUniqueID();
        return uid != null && device.isCarplayDevice() && !isWirelessAddress(uid.address);
    }

    /** True when USB CarPlay is disabled (charge-only mode) and this is a wired USB CarPlay iPhone:
     * ignore auto-activation without calling SI.disconnectDevice (no iPod). */
    public static boolean shouldIgnoreAutoActivation(TMDevice device) {
        if (isForgottenDevice(device)) return true;
        return isWiredCarPlayDevice(device) && !CarPlaySettingsUi.isUsbCarPlayEnabled();
    }

    /** Intercepts manual Connection Manager tap in TMInterAppHandler.tryToActivateDevice:
     *  - Wired USB CarPlay while USB CarPlay = Off: ignore so tapping a charging iPhone
     *    never kills an active Wireless CarPlay session or hangs HMI for 30 s.
     *  - Already-known Wireless CarPlay phone: mark DISCLAIMER_ACCEPTED + stored and
     *    activate directly without re-showing the first-time disclaimer dialog. */
    public static boolean interceptManualActivation(TMDeviceControl control) {
        if (control == null) return false;
        TMDevice device = control.getTmDevice();
        if (device == null) return false;
        if (wireless(device) && CarPlaySettingsUi.isWirelessCarPlayEnabled()) {
            clearForgotten(device.getUniqueID().address);
        }
        if (shouldIgnoreAutoActivation(device)) {
            if (isWiredCarPlayDevice(device)) {
                Log.i(TAG, "Ignoring manual USB CarPlay tap while USB CarPlay is disabled (charge-only)");
            }
            return true;
        }
        if (wireless(device) && CarPlaySettingsUi.isWirelessCarPlayEnabled()
                && isKnownWirelessAddress(device.getUniqueID().address)) {
            Log.i(TAG, "Direct manual activation for known wireless device "
                + device.getUniqueID().address);
            control.setUserAcceptState(TMDevice.UserAcceptState.DISCLAIMER_ACCEPTED)
                .setStoreUserAcceptState(true)
                .activateDevice();
            return true;
        }
        return false;
    }

    /** True when NewDeviceHMIHandler must NOT flash the "Do you want to activate CarPlay? Yes/No"
     * popup:
     * - Wired USB CarPlay while USB CarPlay is disabled (charge-only mode).
     * - Already-known Wireless CarPlay phone (in wireless_policy.conf known=/last_used= and not
     *   denied=) while Wireless CarPlay is enabled: wireless-daemon activates it directly via
     *   SI_ACTIVATE_PHONE, so HMI's INITIAL-state popup would otherwise flash briefly on reboot. */
    public static boolean shouldIgnoreNewDevicePopup(TMDevice device) {
        if (shouldIgnoreAutoActivation(device)) return true;
        if (wireless(device) && CarPlaySettingsUi.isWirelessCarPlayEnabled()
                && isKnownWirelessAddress(device.getUniqueID().address)) {
            Log.i(TAG, "Suppressing repeat CarPlay activation popup for known wireless device "
                + device.getUniqueID().address);
            return true;
        }
        return false;
    }

    /** Called from AutomaticDeviceActivator$EventListener.readyForActivation when another
     * TerminalMode device is already active (e.g. Wireless CarPlay running when USB is plugged in).
     * Stock called deactivateDevice() -> SI.disconnectDevice(usbId) -> SI released the iPhone to
     * media (iPod), stealing audio focus. Instead:
     * - USB CarPlay = On & same phone as active Wireless (or non-wireless active): activate wired USB.
     * - USB CarPlay = On & different phone (or unknown name) while Wireless active: charge-only.
     * - USB CarPlay = Off: charge-only (do nothing; keep Wireless CarPlay running, zero iPod). */
    public static void handleAlreadyActive(TMDeviceControl control, TMDevice device) {
        if (control == null) return;
        if (isWiredCarPlayDevice(device)) {
            if (!CarPlaySettingsUi.isUsbCarPlayEnabled()) {
                Log.i(TAG, "USB CarPlay disabled: keeping USB iPhone charge-only (no iPod)");
                return;
            }
            TMDevice active = activeDeviceForPolicy();
            if (shouldHandoverToUsb(device, active)) {
                Log.i(TAG, "USB CarPlay handover: activating wired device over active session");
                control.activateDevice();
            } else {
                String usbName = device != null ? device.getDevicename() : null;
                String actName = active != null ? active.getDevicename() : null;
                Log.i(TAG, "USB CarPlay skipped: plugged device (" + usbName
                    + ") != active wireless device (" + actName + "); keeping USB charge-only");
            }
            return;
        }
        control.deactivateDevice();
    }

    /** Called from AutomaticDeviceActivator$LastModeTracker.readyForActivation when a non-lastmode
     * device arrives during the 20 s boot lastmode window (no device is active yet).
     * Never call deactivateDevice() on a wired CarPlay iPhone (that triggers SI -> iPod takeover),
     * and never prematurely activateDevice() here because LastModeTracker only transitions to
     * startNormalOperation() on ConnectionState.ACTIVE and would stay registered & race with the
     * real lastmode device during ACTIVATING. Stock LastModeTracker's timer activates the skipped
     * USB device cleanly (with startNormalOperation()) if lastmode does not arrive. */
    public static void handleLastModeSkipped(TMDeviceControl control, TMDevice device) {
        if (control == null) return;
        if (isWiredCarPlayDevice(device)) {
            Log.i(TAG, "LastModeTracker: deferring wired USB iPhone without iPod deactivateDevice");
            return;
        }
        control.deactivateDevice();
    }

    /** Called at the top of stock CarPlayDSIManager$2.execute (Audio_Media: Normal -> Paused).
     *  Skips enqueuing AbstractRequestModeChangeAudio during an active/recent CarPlay call or
     *  Siri session so the CommandList never stalls 200 ms waiting for a suppressed "audio paused"
     *  response or rolls back TMState on timeout. */
    public static boolean shouldSuppressAudioPaused() {
        return CarplayDSILifecycleController.shouldKeepAudioFocusOnRelease();
    }

    /** Guard PhysicalDevice.disconnectDevice before calling SI.disconnectDevice(id).
     * For a wired USB CarPlay iPhone that is idle (never connected, OR returned to
     * ATTACHED/NOT_ATTACHED after a failed Connecting or CleaningUpAndDisconnecting left a
     * stale PhysicalDevice.CONNECTED entry), SI.disconnectDevice(id) hands the iPhone over
     * to media (iPod) via ISmartphoneMedia. Block that iPod fallback so USB stays either
     * full CarPlay or charge-only. Active Wired CarPlay sessions, Wireless CarPlay, and
     * non-CarPlay devices (Android Auto, MirrorLink, CarLife) pass through untouched. */
    public static boolean allowDisconnectDevice(Device device, TMDeviceControl control,
                                                Object previousState, Object connectedSentinel) {
        if (device != null && device.connectionType == USB
                && (device.connectionMethod & CARPLAY_MASK) != 0) {
            boolean wasConnected = (previousState != null && previousState == connectedSentinel);
            if (!wasConnected) {
                Log.i(TAG, "Blocked idle USB disconnectDevice(id=" + device.deviceID
                    + ") to prevent iPod takeover");
                return false;
            }
            TMDevice tm = control != null ? control.getTmDevice() : null;
            TMDevice.ConnectionState cs = tm != null ? tm.connectionState() : null;
            if (cs != null
                    && !cs.is(TMDevice.ConnectionState.ACTIVE)
                    && !cs.is(TMDevice.ConnectionState.ACTIVATING)
                    && !cs.is(TMDevice.ConnectionState.CONNECTED)
                    && !cs.is(TMDevice.ConnectionState.CONNECTING)) {
                Log.i(TAG, "Blocked stale-CONNECTED USB disconnectDevice(id=" + device.deviceID
                    + ", state=" + cs + ") to prevent iPod takeover");
                return false;
            }
        }
        return true;
    }

    /** Called before the initial popup becomes visible, never on Yes/No.
     * Stock handlers still read the checkbox and persist the user's choice.
     * Pre-check "Remember" for wireless CarPlay devices when Wireless CarPlay is enabled. */
    public static void prepareDisclaimer(IContext context, TMDevice device) {
        if (wireless(device)) {
            clearForgotten(device.getUniqueID().address);
            if (CarPlaySettingsUi.isWirelessCarPlayEnabled()) {
                context.getChoiceModel(REMEMBER_CHOICE).setValue(1);
            }
        }
    }

    /** A mixed-device popup keeps the stock default. */
    public static void preparePopup(IContext context, GList devices) {
        if (devices == null || devices.isEmpty()) return;
        if (!CarPlaySettingsUi.isWirelessCarPlayEnabled()) return;
        GIterator iterator = devices.iterator();
        while (iterator.hasNext()) if (!wireless((TMDevice)iterator.next())) return;
        context.getChoiceModel(REMEMBER_CHOICE).setValue(1);
    }
}
