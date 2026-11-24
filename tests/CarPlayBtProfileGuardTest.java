import com.luka.carplay.connectivity.CarPlayBtProfileGuard;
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

        // 2. Incoming A2DP rejected immediately for CarPlay phone, untouched for passenger phone
        calls.clear();
        CarPlayBtProfileGuard.handleIncomingServiceRequest(dsi,
            incoming("01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SINK), 1, 1000L);
        CarPlayBtProfileGuard.handleIncomingServiceRequest(dsi,
            incoming("AA:BB:CC:DD:EE:FF", DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SINK), 1, 1000L);
        check(calls.size() == 1 && calls.get(0).equals("accept:01:02:03:04:05:06:32768:false"),
            "expected single A2DP reject for CarPlay phone, got " + calls);

        // 3. Before CarPlay/RFCOMM: PBAP/A2DP/MAP are blocked immediately (zero contacts/BT music);
        //    HFP gets a brief 2.5 s bootstrap window for iPhone SDP -> RFCOMM ch 3, then drops
        //    even if CarPlay never starts (OEM BT-stub: zero profiles when idle too!).
        CarPlayBtProfileGuard.setCarPlayActiveForTest(0);
        calls.clear();
        CarPlayBtProfileGuard.handleIncomingServiceRequest(dsi,
            incoming("01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP), 1, 2000L);
        check(calls.isEmpty(), "incoming HFP at t=2000 gets brief 2.5s SDP->RFCOMM bootstrap window: " + calls);

        TrustedDevice[] devs = new TrustedDevice[]{
            device("01:02:03:04:05:06",
                DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SINK | DSIBluetooth.SERVICETYPE_ADRDL | DSIBluetooth.SERVICETYPE_TELEPHONY_HFP),
            device("AA:BB:CC:DD:EE:FF",
                DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SINK | DSIBluetooth.SERVICETYPE_ADRDL | DSIBluetooth.SERVICETYPE_TELEPHONY_HFP)
        };
        CarPlayBtProfileGuard.handleTrustedDevices(dsi, devs, 1, 2500L);
        check(calls.size() == 2
                && calls.contains("disconnect:01:02:03:04:05:06:" + DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SINK)
                && calls.contains("disconnect:01:02:03:04:05:06:" + DSIBluetooth.SERVICETYPE_ADRDL),
            "A2DP and PBAP must disconnect immediately while HFP is inside 2.5s window, got " + calls);

        // After 2.5 s with CarPlay STILL inactive and no RFCOMM: HFP disconnects too (0 BT profiles)!
        calls.clear();
        CarPlayBtProfileGuard.handleTrustedDevices(dsi,
            new TrustedDevice[]{ device("01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP) }, 1, 4600L);
        check(calls.size() == 1 && calls.get(0).equals("disconnect:01:02:03:04:05:06:2"),
            "HFP must disconnect after 2.5s grace even when CarPlay is inactive, got " + calls);

        // Immediate HFP retry within 30s re-arm window is rejected immediately (no flapping)!
        calls.clear();
        CarPlayBtProfileGuard.handleIncomingServiceRequest(dsi,
            incoming("01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP), 1, 6000L);
        check(calls.size() == 1 && calls.get(0).equals("accept:01:02:03:04:05:06:2:false"),
            "immediate HFP retry must be rejected without flapping, got " + calls);

        // 4. RFCOMM active fast-path (btstack graft holds CMGR ACL refcount!):
        //    even on a fresh window with CarPlay not yet active, HFP is rejected/disconnected IMMEDIATELY!
        writeFile(rfcomm, "11:12:13:14:15:16\n");
        calls.clear();
        CarPlayBtProfileGuard.handleIncomingServiceRequest(dsi,
            incoming("11:12:13:14:15:16", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP), 1, 10000L);
        check(calls.size() == 1 && calls.get(0).equals("accept:11:12:13:14:15:16:2:false"),
            "HFP must reject immediately once RFCOMM + btstack CMGR active, got " + calls);
        calls.clear();
        CarPlayBtProfileGuard.handleTrustedDevices(dsi,
            new TrustedDevice[]{ device("11:12:13:14:15:16", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP) }, 1, 10100L);
        check(calls.size() == 1 && calls.get(0).equals("disconnect:11:12:13:14:15:16:2"),
            "HFP must disconnect immediately once RFCOMM + btstack CMGR active, got " + calls);

        // 4b. CarPlay active also rejects/disconnects HFP immediately even after RFCOMM closes!
        rfcomm.delete();
        CarPlayBtProfileGuard.setCarPlayActiveForTest(1);
        calls.clear();
        CarPlayBtProfileGuard.handleIncomingServiceRequest(dsi,
            incoming("11:12:13:14:15:16", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP), 1, 50000L);
        check(calls.size() == 1 && calls.get(0).equals("accept:11:12:13:14:15:16:2:false"),
            "HFP must reject immediately once CarPlay is active, got " + calls);
        CarPlayBtProfileGuard.setCarPlayActiveForTest(-1);

        // 5. Daemon writes /tmp/carplay_bt_fallback (iOS refused or 3x15s Wi-Fi failed) -> unblocked!
        writeFile(fallback, "01:02:03:04:05:06\n");
        check(!CarPlayBtProfileGuard.isBlockedDevice("01:02:03:04:05:06"), "bt_fallback phone must be unblocked");
        check(CarPlayBtProfileGuard.isBlockedDevice("11:12:13:14:15:16"), "other CarPlay phone stays blocked");

        // 6. User turns CarPlay-Only Bluetooth OFF in MMI settings -> all phones unblocked!
        writeFile(settings, "wireless_carplay=1\nbt_carplay_guard=0\n");
        check(!CarPlayBtProfileGuard.isBlockedDevice("11:12:13:14:15:16"), "bt_carplay_guard=0 must unblock all");

        // 7. User turns Wireless CarPlay OFF -> all phones unblocked!
        writeFile(settings, "wireless_carplay=0\nbt_carplay_guard=1\n");
        check(!CarPlayBtProfileGuard.isBlockedDevice("11:12:13:14:15:16"), "wireless_carplay=0 must unblock all");

        // 8. Early ignition boot before /tmp/carplay_wireless_ready exists:
        //    HFP grace MUST NOT start or expire early (protects morning BT ACL wake!).
        writeFile(settings, "wireless_carplay=1\nbt_carplay_guard=1\n");
        fallback.delete();
        rfcomm.delete();
        File ready = new File(dir, "carplay_wireless_ready");
        CarPlayBtProfileGuard.configurePathsForTest(
            policy.getPath(), settings.getPath(), fallback.getPath(), rfcomm.getPath(), ready.getPath());
        CarPlayBtProfileGuard.setCarPlayActiveForTest(0);
        calls.clear();
        CarPlayBtProfileGuard.handleTrustedDevices(dsi,
            new TrustedDevice[]{ device("01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP) }, 1, 1000L);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi,
            new TrustedDevice[]{ device("01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP) }, 1, 20000L);
        check(calls.isEmpty(), "HFP must not drop before wireless_ready marker exists, got " + calls);
        // Once daemon+uap0 create ready file, the 2.5s window starts fresh and drops cleanly at +2.6s!
        writeFile(ready, "1\n");
        CarPlayBtProfileGuard.handleTrustedDevices(dsi,
            new TrustedDevice[]{ device("01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP) }, 1, 21000L);
        check(calls.isEmpty(), "fresh 2.5s grace begins when daemon becomes ready, got " + calls);
        CarPlayBtProfileGuard.handleTrustedDevices(dsi,
            new TrustedDevice[]{ device("01:02:03:04:05:06", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP) }, 1, 23600L);
        check(calls.size() == 1 && calls.get(0).equals("disconnect:01:02:03:04:05:06:2"),
            "HFP must drop 2.5s after daemon becomes ready, got " + calls);

        policy.delete(); settings.delete(); fallback.delete(); rfcomm.delete(); ready.delete(); dir.delete();
        System.out.println("CarPlayBtProfileGuardTest: PASS (MAC reversal, A2DP immediate block, HFP 2.5s ACL grace, RFCOMM fast-path, bt_fallback, passenger exemption, MMI toggles, early-boot ready gate)");
    }
}
