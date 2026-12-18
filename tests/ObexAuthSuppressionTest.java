import com.luka.carplay.connectivity.CarPlayBtProfileGuard;
import de.audi.app.obex.authentication.Authentication;
import de.audi.app.obex.core.IObexApplication;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.HMIService;
import de.audi.atip.hmi.IHMIServiceApp;
import de.audi.atip.hmi.modelaccess.ButtonModelApp;
import de.audi.atip.hmi.modelaccess.ChoiceModelApp;
import de.audi.atip.hmi.modelaccess.LabelModelApp;
import de.audi.atip.hmi.modelaccess.SpellerModelApp;
import de.audi.atip.log.LogChannel;
import java.io.File;
import java.io.FileOutputStream;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.List;
import org.dsi.ifc.bluetooth.DSIBluetooth;
import org.dsi.ifc.bluetooth.DSIObexAuthentication;
import org.dsi.ifc.bluetooth.TrustedDevice;
import org.osgi.framework.BundleContext;
import org.osgi.framework.ServiceReference;

public class ObexAuthSuppressionTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static void writeFile(File f, String content) throws Exception {
        FileOutputStream out = new FileOutputStream(f);
        try {
            out.write(content.getBytes("UTF-8"));
        } finally {
            out.close();
        }
    }

    private static TrustedDevice device(String name, String mac, int activeMask) {
        TrustedDevice d = new TrustedDevice();
        d.deviceName = name;
        d.deviceAddress = mac;
        d.activeServiceTypes = activeMask;
        d.deviceRole = 0;
        return d;
    }

    private static Object noopProxy(Class iface) {
        return Proxy.newProxyInstance(
            ObexAuthSuppressionTest.class.getClassLoader(),
            new Class[]{ iface },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method method, Object[] args) {
                    Class ret = method.getReturnType();
                    if (ret == boolean.class) return Boolean.FALSE;
                    if (ret == int.class) return Integer.valueOf(0);
                    if (ret == long.class) return Long.valueOf(0L);
                    if (ret == String.class) return "";
                    return null;
                }
            });
    }

    public static void main(String[] args) throws Exception {
        File dir = java.nio.file.Files.createTempDirectory("obex-auth-test").toFile();
        File policy = new File(dir, "wireless_policy.conf");
        File settings = new File(dir, "settings.conf");
        File fallback = new File(dir, "bt_fallback");
        File rfcomm = new File(dir, "rfcomm_active");
        File wake = new File(rfcomm.getPath() + ".wake");
        File probe = new File(rfcomm.getPath() + ".probe");

        final List popups = new ArrayList();
        final List authInfos = new ArrayList();
        final List choiceValues = new ArrayList();
        final List deviceLabels = new ArrayList();
        final boolean[] throwOnSetAuth = new boolean[]{ false };

        final DSIObexAuthentication mockObexDsi = (DSIObexAuthentication) Proxy.newProxyInstance(
            ObexAuthSuppressionTest.class.getClassLoader(),
            new Class[]{ DSIObexAuthentication.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method method, Object[] args) {
                    if ("setAuthenticationInfo".equals(method.getName())) {
                        if (throwOnSetAuth[0]) {
                            throw new RuntimeException("simulated DSI error");
                        }
                        authInfos.add(args[0] + "|" + args[1] + "|" + args[2]);
                    }
                    return null;
                }
            });

        final ChoiceModelApp choiceModel = (ChoiceModelApp) Proxy.newProxyInstance(
            ObexAuthSuppressionTest.class.getClassLoader(),
            new Class[]{ ChoiceModelApp.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method method, Object[] args) {
                    if ("setValue".equals(method.getName()) && args != null && args.length == 1) {
                        choiceValues.add(args[0]);
                    }
                    Class ret = method.getReturnType();
                    if (ret == boolean.class) return Boolean.FALSE;
                    if (ret == int.class) return Integer.valueOf(0);
                    return null;
                }
            });

        final LabelModelApp labelModel = (LabelModelApp) Proxy.newProxyInstance(
            ObexAuthSuppressionTest.class.getClassLoader(),
            new Class[]{ LabelModelApp.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method method, Object[] args) {
                    if ("setText".equals(method.getName()) && args != null && args.length == 1) {
                        deviceLabels.add(String.valueOf(args[0]));
                    }
                    return null;
                }
            });

        final ButtonModelApp btnModel = (ButtonModelApp) noopProxy(ButtonModelApp.class);
        final SpellerModelApp spellerModel = (SpellerModelApp) noopProxy(SpellerModelApp.class);

        final HMIService hmiSvc = (HMIService) Proxy.newProxyInstance(
            ObexAuthSuppressionTest.class.getClassLoader(),
            new Class[]{ HMIService.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method method, Object[] args) {
                    if ("showPopup".equals(method.getName()) && args != null && args.length == 1) {
                        popups.add(args[0]);
                    }
                    return null;
                }
            });

        final IHMIServiceApp hmiApp = (IHMIServiceApp) Proxy.newProxyInstance(
            ObexAuthSuppressionTest.class.getClassLoader(),
            new Class[]{ IHMIServiceApp.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method method, Object[] args) {
                    String n = method.getName();
                    if ("getChoiceModel".equals(n)) return choiceModel;
                    if ("getLabelModel".equals(n)) return labelModel;
                    if ("getButtonModel".equals(n)) return btnModel;
                    if ("getSpellerModel".equals(n)) return spellerModel;
                    return null;
                }
            });

        final IFrameworkAccess fw = (IFrameworkAccess) Proxy.newProxyInstance(
            ObexAuthSuppressionTest.class.getClassLoader(),
            new Class[]{ IFrameworkAccess.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method method, Object[] args) {
                    String n = method.getName();
                    if ("getHmiServiceApp".equals(n)) return hmiApp;
                    if ("getHMIService".equals(n)) return hmiSvc;
                    return null;
                }
            });

        final BundleContext bc = (BundleContext) Proxy.newProxyInstance(
            ObexAuthSuppressionTest.class.getClassLoader(),
            new Class[]{ BundleContext.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method method, Object[] args) {
                    if ("getService".equals(method.getName())) return mockObexDsi;
                    return null;
                }
            });

        final LogChannel logCh = new LogChannel() {
            public void log(int a, String b, Object c, Object d, Object e, Object f,
                            long g, long h, long i, int j, Throwable k) {}
            public void log(int a, int b, Object c, Object d, Object e, Object f,
                            long g, long h, long i, int j, Throwable k) {}
        };
        final IObexApplication app = (IObexApplication) Proxy.newProxyInstance(
            ObexAuthSuppressionTest.class.getClassLoader(),
            new Class[]{ IObexApplication.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method method, Object[] args) {
                    String n = method.getName();
                    if ("getBundleContext".equals(n)) return bc;
                    if ("getLogChannel".equals(n)) return logCh;
                    if ("getFramework".equals(n)) return fw;
                    return null;
                }
            });

        final DSIBluetooth mockBtDsi = (DSIBluetooth) noopProxy(DSIBluetooth.class);
        final ServiceReference mockRef = (ServiceReference) noopProxy(ServiceReference.class);

        Authentication auth = new Authentication(app);
        check(auth.addingService(mockRef) == mockObexDsi, "addingService must return DSIObexAuthentication");

        // Setup guard state: DiPhone (canonical 5C:AD:BA:67:2F:89 -> bt:89:2F:67:BA:AD:5C in policy),
        // Nokia (passenger phone), DeniedPhone (denied)
        writeFile(policy,
            "version=1\nwireless=1\nauto=1\n"
            + "last_used=bt:89:2F:67:BA:AD:5C\n"
            + "known=bt:89:2F:67:BA:AD:5C\n"
            + "denied=bt:66:55:44:33:22:11\n");
        writeFile(settings, "wireless_carplay=1\n");
        CarPlayBtProfileGuard.configurePathsForTest(
            policy.getPath(), settings.getPath(), fallback.getPath(), rfcomm.getPath());
        CarPlayBtProfileGuard.setCarPlayActiveForTest(0);
        TrustedDevice diPhone = device("DiPhone", "5C:AD:BA:67:2F:89", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP);
        TrustedDevice nokia = device("Nokia", "AA:BB:CC:DD:EE:FF", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP);
        TrustedDevice deniedPhone = device("DeniedPhone", "11:22:33:44:55:66", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP);
        CarPlayBtProfileGuard.handleTrustedDevices(
            mockBtDsi, new TrustedDevice[]{ diPhone, nokia, deniedPhone }, 1, 100000L);

        // 1. Known Wireless CarPlay phone (DiPhone) with wireless=1 -> auto-rejected, no popup, indAuth swallowed
        popups.clear(); authInfos.clear(); choiceValues.clear();
        auth.authenticationRequired(7, false, "DiPhone");
        check(popups.isEmpty(), "DiPhone OBEX popup must be suppressed");
        check(authInfos.size() == 1 && "7||".equals(authInfos.get(0)), "must auto-reject with empty creds: " + authInfos);
        auth.indAuthentication(false);
        check(choiceValues.isEmpty(), "indAuthentication(false) after auto-reject must not touch model 2500207");

        // 2. Active RFCOMM handover for freshly paired phone not yet in known= (exact sq5_logs scenario)
        writeFile(policy, "version=1\nwireless=1\nauto=1\n");
        writeFile(rfcomm, "5C:AD:BA:67:2F:89\n");
        popups.clear(); authInfos.clear(); choiceValues.clear();
        auth.authenticationRequired(7, false, "FreshIPhone");
        check(popups.isEmpty(), "RFCOMM handover must suppress OBEX popup even before ATTR_TRUSTEDDEVICES");
        check(authInfos.size() == 1 && "7||".equals(authInfos.get(0)), "expected auto-reject during RFCOMM: " + authInfos);
        auth.indAuthentication(false);
        check(choiceValues.isEmpty(), "indAuthentication must be swallowed");

        // 3. Unrelated passenger phone ("Nokia") while ANOTHER phone is in RFCOMM handover -> NOT suppressed
        popups.clear(); authInfos.clear(); choiceValues.clear(); deviceLabels.clear();
        auth.authenticationRequired(7, false, "Nokia");
        check(popups.size() == 1 && Integer.valueOf(2500005).equals(popups.get(0)),
            "unrelated Nokia outside CarPlay must keep stock popup: " + popups);
        check(authInfos.isEmpty(), "must not auto-reject unrelated Nokia");
        auth.indAuthentication(false);
        check(choiceValues.contains(Integer.valueOf(-1)), "stock indAuthentication(false) must reach model 2500207");

        // 4. CarPlay active -> ANY OBEX popup is suppressed (never interrupt active CarPlay)
        rfcomm.delete();
        CarPlayBtProfileGuard.setCarPlayActiveForTest(1);
        popups.clear(); authInfos.clear(); choiceValues.clear();
        auth.authenticationRequired(9, false, "Nokia");
        check(popups.isEmpty(), "active CarPlay must suppress OBEX popup");
        check(authInfos.size() == 1 && "9||".equals(authInfos.get(0)), "expected auto-reject during CarPlay: " + authInfos);
        auth.indAuthentication(false);
        check(choiceValues.isEmpty(), "indAuthentication must be swallowed during CarPlay");
        CarPlayBtProfileGuard.setCarPlayActiveForTest(0);

        // 5. Brand-new phone freshly paired into ATTR_TRUSTEDDEVICES (recent new-pair probe window) -> suppressed
        writeFile(policy,
            "version=1\nwireless=1\nauto=1\n"
            + "known=bt:89:2F:67:BA:AD:5C\n"
            + "denied=bt:66:55:44:33:22:11\n");
        probe.delete();
        TrustedDevice brandNew = device("BrandNewIPhone", "CA:FE:BA:BE:00:99", 0);
        long now = System.currentTimeMillis();
        CarPlayBtProfileGuard.handleTrustedDevices(
            mockBtDsi, new TrustedDevice[]{ diPhone, nokia, deniedPhone, brandNew }, 1, now);
        check(probe.exists(), "BrandNewIPhone must trigger new-pair probe");
        check(CarPlayBtProfileGuard.shouldSuppressObexAuth("BrandNewIPhone", now + 5000L),
            "freshly paired phone in new-pair probe window must suppress OBEX popup");
        check(!CarPlayBtProfileGuard.shouldSuppressObexAuth("BrandNewIPhone", now + 70000L),
            "expired new-pair probe window must no longer suppress unrelated phone");

        // 6. Denied phone -> NOT suppressed outside CarPlay
        check(!CarPlayBtProfileGuard.shouldSuppressObexAuth("DeniedPhone", now),
            "denied phone must not be suppressed outside CarPlay");

        // 7. Wireless CarPlay disabled -> even known DiPhone keeps stock behavior outside CarPlay
        writeFile(settings, "wireless_carplay=0\n");
        check(!CarPlayBtProfileGuard.shouldSuppressObexAuth("DiPhone", now),
            "wireless=0 must preserve stock OBEX behavior outside CarPlay");
        writeFile(settings, "wireless_carplay=1\n");

        // 8. If setAuthenticationInfo throws -> cleanly falls back to stock popup
        throwOnSetAuth[0] = true;
        popups.clear(); authInfos.clear();
        auth.authenticationRequired(7, false, "DiPhone");
        check(popups.size() == 1 && Integer.valueOf(2500005).equals(popups.get(0)),
            "DSI failure must fall back to stock popup");
        throwOnSetAuth[0] = false;

        // 9. After removedService (obexDsi == null) -> falls back to stock instead of hanging btstack
        auth.removedService(mockRef, mockObexDsi);
        popups.clear(); authInfos.clear();
        auth.authenticationRequired(7, false, "DiPhone");
        check(popups.size() == 1 && Integer.valueOf(2500005).equals(popups.get(0)),
            "null obexDsi must fall back to stock popup");

        probe.delete(); wake.delete();
        policy.delete(); settings.delete(); fallback.delete(); rfcomm.delete(); dir.delete();
        System.out.println("ObexAuthSuppressionTest: PASS (known/RFCOMM/active-CarPlay/fresh-pair suppression, passenger/denied/wireless-off stock passthrough, DSI fallback)");
    }
}
