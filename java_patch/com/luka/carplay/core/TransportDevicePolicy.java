package com.luka.carplay.core;

import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.framework.Log;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.InputStreamReader;
import java.util.Hashtable;
import de.audi.app.terminalmode.IContext;
import de.audi.app.terminalmode.device.TMDevice;
import de.audi.app.terminalmode.device.TMDeviceControl;
import de.audi.atip.utils.generics.GIterator;
import de.audi.atip.utils.generics.GList;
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
    private static final String LEGACY_POLICY_PATH = "/mnt/persist/mhi2q-carplay/wireless_policy.conf";
    private static final Hashtable transports = new Hashtable();
    private static volatile String policyPathOverride;

    private TransportDevicePolicy() { }

    /** Test hook: redirect wireless_policy.conf lookup (null restores default persist path). */
    public static void setPolicyPathForTest(String path) {
        policyPathOverride = path;
    }

    /** True if {@code address} is recorded in wireless_policy.conf as known= or last_used=
     * and NOT listed in denied=.  Case-insensitive exact match on key (e.g. bt:EF:BC:CD:4C:0F:84). */
    public static boolean isKnownWirelessAddress(String address) {
        if (address == null) return false;
        String target = address.trim();
        if (target.length() == 0) return false;
        String override = policyPathOverride;
        File file = null;
        if (override != null) {
            file = new File(override);
        } else {
            File primary = new File(POLICY_PATH);
            if (primary.isFile()) {
                file = primary;
            } else {
                File legacy = new File(LEGACY_POLICY_PATH);
                if (legacy.isFile()) file = legacy;
            }
        }
        if (file == null || !file.isFile()) return false;
        BufferedReader reader = null;
        boolean known = false;
        try {
            reader = new BufferedReader(new InputStreamReader(new FileInputStream(file), "ISO-8859-1"));
            String line;
            while ((line = reader.readLine()) != null) {
                line = line.trim();
                if (line.startsWith("denied=")) {
                    if (target.equalsIgnoreCase(line.substring(7).trim())) return false;
                } else if (line.startsWith("known=")) {
                    if (target.equalsIgnoreCase(line.substring(6).trim())) known = true;
                } else if (line.startsWith("last_used=")) {
                    if (target.equalsIgnoreCase(line.substring(10).trim())) known = true;
                }
            }
        } catch (Throwable t) {
            return false;
        } finally {
            try { if (reader != null) reader.close(); } catch (Throwable ignored) { }
        }
        return known;
    }

    /** Never mutate the DSI object shared with other native/HMI listeners.
     * Tracks USB vs WLAN transport per deviceAddress while preserving clean device names
     * (Connection Manager renders native Wi-Fi / USB icons via SmartphoneTransportIcons). */
    public static synchronized Device presentation(Device source) {
        if (source == null) return null;
        boolean carplay = (source.connectionMethod & CARPLAY_MASK) != 0;
        if (source.deviceAddress != null && source.deviceAddress.length() > 0) {
            if (carplay && (source.connectionType == USB || source.connectionType == WLAN)) {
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

    /** True if the device address belongs to Wireless CarPlay (recorded WLAN or bt: prefix). */
    public static synchronized boolean isWirelessAddress(String address) {
        if (address == null || address.length() == 0) return false;
        Integer transport = (Integer) transports.get(address);
        if (transport != null) return transport.intValue() == WLAN;
        return address.startsWith(WIRELESS_ADDR_PREFIX);
    }

    /** Parse a CoMaRow COLUMN_KEY ("TMDeviceID [address=..., smartphoneType=...]") or raw address. */
    public static boolean isWirelessDeviceKey(String key) {
        if (key == null || key.length() == 0) return false;
        String marker = "address=";
        int start = key.indexOf(marker);
        if (start >= 0) {
            start += marker.length();
            int end = key.indexOf(',', start);
            if (end < 0) end = key.indexOf(']', start);
            String addr = end > start ? key.substring(start, end) : key.substring(start);
            return isWirelessAddress(addr);
        }
        return isWirelessAddress(key);
    }

    private static synchronized boolean wireless(TMDevice device) {
        if (device == null || !device.isCarplayDevice()) return false;
        return isWirelessAddress(device.getUniqueID().address);
    }

    /** True for a wired USB CarPlay iPhone (never WLAN / bt:, never Android Auto / MirrorLink). */
    public static synchronized boolean isWiredCarPlayDevice(TMDevice device) {
        if (device == null || !device.isCarplayDevice()) return false;
        return !isWirelessAddress(device.getUniqueID().address);
    }

    /** True when USB CarPlay is disabled (charge-only mode) and this is a wired USB CarPlay iPhone:
     * ignore auto-activation without calling SI.disconnectDevice (no iPod). */
    public static boolean shouldIgnoreAutoActivation(TMDevice device) {
        return isWiredCarPlayDevice(device) && !CarPlaySettingsUi.isUsbCarPlayEnabled();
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
     * - USB CarPlay = On: activate the wired USB device (clean handover to full Wired CarPlay).
     * - USB CarPlay = Off: charge-only (do nothing; keep Wireless CarPlay running, zero iPod). */
    public static void handleAlreadyActive(TMDeviceControl control, TMDevice device) {
        if (control == null) return;
        if (isWiredCarPlayDevice(device)) {
            if (CarPlaySettingsUi.isUsbCarPlayEnabled()) {
                Log.i(TAG, "USB CarPlay handover: activating wired device over active session");
                control.activateDevice();
            } else {
                Log.i(TAG, "USB CarPlay disabled: keeping USB iPhone charge-only (no iPod)");
            }
            return;
        }
        control.deactivateDevice();
    }

    /** Guard PhysicalDevice.disconnectDevice before calling SI.disconnectDevice(id).
     * For a wired USB CarPlay iPhone that was NEVER connected (previousState != connectedSentinel),
     * SI.disconnectDevice(id) tells smartphone_integrator to hand the iPhone over to media (iPod)
     * via ISmartphoneMedia. Block that iPod fallback so USB stays either full CarPlay or charge-only.
     * Active Wired CarPlay sessions (previousState == connectedSentinel), Wireless CarPlay, and
     * non-CarPlay devices (Android Auto, MirrorLink, CarLife) pass through untouched. */
    public static boolean allowDisconnectDevice(Device device, Object previousState, Object connectedSentinel) {
        if (device != null && device.connectionType == USB
                && (device.connectionMethod & CARPLAY_MASK) != 0) {
            boolean wasConnected = (previousState != null && previousState == connectedSentinel);
            if (!wasConnected) {
                Log.i(TAG, "Blocked idle USB disconnectDevice(id=" + device.deviceID
                    + ") to prevent iPod takeover");
                return false;
            }
        }
        return true;
    }

    /** Called before the initial popup becomes visible, never on Yes/No.
     * Stock handlers still read the checkbox and persist the user's choice.
     * Pre-check "Remember" for wireless CarPlay devices when Wireless CarPlay is enabled. */
    public static void prepareDisclaimer(IContext context, TMDevice device) {
        if (wireless(device) && CarPlaySettingsUi.isWirelessCarPlayEnabled()) {
            context.getChoiceModel(REMEMBER_CHOICE).setValue(1);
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
