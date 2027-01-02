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

        // The log follows what is really connected on the CarPlay phone, and only there.
        java.lang.reflect.Field fLogged = CarPlayBtProfileGuard.class.getDeclaredField("loggedActiveServices");
        fLogged.setAccessible(true);
        java.util.Map logged = (java.util.Map) fLogged.get(null);
        check(new Integer(DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE | DSIBluetooth.SERVICETYPE_ADRDL
            | DSIBluetooth.SERVICETYPE_TELEPHONY_HFP).equals(logged.get("01:02:03:04:05:06")),
            "active services of the CarPlay phone must be tracked, got " + logged);
        check(!logged.containsKey("AA:BB:CC:DD:EE:FF"), "a passenger phone must not be logged, got " + logged);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{
            device("01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE) }, 1, 10100L);
        check(new Integer(DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE).equals(logged.get("01:02:03:04:05:06")),
            "a dropped service must be tracked, got " + logged);
        check(calls.isEmpty(), "logging must not touch BT services, got " + calls);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, devs, 1, 10200L);

        // Even with RFCOMM active marker, do not tear down BT ACL before CarPlay activates.
        writeFile(rfcomm, "11:12:13:14:15:16\n");
        calls.clear();
        CarPlayBtProfileGuard.handleIncomingServiceRequest(dsi,
            incoming("11:12:13:14:15:16", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP), 1, 10500L);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi,
            new TrustedDevice[]{ device("11:12:13:14:15:16", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP) }, 1, 10600L);
        check(calls.isEmpty(), "must keep BT ACL intact during RFCOMM until CarPlay activates, got " + calls);

        // 2b. A wireless session is starting with hands-free up: the profiles go as soon as
        //     RFCOMM holds the ACL, so the links are gone before the music starts.
        int a2dp = DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE;
        int pbap = DSIBluetooth.SERVICETYPE_ADRDL;
        int hfp = DSIBluetooth.SERVICETYPE_TELEPHONY_HFP;
        String me = "01:02:03:04:05:06";
        CarPlayBtProfileGuard.setActiveDsiForTest(dsi);
        CarPlayBtProfileGuard.setWirelessStartingForTest(true);
        rfcomm.delete();
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ device(me, a2dp | hfp) }, 1,
            System.currentTimeMillis());
        check(calls.isEmpty(), "no early drop before RFCOMM is open, got " + calls);
        writeFile(rfcomm, me + "\n");
        Thread.sleep(900L);                 /* the recheck timer finds the RFCOMM marker */
        check(calls.contains("disconnect:" + me + ":" + a2dp) && calls.contains("disconnect:" + me + ":" + hfp)
            && calls.size() == 2, "hands-free and music must go early, got " + calls);
        calls.clear();
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ device(me, pbap) }, 1,
            System.currentTimeMillis());
        check(calls.contains("disconnect:" + me + ":" + pbap) && calls.size() == 1,
            "a profile that comes up after the early drop must go too, got " + calls);
        calls.clear();
        CarPlayBtProfileGuard.handleIncomingServiceRequest(dsi, incoming(me, hfp), 1, System.currentTimeMillis());
        check(calls.contains("accept:" + me + ":" + hfp + ":false"), "hands-free must stay away, got " + calls);
        calls.clear();
        CarPlayBtProfileGuard.restoreDisconnectedProfilesForTest(dsi);
        check(calls.isEmpty(), "no restore while the session is starting, got " + calls);
        // The start never finishes: the window closes, the phone gets everything back once.
        CarPlayBtProfileGuard.handleIncomingServiceRequest(dsi, incoming(me, hfp), 1,
            System.currentTimeMillis() + 16000L);
        check(calls.isEmpty(), "must not reject after the window, got " + calls);
        CarPlayBtProfileGuard.setWirelessStartingForTest(false);
        rfcomm.delete();
        CarPlayBtProfileGuard.restoreDisconnectedProfilesForTest(dsi);
        check(calls.size() == 3 && calls.contains("connect:" + me + ":" + hfp + ":" + DSIBluetooth.DEVICEROLE_PRIO),
            "a start that ends must give the profiles back, got " + calls);
        calls.clear();
        CarPlayBtProfileGuard.onCarPlayDeactivated();
        // 2c. Reconnect after an MMI off and on: what the last session dropped is not given back
        //     while the next one starts (car log: it was, and closed on top of the music).
        Thread.sleep(3100L);                /* past the throttle of the requests above */
        CarPlayBtProfileGuard.setCarPlayActiveForTest(1);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ device(me, a2dp | hfp) }, 1,
            System.currentTimeMillis());
        check(calls.size() == 2, "both must go in the session, got " + calls);
        check(CarPlayBtProfileGuard.areServicesLeaving(), "the music must wait for them");
        calls.clear();
        Thread.sleep(CarPlayBtProfileGuard.DISCONNECT_FIRST_VERIFY_DELAY_MS + 400L);
        check(calls.contains("disconnect:" + me + ":" + a2dp), "a request without effect is repeated, got " + calls);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ device(me, 0),
            device("AA:BB:CC:DD:EE:FF", a2dp) }, 1, System.currentTimeMillis());
        check(!CarPlayBtProfileGuard.areServicesLeaving(), "closed, and a passenger's phone does not count");
        calls.clear();
        CarPlayBtProfileGuard.setCarPlayActiveForTest(0);
        CarPlayBtProfileGuard.setWirelessStartingForTest(true);
        CarPlayBtProfileGuard.onCarPlayDeactivated();
        Thread.sleep(5300L);                /* past the restore delay */
        check(calls.isEmpty(), "nothing is restored into a starting session, got " + calls);
        CarPlayBtProfileGuard.setWirelessStartingForTest(false);
        check(!CarPlayBtProfileGuard.areServicesLeaving(), "no session, nothing to wait for");
        rfcomm.delete();
        Thread.sleep(5300L);
        check(calls.contains("connect:" + me + ":" + hfp + ":" + DSIBluetooth.DEVICEROLE_PRIO),
            "a start that ends gives them back, got " + calls);
        calls.clear();
        // Music only, or another phone's RFCOMM: nothing goes early.
        CarPlayBtProfileGuard.setWirelessStartingForTest(true);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ device(me, a2dp) }, 1,
            System.currentTimeMillis() + 5000L);
        check(calls.isEmpty(), "music alone must wait for ACTIVE, got " + calls);
        writeFile(rfcomm, "11:12:13:14:15:16\n");
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ device(me, a2dp | hfp) }, 1,
            System.currentTimeMillis() + 5000L);
        check(calls.isEmpty(), "another phone's RFCOMM must not drop this one, got " + calls);
        CarPlayBtProfileGuard.setWirelessStartingForTest(false);
        CarPlayBtProfileGuard.configurePathsForTest(
            policy.getPath(), settings.getPath(), fallback.getPath(), rfcomm.getPath());
        CarPlayBtProfileGuard.setCarPlayActiveForTest(0);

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
                    fPendingRecheck.set(null, null);     /* the repeat of an earlier drop */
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

                // 13: Restore deferral during RFCOMM/ACTIVATING, immediate restore on fallback/wireless=0,
                //     no restore on denied/deleted, and bounded MAX_RESTORE_DEFERRALS cap for stale RFCOMM.
                {
                    java.lang.reflect.Field fDeferrals = CarPlayBtProfileGuard.class.getDeclaredField("restoreDeferralCount");
                    fDeferrals.setAccessible(true);
                    java.util.Timer holdTimer = new java.util.Timer(true) {
                        public void schedule(java.util.TimerTask t, long delay) { /* held */ }
                    };
                    CarPlayBtProfileGuard.configurePathsForTest(
                        policy.getPath(), settings.getPath(), fallback.getPath(), rfcomm.getPath());
                    CarPlayBtProfileGuard.setActiveDsiForTest(dsi);
                    CarPlayBtProfileGuard.setCarPlayActiveForTest(1);
                    synchronized (btLock) {
                        java.util.Timer prev = (java.util.Timer) fTimer.get(null);
                        if (prev != null) prev.cancel();
                        fTimer.set(null, holdTimer);
                    }
                    TrustedDevice cpBoth = device("01:02:03:04:05:06",
                        DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE | DSIBluetooth.SERVICETYPE_TELEPHONY_HFP);
                    CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ cpBoth }, 1, 960000L);
                    // Session drops briefly and daemon immediately redials RFCOMM
                    writeFile(rfcomm, "01:02:03:04:05:06\n");
                    CarPlayBtProfileGuard.setCarPlayActiveForTest(0);
                    CarPlayBtProfileGuard.onCarPlayDeactivated();
                    java.util.TimerTask deferredRestore;
                    synchronized (btLock) {
                        deferredRestore = (java.util.TimerTask) fPending.get(null);
                    }
                    check(deferredRestore != null, "onCarPlayDeactivated must arm restore task");
                    calls.clear();
                    deferredRestore.run();
                    check(calls.isEmpty(), "restore must defer while peer RFCOMM is active, got " + calls);
                    java.util.TimerTask rearmedRestoreAfterDefer;
                    synchronized (btLock) {
                        rearmedRestoreAfterDefer = (java.util.TimerTask) fPending.get(null);
                        check(!((java.util.Map) fDisc.get(null)).isEmpty(),
                            "deferred peer must remain in disconnectedDevices");
                    }
                    check(rearmedRestoreAfterDefer != null && rearmedRestoreAfterDefer != deferredRestore,
                        "deferred restore must re-arm restore timer so aborted reconnect still recovers");

                    // 13b: Daemon writes bt_fallback WHILE keeping RFCOMM alive -> MUST restore immediately!
                    writeFile(fallback, "01:02:03:04:05:06\n");
                    rearmedRestoreAfterDefer.run();
                    check(calls.contains("connect:01:02:03:04:05:06:" + DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE + ":0")
                            && calls.contains("connect:01:02:03:04:05:06:" + DSIBluetooth.SERVICETYPE_TELEPHONY_HFP + ":1"),
                        "bt_fallback peer must restore immediately even while RFCOMM stays open, got " + calls);
                    fallback.delete();

                    // 13c: Stale RFCOMM file must NOT spin forever — restores cleanly once MAX_RESTORE_DEFERRALS reached
                    CarPlayBtProfileGuard.setCarPlayActiveForTest(1);
                    calls.clear();
                    CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ cpBoth }, 1, 965000L);
                    writeFile(rfcomm, "01:02:03:04:05:06\n");
                    CarPlayBtProfileGuard.setCarPlayActiveForTest(0);
                    CarPlayBtProfileGuard.onCarPlayDeactivated();
                    calls.clear();
                    for (int k = 0; k < CarPlayBtProfileGuard.MAX_RESTORE_DEFERRALS; k++) {
                        java.util.TimerTask t;
                        synchronized (btLock) { t = (java.util.TimerTask) fPending.get(null); }
                        check(t != null, "expected re-armed restore task at deferral " + k);
                        t.run();
                        check(calls.isEmpty(), "expected deferral at step " + k + ", got " + calls);
                    }
                    java.util.TimerTask finalRestore;
                    synchronized (btLock) { finalRestore = (java.util.TimerTask) fPending.get(null); }
                    check(finalRestore != null, "final restore task must be armed at cap");
                    finalRestore.run();
                    check(calls.contains("connect:01:02:03:04:05:06:" + DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE + ":0"),
                        "stale RFCOMM must stop deferring at MAX_RESTORE_DEFERRALS and restore BT, got " + calls);
                    synchronized (btLock) {
                        check(fPending.get(null) == null && ((java.util.Map) fDisc.get(null)).isEmpty(),
                            "restore loop must terminate cleanly after cap");
                    }
                    rfcomm.delete();
                }

                // 14: Dedicated disconnect retry slot, backoff enforcement against unsolicited
                //     ATTR_TRUSTEDDEVICES, serialized retry, RESULT_OK ack suppression, live active==0
                //     and peer-absent reset, RESULT_INTERMEDIATE/SERVICETYPE_ALL/backward-clock/sibling recovery.
                {
                    java.lang.reflect.Field fFailCount = CarPlayBtProfileGuard.class.getDeclaredField("disconnectFailureCount");
                    fFailCount.setAccessible(true);
                    java.lang.reflect.Field fPendDisc = CarPlayBtProfileGuard.class.getDeclaredField("pendingDisconnectTask");
                    fPendDisc.setAccessible(true);
                    java.lang.reflect.Field fNextDisc = CarPlayBtProfileGuard.class.getDeclaredField("nextDisconnectAtMs");
                    fNextDisc.setAccessible(true);
                    java.lang.reflect.Field fSerialized = CarPlayBtProfileGuard.class.getDeclaredField("disconnectSerialized");
                    fSerialized.setAccessible(true);
                    final long[] lastDelay = { -1L };
                    java.util.Timer holdTimer = new java.util.Timer(true) {
                        public void schedule(java.util.TimerTask t, long delay) { lastDelay[0] = delay; }
                    };
                    rfcomm.delete();
                    fallback.delete();
                    CarPlayBtProfileGuard.configurePathsForTest(
                        policy.getPath(), settings.getPath(), fallback.getPath(), rfcomm.getPath());
                    CarPlayBtProfileGuard.setActiveDsiForTest(dsi);
                    CarPlayBtProfileGuard.setCarPlayActiveForTest(1);
                    synchronized (btLock) {
                        java.util.Timer prev = (java.util.Timer) fTimer.get(null);
                        if (prev != null) prev.cancel();
                        fTimer.set(null, holdTimer);
                    }

                    long t0 = System.currentTimeMillis();
                    calls.clear();
                    TrustedDevice cpBoth = device("01:02:03:04:05:06",
                        DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE | DSIBluetooth.SERVICETYPE_TELEPHONY_HFP);
                    CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ cpBoth }, 1, t0);
                    check(calls.size() == 2, "initial pass must send both active blocked services, got " + calls);
                    java.util.TimerTask verifyTask;
                    synchronized (btLock) {
                        verifyTask = (java.util.TimerTask) fPendDisc.get(null);
                    }
                    check(verifyTask != null, "initial disconnect must arm dedicated pendingDisconnectTask");
                    check(lastDelay[0] == CarPlayBtProfileGuard.DISCONNECT_FIRST_VERIFY_DELAY_MS,
                        "expected verify delay " + CarPlayBtProfileGuard.DISCONNECT_FIRST_VERIFY_DELAY_MS + ", got " + lastDelay[0]);

                    // 14a: General recheck (e.g. beacon/wake) must NOT clobber pendingDisconnectTask!
                    synchronized (btLock) {
                        mSchedRecheck.invoke(null, new Object[]{ dsi, new Long(10000L) });
                        check(fPendDisc.get(null) == verifyTask,
                            "general recheck must never overwrite dedicated pendingDisconnectTask");
                    }

                    // 14b: RESULT_INTERMEDIATE, null/wrong DSI, passenger MAC, and unrelated SPP service must be ignored
                    CarPlayBtProfileGuard.handleDisconnectServiceResponse(
                        dsi, "01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE,
                        DSIBluetooth.RESULT_INTERMEDIATE, t0 + 50L);
                    CarPlayBtProfileGuard.handleDisconnectServiceResponse(
                        null, "01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE,
                        DSIBluetooth.RESULT_ERROR_GENERAL, t0 + 50L);
                    CarPlayBtProfileGuard.handleDisconnectServiceResponse(
                        mockDsi(), "01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE,
                        DSIBluetooth.RESULT_ERROR_GENERAL, t0 + 50L);
                    CarPlayBtProfileGuard.handleDisconnectServiceResponse(
                        dsi, "AA:BB:CC:DD:EE:FF", DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE,
                        DSIBluetooth.RESULT_ERROR_GENERAL, t0 + 50L);
                    CarPlayBtProfileGuard.handleDisconnectServiceResponse(
                        dsi, "01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_SPP,
                        DSIBluetooth.RESULT_ERROR_GENERAL, t0 + 50L);
                    synchronized (btLock) {
                        check(Boolean.FALSE.equals(fSerialized.get(null)),
                            "intermediate/null/wrong-dsi/passenger/SPP responses must not enter serialized retry");
                    }

                    // 14c: Simulate btstack rejecting both via SERVICETYPE_ALL (-1) or per-bit errors
                    //      Stamp error backoff relative to t0 - 2000 so backoff expires immediately when retry runs,
                    //      first verifying unsolicited ATTR_TRUSTEDDEVICES inside the 2s backoff is suppressed!
                    CarPlayBtProfileGuard.handleDisconnectServiceResponse(
                        dsi, "01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_ALL,
                        DSIBluetooth.RESULT_ERROR_GENERAL, t0 + 100L);
                    calls.clear();
                    CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ cpBoth }, 1, t0 + 500L);
                    check(calls.isEmpty(),
                        "unsolicited ATTR_TRUSTEDDEVICES inside 2s error backoff must not storm disconnects, got " + calls);

                    // Backdate error stamp by 2.5s so wall-clock retryTask1.run() is past the 2s backoff
                    CarPlayBtProfileGuard.handleDisconnectServiceResponse(
                        dsi, "01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_ALL,
                        DSIBluetooth.RESULT_ERROR_GENERAL, System.currentTimeMillis() - 2500L);
                    java.util.TimerTask retryTask1;
                    synchronized (btLock) {
                        retryTask1 = (java.util.TimerTask) fPendDisc.get(null);
                    }
                    check(retryTask1 != null, "disconnect failure must schedule dedicated retry task");

                    // Retry 1 sends ONLY ONE service at a time (A2DP first) to avoid BtJobStopService contention
                    calls.clear();
                    retryTask1.run();
                    check(calls.size() == 1
                            && calls.contains("disconnect:01:02:03:04:05:06:" + DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE),
                        "retry pass must serialize one service at a time (A2DP first), got " + calls);

                    // OK response for A2DP marks A2DP acked and schedules next-bit step for HFP
                    CarPlayBtProfileGuard.handleDisconnectServiceResponse(
                        dsi, "01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE,
                        DSIBluetooth.RESULT_OK, System.currentTimeMillis());
                    java.util.TimerTask retryTask2;
                    synchronized (btLock) {
                        retryTask2 = (java.util.TimerTask) fPendDisc.get(null);
                    }
                    check(retryTask2 != null, "OK response with remaining unacked bit must schedule next-bit step");
                    calls.clear();
                    retryTask2.run();
                    check(calls.size() == 1
                            && calls.contains("disconnect:01:02:03:04:05:06:" + DSIBluetooth.SERVICETYPE_TELEPHONY_HFP),
                        "second serialized step must disconnect remaining HFP service, got " + calls);

                    // OK response for HFP leaves zero unacked bits -> cancels verify timer (no stale A2DP re-send!)
                    CarPlayBtProfileGuard.handleDisconnectServiceResponse(
                        dsi, "01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP,
                        DSIBluetooth.RESULT_OK, System.currentTimeMillis());
                    synchronized (btLock) {
                        check(fPendDisc.get(null) == null,
                            "all blocked bits acked OK must cancel verify timer to prevent stale re-send");
                    }

                    // 14d: Stale async onCarPlayDeactivated() while CarPlay IS active must NOT wipe disconnect state
                    CarPlayBtProfileGuard.handleDisconnectServiceResponse(
                        dsi, "01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP,
                        DSIBluetooth.RESULT_ERROR_GENERAL, System.currentTimeMillis());
                    CarPlayBtProfileGuard.onCarPlayDeactivated();
                    synchronized (btLock) {
                        check(fPendDisc.get(null) != null,
                            "stale onCarPlayDeactivated while CarPlay is active must not cancel pendingDisconnectTask");
                    }

                    // 14e: Live snapshot where active peer disappears (empty array) cancels retry & resets count
                    CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[0], 1, System.currentTimeMillis() + 5000L);
                    synchronized (btLock) {
                        check(((Integer) fFailCount.get(null)).intValue() == 0 && fPendDisc.get(null) == null,
                            "live snapshot without active peer must reset disconnect retry state");
                    }

                    // 14f: Backward wall-clock jump must NOT permanently block disconnects
                    calls.clear();
                    CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ cpBoth }, 1, t0 + 10000L);
                    check(calls.size() == 2, "expected disconnects at t0+10s, got " + calls);
                    calls.clear();
                    CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ cpBoth }, 1, t0 + 1000L);
                    check(calls.size() == 2, "backward wall-clock step must not block disconnect throttle, got " + calls);

                    // 14g: Natural exhaustion of MAX_DISCONNECT_RETRIES stops scheduling further retries
                    CarPlayBtProfileGuard.configurePathsForTest(
                        policy.getPath(), settings.getPath(), fallback.getPath(), rfcomm.getPath());
                    CarPlayBtProfileGuard.setActiveDsiForTest(dsi);
                    CarPlayBtProfileGuard.setCarPlayActiveForTest(1);
                    synchronized (btLock) {
                        java.util.Timer prev = (java.util.Timer) fTimer.get(null);
                        if (prev != null) prev.cancel();
                        fTimer.set(null, holdTimer);
                    }
                    CarPlayBtProfileGuard.handleTrustedDevices(dsi, new TrustedDevice[]{ cpBoth }, 1, System.currentTimeMillis() - 10000L);
                    for (int r = 0; r < CarPlayBtProfileGuard.MAX_DISCONNECT_RETRIES; r++) {
                        CarPlayBtProfileGuard.handleDisconnectServiceResponse(
                            dsi, "01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP,
                            DSIBluetooth.RESULT_ERROR_GENERAL, System.currentTimeMillis() - 5000L);
                        java.util.TimerTask rt;
                        synchronized (btLock) { rt = (java.util.TimerTask) fPendDisc.get(null); }
                        check(rt != null, "expected disconnect retry task #" + r);
                        rt.run();
                    }
                    synchronized (btLock) {
                        check(((Integer) fFailCount.get(null)).intValue() == CarPlayBtProfileGuard.MAX_DISCONNECT_RETRIES,
                            "natural retry loop must reach MAX_DISCONNECT_RETRIES");
                        check(fPendDisc.get(null) == null,
                            "must stop arming disconnect verify/retry once MAX_DISCONNECT_RETRIES reached");
                    }
                }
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
