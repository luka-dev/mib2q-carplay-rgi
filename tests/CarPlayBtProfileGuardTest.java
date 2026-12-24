import com.luka.carplay.connectivity.CarPlayBtProfileGuard;
import com.luka.carplay.connectivity.CarPlaySettingsUi;
import java.io.File;
import java.io.FileOutputStream;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.List;
import org.dsi.ifc.bluetooth.DSIBluetooth;
import org.dsi.ifc.bluetooth.RequestIncomingService;
import org.dsi.ifc.bluetooth.TrustedDevice;
import org.dsi.ifc.powermanagement.ClampSignal;
import org.dsi.ifc.powermanagement.DSIPowerManagement;

/** Host verification of Per-MAC CarPlay-Only Bluetooth Profile Guard against
 *  the real stock org.dsi.ifc.bluetooth interfaces. */
public final class CarPlayBtProfileGuardTest {
    static final List<String> calls = new ArrayList<String>();

    static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    static void writeFile(File f, String content) throws Exception {
        FileOutputStream out = new FileOutputStream(f);
        try { out.write(content.getBytes("UTF-8")); } finally { out.close(); }
    }

    static DSIBluetooth mockDsi() {
        return (DSIBluetooth) Proxy.newProxyInstance(
            DSIBluetooth.class.getClassLoader(),
            new Class[]{DSIBluetooth.class},
            new InvocationHandler() {
                public Object invoke(Object proxy, Method method, Object[] args) {
                    String name = method.getName();
                    if ("requestDisconnectService".equals(name)) {
                        calls.add("disconnect:" + args[0] + ":" + args[1]);
                    } else if ("requestAcceptIncomingServiceRequest".equals(name)) {
                        calls.add("accept:" + args[0] + ":" + args[1] + ":" + args[2]);
                    } else if ("requestConnectService".equals(name)) {
                        calls.add("connect:" + args[0] + ":" + args[1] + ":" + args[2]);
                    } else if ("setAccessibleMode".equals(name)) {
                        calls.add("accessible:" + args[0]);
                    }
                    return null;
                }
            }
        );
    }

    static TrustedDevice device(String mac, int activeTypes) {
        TrustedDevice d = new TrustedDevice();
        d.deviceAddress = mac;
        d.activeServiceTypes = activeTypes;
        return d;
    }

    static RequestIncomingService incoming(String mac, int svcType) {
        RequestIncomingService r = new RequestIncomingService();
        r.btDeviceAddress = mac;
        r.btServiceType = svcType;
        return r;
    }

    public static void main(String[] args) throws Exception {
        // 1. SDK byte-order reversal matches carplay_control.rs::txt_matches_peer
        check("01:02:03:04:05:06".equals(CarPlayBtProfileGuard.normalizeSdkPeerKey("bt:06:05:04:03:02:01")),
            "SDK byte reversal failed");
        check("DE:AD:BE:EF:00:01".equals(CarPlayBtProfileGuard.normalizeCanonicalMac("de-ad-be-ef-00-01")),
            "hyphen MAC normalization failed");
        check(CarPlayBtProfileGuard.normalizeCanonicalMac("de-ad:be-ef:00-01") == null,
            "mixed separator MAC must be rejected");
        check(CarPlayBtProfileGuard.normalizeSdkPeerKey("bt:00:00:00:00:00:00") == null, "zero MAC must be rejected");
        check(CarPlayBtProfileGuard.normalizeSdkPeerKey("bt:FF:FF:FF:FF:FF:FF") == null, "broadcast MAC must be rejected");

        File dir = File.createTempFile("cp-bt-guard-", "");
        dir.delete();
        dir.mkdir();
        File policy = new File(dir, "wireless_policy.conf");
        File settings = new File(dir, "carplay_settings");
        File fallback = new File(dir, "carplay_bt_fallback");
        File rfcomm = new File(dir, "carplay_rfcomm_active");

        // CarPlay phone A (canonical 01:02:03:04:05:06 -> SDK bt:06:05:04:03:02:01)
        // CarPlay phone B (canonical 11:12:13:14:15:16 -> SDK bt:16:15:14:13:12:11)
        // Denied phone C  (canonical 21:22:23:24:25:26 -> SDK bt:26:25:24:23:22:21)
        // Passenger phone P (AA:BB:CC:DD:EE:FF, not in policy)
        writeFile(policy,
            "version=1\nwireless=1\nusb=1\nauto=1\nbt_guard=1\n"
            + "last_used=bt:06:05:04:03:02:01\n"
            + "known=bt:06:05:04:03:02:01\n"
            + "known=bt:16:15:14:13:12:11\n"
            + "known=bt:26:25:24:23:22:21\n"
            + "denied=bt:26:25:24:23:22:21\n");
        writeFile(settings, "wireless_carplay=1\nbt_carplay_guard=1\n");
        CarPlayBtProfileGuard.configurePathsForTest(
            policy.getPath(), settings.getPath(), fallback.getPath(), rfcomm.getPath());

        check(CarPlayBtProfileGuard.isBlockedDevice("01:02:03:04:05:06"), "last_used must be blocked");
        check(CarPlayBtProfileGuard.isBlockedDevice("11:12:13:14:15:16"), "second known CarPlay phone must be blocked");
        check(!CarPlayBtProfileGuard.isBlockedDevice("21:22:23:24:25:26"), "denied phone must NOT be blocked");
        check(!CarPlayBtProfileGuard.isBlockedDevice("AA:BB:CC:DD:EE:FF"), "passenger non-CarPlay phone must NOT be blocked");

        DSIBluetooth dsi = mockDsi();

        // 2. While CarPlay is NOT active (including during RFCOMM bootstrap):
        //    NEVER reject or disconnect A2DP/HFP/PBAP so BT ACL stays alive for
        //    SDP -> RFCOMM ch 4 -> Wi-Fi CarPlay and BT audio still plays if CarPlay is off.
        CarPlayBtProfileGuard.setCarPlayActiveForTest(0);
        calls.clear();
        CarPlayBtProfileGuard.handleIncomingServiceRequest(dsi,
            incoming("01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SINK), 1, 1000L);
        CarPlayBtProfileGuard.handleIncomingServiceRequest(dsi,
            incoming("01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP), 1, 2000L);
        CarPlayBtProfileGuard.handleIncomingServiceRequest(dsi,
            incoming("AA:BB:CC:DD:EE:FF", DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SINK), 1, 2000L);
        check(calls.isEmpty(), "must not reject BT services before CarPlay activates, got " + calls);

        TrustedDevice[] devs = new TrustedDevice[]{
            device("01:02:03:04:05:06",
                DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE | DSIBluetooth.SERVICETYPE_ADRDL | DSIBluetooth.SERVICETYPE_TELEPHONY_HFP),
            device("AA:BB:CC:DD:EE:FF",
                DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE | DSIBluetooth.SERVICETYPE_ADRDL | DSIBluetooth.SERVICETYPE_TELEPHONY_HFP)
        };
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, devs, 1, 2500L);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, devs, 1, 10000L);
        check(calls.isEmpty(), "must not disconnect BT services before CarPlay activates, got " + calls);

        // Even with RFCOMM active marker, do not tear down BT ACL before CarPlay activates.
        writeFile(rfcomm, "11:12:13:14:15:16\n");
        calls.clear();
        CarPlayBtProfileGuard.handleIncomingServiceRequest(dsi,
            incoming("11:12:13:14:15:16", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP), 1, 10500L);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi,
            new TrustedDevice[]{ device("11:12:13:14:15:16", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP) }, 1, 10600L);
        check(calls.isEmpty(), "must keep BT ACL intact during RFCOMM until CarPlay activates, got " + calls);

        // 3. Once CarPlay IS active: immediately reject & disconnect A2DP, PBAP, and HFP
        //    ONLY for the active CarPlay peer (last_used when rfcomm unset, or rfcommActiveMac
        //    when set) while leaving both passenger phones and non-active known CarPlay phones untouched!
        rfcomm.delete();
        CarPlayBtProfileGuard.setCarPlayActiveForTest(1);
        calls.clear();
        CarPlayBtProfileGuard.handleIncomingServiceRequest(dsi,
            incoming("01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SINK), 1, 50000L);
        CarPlayBtProfileGuard.handleIncomingServiceRequest(dsi,
            incoming("11:12:13:14:15:16", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP), 1, 50000L);
        CarPlayBtProfileGuard.handleIncomingServiceRequest(dsi,
            incoming("AA:BB:CC:DD:EE:FF", DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SINK), 1, 50000L);
        check(calls.size() == 1
                && calls.contains("accept:01:02:03:04:05:06:" + DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SINK + ":false"),
            "CarPlay active must reject ONLY active CarPlay peer (last_used) and spare non-active known/passenger phones, got " + calls);

        calls.clear();
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, devs, 1, 50100L);
        check(calls.size() == 3
                && calls.contains("disconnect:01:02:03:04:05:06:" + DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE)
                && calls.contains("disconnect:01:02:03:04:05:06:" + DSIBluetooth.SERVICETYPE_ADRDL)
                && calls.contains("disconnect:01:02:03:04:05:06:" + DSIBluetooth.SERVICETYPE_TELEPHONY_HFP),
            "CarPlay active must disconnect A2DP, PBAP, and HFP for active CarPlay peer only, got " + calls);

        // Switching rfcomm active peer to phone B targets B and spares A.
        writeFile(rfcomm, "11:12:13:14:15:16\n");
        calls.clear();
        CarPlayBtProfileGuard.handleIncomingServiceRequest(dsi,
            incoming("01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SINK), 1, 50200L);
        CarPlayBtProfileGuard.handleIncomingServiceRequest(dsi,
            incoming("11:12:13:14:15:16", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP), 1, 50200L);
        check(calls.size() == 1
                && calls.contains("accept:11:12:13:14:15:16:" + DSIBluetooth.SERVICETYPE_TELEPHONY_HFP + ":false"),
            "RFCOMM active peer must override last_used, got " + calls);
        rfcomm.delete();

        // 3b. When CarPlay deactivates, disconnected BT profiles are restored cleanly
        //     with stock service roles (A2DP source=65536 -> DEVICEROLE_NONE(0), HFP/PBAP -> DEVICEROLE_PRIO(1)).
        CarPlayBtProfileGuard.setCarPlayActiveForTest(0);
        calls.clear();
        CarPlayBtProfileGuard.restoreDisconnectedProfilesForTest(dsi);
        check(calls.size() == 3
                && calls.contains("connect:01:02:03:04:05:06:" + DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE + ":" + DSIBluetooth.DEVICEROLE_NONE)
                && calls.contains("connect:01:02:03:04:05:06:" + DSIBluetooth.SERVICETYPE_ADRDL + ":" + DSIBluetooth.DEVICEROLE_PRIO)
                && calls.contains("connect:01:02:03:04:05:06:" + DSIBluetooth.SERVICETYPE_TELEPHONY_HFP + ":" + DSIBluetooth.DEVICEROLE_PRIO),
            "CarPlay exit must restore disconnected BT profiles with stock roles, got " + calls);

        // 3c. Device deleted from BT Connection Manager while CarPlay active must NOT be restored on exit.
        CarPlayBtProfileGuard.setCarPlayActiveForTest(1);
        calls.clear();
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, devs, 1, 60000L);
        check(calls.size() == 3, "expected re-disconnect before delete check, got " + calls);
        // Simulate user deleting phone A from BT Connection Manager (only passenger P remains)
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ devs[1] }, 1, 61000L);
        CarPlayBtProfileGuard.setCarPlayActiveForTest(0);
        calls.clear();
        CarPlayBtProfileGuard.restoreDisconnectedProfilesForTest(dsi);
        check(calls.isEmpty(), "deleted BT device must not be restored on CarPlay exit, got " + calls);
        CarPlayBtProfileGuard.setCarPlayActiveForTest(-1);

        // 4. Daemon writes /tmp/carplay_bt_fallback -> unblocked!
        writeFile(fallback, "01:02:03:04:05:06\n");
        check(!CarPlayBtProfileGuard.isBlockedDevice("01:02:03:04:05:06"), "bt_fallback phone must be unblocked");
        check(CarPlayBtProfileGuard.isBlockedDevice("11:12:13:14:15:16"), "other CarPlay phone stays blocked");

        // 5. BT profile guard is always tied to Wireless CarPlay (ignores any legacy bt_carplay_guard=0)!
        writeFile(settings, "wireless_carplay=1\nbt_carplay_guard=0\n");
        check(CarPlayBtProfileGuard.isBlockedDevice("11:12:13:14:15:16"), "wireless_carplay=1 must keep BT guard active");

        // 6. User turns Wireless CarPlay OFF -> all phones unblocked!
        writeFile(settings, "wireless_carplay=0\n");
        check(!CarPlayBtProfileGuard.isBlockedDevice("11:12:13:14:15:16"), "wireless_carplay=0 must unblock all");

        // 7. Brand-new unknown BT phone paired/connected from MMI -> one-shot .probe file written once
        writeFile(settings, "wireless_carplay=1\n");
        CarPlayBtProfileGuard.configurePathsForTest(
            policy.getPath(), settings.getPath(), fallback.getPath(), rfcomm.getPath());
        CarPlayBtProfileGuard.setCarPlayActiveForTest(0);
        File probe = new File(rfcomm.getPath() + ".probe");
        File wake = new File(rfcomm.getPath() + ".wake");
        probe.delete(); wake.delete();

        TrustedDevice newPhone = device("DE:AD:BE:EF:00:01", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ newPhone }, 1, 100000L);
        check(probe.exists(), "unknown BT phone connecting must write one-shot probe file");
        String probeText = new String(java.nio.file.Files.readAllBytes(probe.toPath()), "UTF-8");
        check(probeText.startsWith("DE:AD:BE:EF:00:01 "), "probe file must contain new phone MAC, got: " + probeText);

        // Repeat ATTR_TRUSTEDDEVICES while still connected must NOT re-write probe file
        probe.delete();
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ newPhone }, 1, 101000L);
        check(!probe.exists(), "already-active unknown phone must not spam probe file");

        // Disconnect + immediate reconnect inside 60s cooldown must NOT re-probe
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ device("DE:AD:BE:EF:00:01", 0) }, 1, 102000L);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ newPhone }, 1, 120000L);
        check(!probe.exists(), "unknown phone reconnecting within cooldown must not re-probe");

        // Disconnect + reconnect AFTER 60s cooldown CAN probe again
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ device("DE:AD:BE:EF:00:01", 0) }, 1, 165000L);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ newPhone }, 1, 170000L);
        check(probe.exists(), "unknown phone reconnecting after cooldown should probe once");
        probe.delete();

        // Denied phone must NEVER trigger new-peer probe
        TrustedDevice deniedPhone = device("21:22:23:24:25:26", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ deniedPhone }, 1, 200000L);
        check(!probe.exists(), "denied phone must never trigger new-peer probe");

        // Two unknown phones in the same snapshot: first probes immediately, second is NOT lost
        probe.delete();
        TrustedDevice u1 = device("DE:AD:BE:EF:01:01", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP);
        TrustedDevice u2 = device("DE:AD:BE:EF:02:02", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ u1, u2 }, 1, 210000L);
        check(probe.exists(), "first unknown phone in pair must probe");
        probeText = new String(java.nio.file.Files.readAllBytes(probe.toPath()), "UTF-8");
        check(probeText.startsWith("DE:AD:BE:EF:01:01 "), "expected first unknown phone, got: " + probeText);
        probe.delete();
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ u1, u2 }, 1, 224000L);
        check(probe.exists(), "second unknown phone from same snapshot must probe on next tick");
        probeText = new String(java.nio.file.Files.readAllBytes(probe.toPath()), "UTF-8");
        check(probeText.startsWith("DE:AD:BE:EF:02:02 "), "expected second unknown phone, got: " + probeText);
        probe.delete();

        // 8. CarPlay Bluetooth Discovery Beaconing (AM_GENERAL_ACCESSIBLE=4 while idle, AM_CONNECTABLE_ONLY=3 on CarPlay active)
        CarPlayBtProfileGuard.configurePathsForTest(
            policy.getPath(), settings.getPath(), fallback.getPath(), rfcomm.getPath());
        CarPlayBtProfileGuard.setCarPlayActiveForTest(0);
        calls.clear();
        // BT OFF -> never calls setAccessibleMode
        CarPlayBtProfileGuard.handleBtState(dsi, DSIBluetooth.BTSTATE_OFF, 1, 300000L);
        CarPlayBtProfileGuard.handleAccessibleMode(dsi, DSIBluetooth.AM_CONNECTABLE_ONLY, false, 1, 300000L);
        check(calls.isEmpty(), "BT OFF must never call setAccessibleMode, got " + calls);

        // BT ON + AM_NOT_ACCESSIBLE -> must NOT override AM_NOT_ACCESSIBLE
        CarPlayBtProfileGuard.handleAccessibleMode(dsi, DSIBluetooth.AM_NOT_ACCESSIBLE, false, 1, 300500L);
        CarPlayBtProfileGuard.handleBtState(dsi, DSIBluetooth.BTSTATE_ON, 1, 300600L);
        check(calls.isEmpty(), "AM_NOT_ACCESSIBLE must not be overridden, got " + calls);

        // BT ON + AM_CONNECTABLE_ONLY + wireless ON + idle -> enables AM_GENERAL_ACCESSIBLE (4)
        CarPlayBtProfileGuard.handleAccessibleMode(dsi, DSIBluetooth.AM_CONNECTABLE_ONLY, false, 1, 301000L);
        check(calls.size() == 1 && calls.contains("accessible:" + DSIBluetooth.AM_GENERAL_ACCESSIBLE),
            "BT ON + idle + wireless ON must enable AM_GENERAL_ACCESSIBLE(4), got " + calls);

        // Immediate revert back to AM_CONNECTABLE_ONLY inside throttle window must NOT storm setAccessibleMode(4)
        calls.clear();
        CarPlayBtProfileGuard.handleAccessibleMode(dsi, DSIBluetooth.AM_CONNECTABLE_ONLY, false, 1, 302000L);
        check(calls.isEmpty(), "revert inside throttle window must not storm setAccessibleMode(4), got " + calls);

        // CarPlay activates WHILE setAccessibleMode(4) was in-flight (accessibleMode still 3) -> sends setAccessibleMode(3)!
        CarPlayBtProfileGuard.setCarPlayActiveForTest(1);
        CarPlayBtProfileGuard.syncBeaconMode(dsi, 303000L);
        check(calls.size() == 1 && calls.contains("accessible:" + DSIBluetooth.AM_CONNECTABLE_ONLY),
            "CarPlay active while enable in-flight must send AM_CONNECTABLE_ONLY(3), got " + calls);

        // Stock BT confirms AM_CONNECTABLE_ONLY -> CarPlay disconnects -> re-enables AM_GENERAL_ACCESSIBLE (4)
        calls.clear();
        CarPlayBtProfileGuard.handleAccessibleMode(dsi, DSIBluetooth.AM_CONNECTABLE_ONLY, false, 1, 304000L);
        CarPlayBtProfileGuard.setCarPlayActiveForTest(0);
        CarPlayBtProfileGuard.syncBeaconMode(dsi, 305000L);
        check(calls.size() == 1 && calls.contains("accessible:" + DSIBluetooth.AM_GENERAL_ACCESSIBLE),
            "CarPlay disconnect must re-enable AM_GENERAL_ACCESSIBLE(4), got " + calls);

        // Stock BT 3-minute visibility timeout drops back to AM_CONNECTABLE_ONLY -> re-beacons automatically
        calls.clear();
        CarPlayBtProfileGuard.handleAccessibleMode(dsi, DSIBluetooth.AM_GENERAL_ACCESSIBLE, true, 1, 306000L);
        CarPlayBtProfileGuard.handleAccessibleMode(dsi, DSIBluetooth.AM_CONNECTABLE_ONLY, false, 1, 490000L);
        check(calls.size() == 1 && calls.contains("accessible:" + DSIBluetooth.AM_GENERAL_ACCESSIBLE),
            "stock visibility timeout must re-enable AM_GENERAL_ACCESSIBLE(4), got " + calls);

        // User-initiated visibility (already discoverable before us) is NOT turned off when CarPlay activates
        CarPlayBtProfileGuard.configurePathsForTest(
            policy.getPath(), settings.getPath(), fallback.getPath(), rfcomm.getPath());
        CarPlayBtProfileGuard.setCarPlayActiveForTest(0);
        calls.clear();
        CarPlayBtProfileGuard.handleBtState(dsi, DSIBluetooth.BTSTATE_ON, 1, 500000L);
        CarPlayBtProfileGuard.handleAccessibleMode(dsi, DSIBluetooth.AM_GENERAL_ACCESSIBLE, true, 1, 500000L);
        CarPlayBtProfileGuard.setCarPlayActiveForTest(1);
        CarPlayBtProfileGuard.syncBeaconMode(dsi, 501000L);
        check(calls.isEmpty(), "must not disable user-enabled BT discoverability, got " + calls);

        // 9. Deleting an inactive Wi-Fi peer suppresses immediate new-peer BT probing until BT disconnects
        CarPlayBtProfileGuard.configurePathsForTest(
            policy.getPath(), settings.getPath(), fallback.getPath(), rfcomm.getPath());
        CarPlayBtProfileGuard.setCarPlayActiveForTest(0);
        probe.delete();
        writeFile(policy, "version=1\nwireless=1\nauto=1\n");
        TrustedDevice deletedPhone = device("AA:BB:CC:DD:EE:FF", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP);
        CarPlayBtProfileGuard.suppressNewProbeForMac(null);
        CarPlayBtProfileGuard.suppressNewProbeForMac("bt:FF:EE:DD:CC:BB:AA");
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ deletedPhone }, 1, 600000L);
        check(!probe.exists(), "suppressed deleted phone must not immediately trigger new-peer BT probe");
        String expectedMd5 = com.luka.carplay.core.TransportDevicePolicy.siWirelessUniqueId("bt:FF:EE:DD:CC:BB:AA");
        check("bt:FF:EE:DD:CC:BB:AA".equals(CarPlayBtProfileGuard.findSdkKeyForAddress(expectedMd5)),
            "findSdkKeyForAddress must resolve MD5 digest from live cachedDevices");
        // BT disconnects -> suppression clears -> later BT reconnect triggers fresh one-shot probe
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[0], 1, 601000L);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ deletedPhone }, 1, 670000L);
        check(probe.exists(), "after BT disconnect/reconnect, one-shot probe must work again");
        // An empty snapshot before a deleted phone is seen active must not clear suppression prematurely.
        probe.delete();
        CarPlayBtProfileGuard.suppressNewProbeForMac("bt:22:33:44:55:66:77");
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[0], 1, 670500L);
        TrustedDevice deletedPhone2 = device("77:66:55:44:33:22", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ deletedPhone2 }, 1, 670600L);
        check(!probe.exists(), "suppression must survive empty snapshot before device is seen active");

        // 7. Known fallback peer must wake wireless-daemon on BT reconnect (0 -> active)
        //    without spamming every 15s while staying continuously connected on BT audio.
        writeFile(policy, "wireless=1\nlast_used=bt:06:05:04:03:02:01\nknown=bt:06:05:04:03:02:01\n");
        writeFile(settings, "wireless_carplay=1\n");
        fallback.delete();
        rfcomm.delete();
        probe.delete();
        wake.delete();
        CarPlayBtProfileGuard.configurePathsForTest(
            policy.getAbsolutePath(), settings.getAbsolutePath(),
            fallback.getAbsolutePath(), rfcomm.getAbsolutePath(), null);
        CarPlayBtProfileGuard.setCarPlayActiveForTest(0);
        TrustedDevice primaryPhone = device("01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ primaryPhone }, 1, 700000L);
        check(wake.exists(), "known peer must wake on initial BT connection");
        // Phone falls back to BT while staying connected on BT: must NOT immediately re-wake or spam.
        writeFile(fallback, "01:02:03:04:05:06\n");
        wake.delete();
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ primaryPhone }, 1, 705000L);
        check(!wake.exists(), "entering bt_fallback while staying connected must not immediately re-wake");
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ primaryPhone }, 1, 730000L);
        check(!wake.exists(), "staying continuously in bt_fallback must not spam bt_wake");
        // Phone leaves car (BT disconnects) then returns to car (BT reconnects): must wake once!
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[0], 1, 735000L);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ primaryPhone }, 1, 760000L);
        check(wake.exists(), "fallback peer reconnecting on BT must write bt_wake");
        wake.delete();
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ primaryPhone }, 1, 780000L);
        check(!wake.exists(), "fallback peer must not re-wake every 15s while staying connected");

        // Standby/BT OFF clears activeKnownBtMacs even without an intermediate empty TrustedDevice[] list
        CarPlayBtProfileGuard.handleBtState(dsi, DSIBluetooth.BTSTATE_OFF, 1, 785000L);
        CarPlayBtProfileGuard.handleBtState(dsi, DSIBluetooth.BTSTATE_ON, 1, 786000L);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ primaryPhone }, 1, 790000L);
        check(wake.exists(), "fallback peer must wake after BTSTATE_OFF -> BTSTATE_ON even without empty TrustedDevice snapshot");

        // MMI standby: no BT wake while asleep (uap0 is down); POWERSTATE_ON leaves standby.
        wake.delete();
        CarPlayBtProfileGuard.handlePowerManagementState(DSIPowerManagement.POWERSTATE_STANDBY, 1, 791000L);
        check(CarPlayBtProfileGuard.isPowerStandby(), "POWERSTATE_STANDBY must enter MMI standby");
        check(CarPlaySettingsUi.isPowerStandby(), "standby must be published in the :19811 daemon snapshot");
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[0], 1, 792000L);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ primaryPhone }, 1, 793000L);
        check(!wake.exists(), "BT reconnect during MMI standby must not write bt_wake");
        CarPlayBtProfileGuard.handlePowerManagementState(DSIPowerManagement.POWERSTATE_ON, 1, 794000L);
        check(!CarPlayBtProfileGuard.isPowerStandby() && !CarPlaySettingsUi.isPowerStandby(),
            "POWERSTATE_ON must leave MMI standby");
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ primaryPhone }, 1, 795000L);
        check(wake.exists(), "first BT snapshot after wake must signal the phone suppressed during standby");
        wake.delete();

        // 8. Standby/OFF -> ON and ClampS false -> true and BTSTATE_OFF -> ON send debounced wake events.
        final List<String> wakeEvents = new ArrayList<String>();
        CarPlayBtProfileGuard.setWakeEventSinkForTest(new CarPlayBtProfileGuard.WakeEventSink() {
            public void onWakeEvent(String payload) {
                wakeEvents.add(payload);
            }
        });
        // Initial baseline callbacks must NOT spuriously emit wake.
        CarPlayBtProfileGuard.handlePowerManagementState(DSIPowerManagement.POWERSTATE_ON, 1, 800000L);
        CarPlayBtProfileGuard.handleClampSignal(new ClampSignal(true, true, false, false), 1, 800000L);
        CarPlayBtProfileGuard.handleBtState(dsi, DSIBluetooth.BTSTATE_ON, 1, 800000L);
        check(wakeEvents.isEmpty(), "initial cold-boot baseline states must not emit wake");

        // Drop to standby + clampS off
        CarPlayBtProfileGuard.handlePowerManagementState(DSIPowerManagement.POWERSTATE_STANDBY, 1, 810000L);
        CarPlayBtProfileGuard.handleClampSignal(new ClampSignal(false, false, false, false), 1, 810000L);
        CarPlayBtProfileGuard.handleBtState(dsi, DSIBluetooth.BTSTATE_OFF, 1, 810000L);
        check(wakeEvents.isEmpty(), "entering standby/off must not emit wake");
        check(CarPlayBtProfileGuard.isPowerStandby(), "standby must be tracked");

        // Ignition / door wake: ClampS 0->1 + POWERSTATE_STANDBY->ON + BTSTATE_OFF->ON within 2s debounce = 1 wake
        CarPlayBtProfileGuard.handleClampSignal(new ClampSignal(true, false, false, false), 1, 820000L);
        check(!CarPlayBtProfileGuard.isPowerStandby() && !CarPlaySettingsUi.isPowerStandby(),
            "ClampS 0->1 must leave standby before POWERSTATE_ON arrives");
        CarPlayBtProfileGuard.handlePowerManagementState(DSIPowerManagement.POWERSTATE_ON, 1, 820200L);
        CarPlayBtProfileGuard.handleBtState(dsi, DSIBluetooth.BTSTATE_ON, 1, 820400L);
        check(wakeEvents.size() == 1 && "wake=power\n---\n".equals(wakeEvents.get(0)),
            "clustered wake transitions must emit exactly one wake=power event, got " + wakeEvents);

        // Later Standby -> ON alone after throttle window emits wake=power
        wakeEvents.clear();
        CarPlayBtProfileGuard.handlePowerManagementState(DSIPowerManagement.POWERSTATE_STANDBY_RESTRICTED, 1, 830000L);
        CarPlayBtProfileGuard.handlePowerManagementState(DSIPowerManagement.POWERSTATE_ON, 1, 835000L);
        check(wakeEvents.size() == 1 && "wake=power\n---\n".equals(wakeEvents.get(0)),
            "standby_restricted -> ON must emit wake=power, got " + wakeEvents);

        // Later BT OFF -> ON alone emits wake=bt
        wakeEvents.clear();
        CarPlayBtProfileGuard.handleBtState(dsi, DSIBluetooth.BTSTATE_OFF, 1, 840000L);
        CarPlayBtProfileGuard.handleBtState(dsi, DSIBluetooth.BTSTATE_ON, 1, 845000L);
        check(wakeEvents.size() == 1 && "wake=bt\n---\n".equals(wakeEvents.get(0)),
            "BT OFF -> ON must emit wake=bt, got " + wakeEvents);

        // Wireless disabled: wake transitions are suppressed
        wakeEvents.clear();
        writeFile(settings, "wireless_carplay=0\n");
        CarPlayBtProfileGuard.onSettingsChanged();
        CarPlayBtProfileGuard.handlePowerManagementState(DSIPowerManagement.POWERSTATE_STANDBY, 1, 850000L);
        CarPlayBtProfileGuard.handlePowerManagementState(DSIPowerManagement.POWERSTATE_ON, 1, 855000L);
        check(wakeEvents.isEmpty(), "wireless_carplay=0 must suppress wake events, got " + wakeEvents);
        CarPlayBtProfileGuard.setWakeEventSinkForTest(null);

        // 10. MMI-initiated pairing fixes:
        //   a) Boot baseline offline phone (active==0) must NOT probe, while a newly paired phone
        //      added after baseline WITH active==0 MUST probe once and not spam.
        //   b) Unseen forgottenBtMacs entry (deleted while BT disconnected) expires after 15s
        //      so a later fresh MMI re-pairing still triggers CarPlay.
        //   c) Brand-new phone paired while another CarPlay session is active gets probed on
        //      onCarPlayDeactivated().
        writeFile(policy, "version=1\nwireless=1\nauto=1\nknown=bt:06:05:04:03:02:01\n");
        writeFile(settings, "wireless_carplay=1\n");
        CarPlayBtProfileGuard.configurePathsForTest(
            policy.getPath(), settings.getPath(), fallback.getPath(), rfcomm.getPath());
        CarPlayBtProfileGuard.setCarPlayActiveForTest(0);
        probe.delete(); wake.delete();

        // 10a: Baseline snapshot has an offline non-CarPlay phone -> must NOT probe
        TrustedDevice oldOffline = device("CA:FE:BA:BE:00:01", 0);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ oldOffline }, 1, 900000L);
        check(!probe.exists(), "boot baseline offline phone (active==0) must not trigger probe");

        // Brand-new phone paired from MMI enters ATTR_TRUSTEDDEVICES with active==0 -> MUST probe once
        TrustedDevice newOfflinePair = device("CA:FE:BA:BE:00:02", 0);
        CarPlayBtProfileGuard.handleTrustedDevices(
            dsi, new TrustedDevice[]{ oldOffline, newOfflinePair }, 1, 901000L);
        check(probe.exists(), "newly paired MMI phone with active==0 must trigger probe");
        probeText = new String(java.nio.file.Files.readAllBytes(probe.toPath()), "UTF-8");
        check(probeText.startsWith("CA:FE:BA:BE:00:02 "), "expected newly paired MAC, got: " + probeText);
        probe.delete();
        // Repeat snapshot while still active==0 must NOT re-probe
        CarPlayBtProfileGuard.handleTrustedDevices(
            dsi, new TrustedDevice[]{ oldOffline, newOfflinePair }, 1, 902000L);
        check(!probe.exists(), "already-probed offline new pair must not re-probe");

        // 10b: Unseen forgottenBtMacs expires after FORGOTTEN_UNSEEN_TTL_MS (15s)
        CarPlayBtProfileGuard.suppressNewProbeForMac("bt:03:00:BE:BA:FE:CA");
        CarPlayBtProfileGuard.handleTrustedDevices(
            dsi, new TrustedDevice[]{ oldOffline, newOfflinePair }, 1, 910000L);
        // After 16s (>= 15s TTL), fresh MMI re-pairing of CA:FE:BA:BE:00:03 must probe!
        TrustedDevice repairedPhone = device("CA:FE:BA:BE:00:03", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP);
        CarPlayBtProfileGuard.handleTrustedDevices(
            dsi, new TrustedDevice[]{ oldOffline, newOfflinePair, repairedPhone }, 1, 926000L);
        check(probe.exists(), "expired unseen forgottenBtMacs must allow fresh MMI re-pairing probe");
        probeText = new String(java.nio.file.Files.readAllBytes(probe.toPath()), "UTF-8");
        check(probeText.startsWith("CA:FE:BA:BE:00:03 "), "expected re-paired MAC, got: " + probeText);
        probe.delete();

        // 10c: Phone paired from MMI while another CarPlay session is active -> probed on onCarPlayDeactivated()
        CarPlayBtProfileGuard.setActiveDsiForTest(dsi);
        CarPlayBtProfileGuard.setCarPlayActiveForTest(1);
        TrustedDevice pairedDuringCp = device("CA:FE:BA:BE:00:04", 0);
        CarPlayBtProfileGuard.handleTrustedDevices(
            dsi, new TrustedDevice[]{ oldOffline, newOfflinePair, repairedPhone, pairedDuringCp }, 1, 930000L);
        check(!probe.exists(), "must not probe while another CarPlay session is active");
        CarPlayBtProfileGuard.setCarPlayActiveForTest(0);
        CarPlayBtProfileGuard.onCarPlayDeactivated();
        check(probe.exists(), "onCarPlayDeactivated must probe brand-new phone paired during CarPlay");
        probeText = new String(java.nio.file.Files.readAllBytes(probe.toPath()), "UTF-8");
        check(probeText.startsWith("CA:FE:BA:BE:00:04 "), "expected deferred new pair MAC, got: " + probeText);
        probe.delete();

        // 10d: Known CarPlay phone freshly re-paired from MMI with active==0 triggers bt_wake
        wake.delete();
        TrustedDevice knownRepaired = device("01:02:03:04:05:06", 0);
        CarPlayBtProfileGuard.handleTrustedDevices(
            dsi, new TrustedDevice[]{ oldOffline, knownRepaired }, 1, 940000L);
        check(wake.exists(), "known phone freshly re-paired from MMI with active==0 must signal bt_wake");
        wake.delete();

        // 11: Superseded restore/recheck TimerTasks and shared graceTimer replacement preserving sibling job
        {
            java.lang.reflect.Field fLock = CarPlayBtProfileGuard.class.getDeclaredField("LOCK");
            fLock.setAccessible(true);
            Object btLock = fLock.get(null);
            java.lang.reflect.Field fPending = CarPlayBtProfileGuard.class.getDeclaredField("pendingRestoreTask");
            fPending.setAccessible(true);
            java.lang.reflect.Field fPendingRecheck = CarPlayBtProfileGuard.class.getDeclaredField("pendingRecheckTask");
            fPendingRecheck.setAccessible(true);
            java.lang.reflect.Field fNextRecheck = CarPlayBtProfileGuard.class.getDeclaredField("nextRecheckAtMs");
            fNextRecheck.setAccessible(true);
            java.lang.reflect.Field fDisc = CarPlayBtProfileGuard.class.getDeclaredField("disconnectedDevices");
            fDisc.setAccessible(true);
            java.lang.reflect.Field fTimer = CarPlayBtProfileGuard.class.getDeclaredField("graceTimer");
            fTimer.setAccessible(true);
            java.lang.reflect.Method mSchedRestore = CarPlayBtProfileGuard.class.getDeclaredMethod("scheduleRestoreLocked");
            mSchedRestore.setAccessible(true);
            java.lang.reflect.Method mSchedRecheck = CarPlayBtProfileGuard.class.getDeclaredMethod(
                "scheduleRecheckLocked", new Class[]{ DSIBluetooth.class, Long.TYPE });
            mSchedRecheck.setAccessible(true);

            try {
                calls.clear();
                fallback.delete();
                writeFile(policy, "version=1\nwireless=1\nauto=1\nbt_guard=1\nlast_used=bt:06:05:04:03:02:01\nknown=bt:06:05:04:03:02:01\n");
                writeFile(rfcomm, "01:02:03:04:05:06\n");
                CarPlayBtProfileGuard.configurePathsForTest(
                    policy.getPath(), settings.getPath(), fallback.getPath(), rfcomm.getPath());
                CarPlayBtProfileGuard.setActiveDsiForTest(dsi);
                CarPlayBtProfileGuard.setCarPlayActiveForTest(1);
                TrustedDevice cpPeer = device("01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP);
                CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ cpPeer }, 1, 950000L);
                rfcomm.delete();
                CarPlayBtProfileGuard.setCarPlayActiveForTest(0);

                // Controlled Timer stub that never fires asynchronously during synchronous assertions
                java.util.Timer noopTimer = new java.util.Timer(true) {
                    public void schedule(java.util.TimerTask t, long delay) { /* held */ }
                };
                java.util.TimerTask staleTask;
                java.util.TimerTask newerTask;
                synchronized (btLock) {
                    java.util.Timer prev = (java.util.Timer) fTimer.get(null);
                    if (prev != null) prev.cancel();
                    fTimer.set(null, noopTimer);
                    mSchedRestore.invoke(null);
                    staleTask = (java.util.TimerTask) fPending.get(null);
                    check(staleTask != null, "first scheduleRestoreLocked must set pendingRestoreTask");
                    mSchedRestore.invoke(null);
                    newerTask = (java.util.TimerTask) fPending.get(null);
                    check(newerTask != null && newerTask != staleTask, "second scheduleRestoreLocked must replace pendingRestoreTask");
                }
                calls.clear();
                staleTask.run();
                check(calls.isEmpty(), "superseded restore task must not invoke requestConnectService, got " + calls);
                synchronized (btLock) {
                    java.util.Map discMap = (java.util.Map) fDisc.get(null);
                    check(!discMap.isEmpty(), "superseded restore task must not consume disconnectedDevices");
                }

                // 12a: Recheck failure on shared graceTimer must preserve & rearm pending restore job
                final int[] schedCount = {0};
                java.util.Timer failOnSecond = new java.util.Timer(true) {
                    public void schedule(java.util.TimerTask t, long delay) {
                        if (++schedCount[0] >= 2) throw new IllegalStateException("injected fail on second");
                    }
                };
                java.util.TimerTask oldRestoreBeforeFail;
                java.util.TimerTask rearmedRestore;
                java.util.TimerTask rearmedRecheck;
                synchronized (btLock) {
                    java.util.Timer prev = (java.util.Timer) fTimer.get(null);
                    if (prev != null) prev.cancel();
                    fTimer.set(null, failOnSecond);
                    mSchedRestore.invoke(null);
                    oldRestoreBeforeFail = (java.util.TimerTask) fPending.get(null);
                    Boolean ok = (Boolean) mSchedRecheck.invoke(null, new Object[]{ dsi, new Long(10000L) });
                    check(Boolean.TRUE.equals(ok), "recheck must recover via graceTimer replacement");
                    rearmedRestore = (java.util.TimerTask) fPending.get(null);
                    rearmedRecheck = (java.util.TimerTask) fPendingRecheck.get(null);
                    check(fTimer.get(null) != failOnSecond && fTimer.get(null) != null,
                        "graceTimer must be replaced after failure");
                    check(rearmedRestore != null && rearmedRestore != oldRestoreBeforeFail,
                        "pending restore must be rearmed with a fresh task on the replacement timer");
                    check(rearmedRecheck != null, "recheck task must be armed on replacement timer");
                }

                // 12b: Reverse order — restore on a cancelled timer with an armed recheck must preserve & rearm recheck
                java.util.Timer dead = new java.util.Timer(true);
                dead.cancel();
                synchronized (btLock) {
                    java.util.Timer prev = (java.util.Timer) fTimer.get(null);
                    if (prev != null) prev.cancel();
                    fTimer.set(null, dead);
                    long savedRecheckAt = ((Long) fNextRecheck.get(null)).longValue();
                    check(savedRecheckAt > 0L, "recheck deadline must be set before reverse test");
                    mSchedRestore.invoke(null);
                    check(fTimer.get(null) != dead && fTimer.get(null) != null,
                        "cancelled graceTimer must be replaced");
                    newerTask = (java.util.TimerTask) fPending.get(null);
                    java.util.TimerTask preservedRecheck = (java.util.TimerTask) fPendingRecheck.get(null);
                    check(newerTask != null, "scheduleRestoreLocked must recover after cancelled timer");
                    check(preservedRecheck != null && preservedRecheck != rearmedRecheck,
                        "sibling recheck must be rearmed on replacement timer");
                    java.util.Timer cur = (java.util.Timer) fTimer.get(null);
                    if (cur != null) cur.cancel();
                    fTimer.set(null, null);
                }
                // Stale pre-replacement restore task must be a no-op; active newerTask restores HFP
                calls.clear();
                oldRestoreBeforeFail.run();
                check(calls.isEmpty(), "old pre-replacement restore task must be ignored, got " + calls);
                newerTask.run();
                check(calls.contains("connect:01:02:03:04:05:06:" + DSIBluetooth.SERVICETYPE_TELEPHONY_HFP + ":1"),
                    "active restore task must restore HFP profile, got " + calls);
            } finally {
                synchronized (btLock) {
                    java.util.Timer cur = (java.util.Timer) fTimer.get(null);
                    if (cur != null) cur.cancel();
                    fTimer.set(null, null);
                    fPending.set(null, null);
                    fPendingRecheck.set(null, null);
                    fNextRecheck.set(null, new Long(0L));
                }
            }
        }

        probe.delete(); wake.delete();
        policy.delete(); settings.delete(); fallback.delete(); rfcomm.delete(); dir.delete();
        System.out.println("CarPlayBtProfileGuardTest: PASS (MAC reversal, idle BT ACL preserved, CarPlay-active A2DP/PBAP/HFP block, bt_fallback wake/non-spam, passenger exemption, MMI toggles, new-phone probe, BT beacon, power/BT wake, MMI pairing edge cases, superseded restore & dead timer recovery)");
    }
}
