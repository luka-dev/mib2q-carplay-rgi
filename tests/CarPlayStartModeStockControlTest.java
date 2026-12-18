import de.audi.app.terminalmode.IContext;
import de.audi.app.terminalmode.INightDayModeHandler;
import de.audi.app.terminalmode.ITerminalLogger;
import de.audi.app.terminalmode.ITerminalModeConfiguration;
import de.audi.app.terminalmode.diagnosis.IDiagnosisManager;
import de.audi.app.terminalmode.dsi.IDSIAppState;
import de.audi.app.terminalmode.dsi.IDSIResource;
import de.audi.app.terminalmode.dsi.carplay.CarplayDSILifecycleController;
import de.audi.app.terminalmode.dsi.carplay.DSICarplaySafe;
import de.audi.app.terminalmode.dsi.carplay.DSICarplaySafeProxy;
import de.audi.app.terminalmode.dsi.carplay.ICarplayDSIController;
import de.audi.app.terminalmode.dsi.carplay.IDSICarplayTransferObjectFactory;
import de.audi.app.terminalmode.events.IEventBus;
import de.audi.app.terminalmode.osgi.IServiceManager;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.log.LogChannel;
import de.esolutions.fw.util.commons.job.DispatcherBase;
import de.esolutions.fw.util.commons.job.Job;
import java.lang.reflect.Proxy;
import java.util.Arrays;
import org.dsi.ifc.carplay.AppStateRequest;
import org.dsi.ifc.carplay.ResourceRequest;
import org.dsi.ifc.carplay.ServiceConfiguration;
import org.osgi.framework.BundleContext;
import sun.misc.Unsafe;
import java.lang.reflect.Field;

/**
 * Isolated stock-only negative control (compiled and run with ZERO patched
 * classes on the classpath). Verifies that unpatched CarplayDSILifecycleController
 * forwards pre-start requestModeChange (both RVC-off UNBORROW and app-only)
 * straight into dio_manager while STARTING, overwriting the shared manager+0x244
 * initial modes buffer before GET /info.
 */
public final class CarPlayStartModeStockControlTest {
    private static final Unsafe U;
    static {
        try {
            Field f = Unsafe.class.getDeclaredField("theUnsafe");
            f.setAccessible(true);
            U = (Unsafe)f.get(null);
        } catch (Exception e) { throw new AssertionError(e); }
    }

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static Object defaultVal(Class<?> t) {
        if (!t.isPrimitive()) return null;
        if (t == boolean.class) return Boolean.FALSE;
        if (t == byte.class) return Byte.valueOf((byte)0);
        if (t == short.class) return Short.valueOf((short)0);
        if (t == char.class) return Character.valueOf('\0');
        if (t == int.class) return Integer.valueOf(0);
        if (t == long.class) return Long.valueOf(0L);
        if (t == float.class) return Float.valueOf(0f);
        if (t == double.class) return Double.valueOf(0d);
        return null;
    }

    @SuppressWarnings("unchecked")
    private static <T> T noop(Class<T> iface) {
        return (T)Proxy.newProxyInstance(iface.getClassLoader(), new Class<?>[]{iface},
            (p, m, a) -> defaultVal(m.getReturnType()));
    }

    private static IDSIResource res(final int dsiId, final int owner, final int takeType,
                                    final int prio, final int takeC, final int borrowC, final int unborrowC) {
        return (IDSIResource)Proxy.newProxyInstance(IDSIResource.class.getClassLoader(),
            new Class<?>[]{IDSIResource.class}, (p, m, a) -> {
                switch (m.getName()) {
                    case "getDSIResourceId": return Integer.valueOf(dsiId);
                    case "getResourceId": return Integer.valueOf(dsiId == 2 ? 1 : 3);
                    case "getOwner": return Integer.valueOf(owner);
                    case "getDSIResourceOwner": return Integer.valueOf(owner);
                    case "getDSITakeType": return Integer.valueOf(takeType);
                    case "getDSITransferPriority": return Integer.valueOf(prio);
                    case "getDSITakeConstraint": return Integer.valueOf(takeC);
                    case "getDSIBorrowConstraint": return Integer.valueOf(borrowC);
                    case "getDSIUnborrowConstraint": return Integer.valueOf(unborrowC);
                    default: return defaultVal(m.getReturnType());
                }
            });
    }

    private static IDSIAppState app(final int id, final int owner, final int speech) {
        return (IDSIAppState)Proxy.newProxyInstance(IDSIAppState.class.getClassLoader(),
            new Class<?>[]{IDSIAppState.class}, (p, m, a) -> {
                switch (m.getName()) {
                    case "getDSIAppStateId":
                    case "getAppStateId": return Integer.valueOf(id);
                    case "getOwner":
                    case "getDSIOwner": return Integer.valueOf(owner);
                    case "getDSISpeechMode":
                    case "getSpeechMode": return Integer.valueOf(speech);
                    default: return defaultVal(m.getReturnType());
                }
            });
    }

    public static void main(String[] args) throws Exception {
        /* Confirm we truly loaded the unpatched stock class (no CarPlayStartModeGate on classpath). */
        try {
            Class.forName("com.luka.carplay.core.CarPlayStartModeGate");
            throw new AssertionError("Stock control MUST run without patched JAR on classpath");
        } catch (ClassNotFoundException expected) {
        }

        final LogChannel log = (LogChannel)U.allocateInstance(
            new LogChannel() {
                public void log(int a,String b,Object c,Object d,Object e,Object f,long g,long h,long i,int j,Throwable k) {}
                public void log(int a,int b,Object c,Object d,Object e,Object f,long g,long h,long i,int j,Throwable k) {}
            }.getClass());
        final DispatcherBase disp = (DispatcherBase)U.allocateInstance(
            new DispatcherBase("tm", null, null, null) {
                public Job execute(Object o) { return null; }
            }.getClass());

        final int[] modesBuf = new int[4]; /* [screenType, audioType, speechState, modeChangeCalls] */
        final DSICarplaySafe fakeDio = (DSICarplaySafe)Proxy.newProxyInstance(
            DSICarplaySafe.class.getClassLoader(), new Class<?>[]{DSICarplaySafe.class}, (p, m, a) -> {
                if ("startService".equals(m.getName())) {
                    ServiceConfiguration cfg = (ServiceConfiguration)a[0];
                    modesBuf[0] = 0; modesBuf[1] = 0; modesBuf[2] = 0;
                    for (ResourceRequest r : cfg.initialResources) {
                        if (r.resourceID == 2) modesBuf[0] = r.transferType;
                        if (r.resourceID == 1) modesBuf[1] = r.transferType;
                    }
                } else if ("requestModeChange".equals(m.getName())) {
                    modesBuf[3]++;
                    /* Stock MU1316 hmi2IOSChangeModesRequest: memset(manager+0x244, 0, 44). */
                    modesBuf[0] = 0; modesBuf[1] = 0; modesBuf[2] = 0;
                    ResourceRequest[] rs = (ResourceRequest[])a[0];
                    if (rs != null) {
                        for (ResourceRequest r : rs) {
                            if (r.resourceID == 2) modesBuf[0] = r.transferType;
                            if (r.resourceID == 1) modesBuf[1] = r.transferType;
                        }
                    }
                    AppStateRequest[] as = (AppStateRequest[])a[1];
                    if (as != null) {
                        for (AppStateRequest x : as) {
                            if (x.appStateID == 3 && x.state) modesBuf[2] = 1;
                        }
                    }
                }
                return defaultVal(m.getReturnType());
            });

        final IDSICarplayTransferObjectFactory factory = (IDSICarplayTransferObjectFactory)Proxy.newProxyInstance(
            IDSICarplayTransferObjectFactory.class.getClassLoader(),
            new Class<?>[]{IDSICarplayTransferObjectFactory.class}, (p, m, a) -> {
                switch (m.getName()) {
                    case "createResourceRequest":
                        return new ResourceRequest((Integer)a[0], (Integer)a[1], (Integer)a[2],
                            (Integer)a[3], (Integer)a[4], (Integer)a[5]);
                    case "createAppStateRequest":
                        return new AppStateRequest((Integer)a[0], (Boolean)a[1], (Integer)a[2]);
                    default: return defaultVal(m.getReturnType());
                }
            });

        final ITerminalLogger tmLog = (ITerminalLogger)Proxy.newProxyInstance(
            ITerminalLogger.class.getClassLoader(), new Class<?>[]{ITerminalLogger.class}, (p, m, a) -> log);
        final BundleContext bc = noop(BundleContext.class);
        final IServiceManager sm = (IServiceManager)Proxy.newProxyInstance(
            IServiceManager.class.getClassLoader(), new Class<?>[]{IServiceManager.class},
            (p, m, a) -> "getBundleContext".equals(m.getName()) ? bc : defaultVal(m.getReturnType()));
        final IFrameworkAccess fw = noop(IFrameworkAccess.class);
        final ITerminalModeConfiguration cfg = (ITerminalModeConfiguration)Proxy.newProxyInstance(
            ITerminalModeConfiguration.class.getClassLoader(), new Class<?>[]{ITerminalModeConfiguration.class},
            (p, m, a) -> "getScreenName".equals(m.getName()) ? "MMI" : defaultVal(m.getReturnType()));
        final IDiagnosisManager diag = noop(IDiagnosisManager.class);
        final IEventBus bus = noop(IEventBus.class);
        final INightDayModeHandler nd = noop(INightDayModeHandler.class);

        final IContext ctx = (IContext)Proxy.newProxyInstance(
            IContext.class.getClassLoader(), new Class<?>[]{IContext.class}, (p, m, a) -> {
                switch (m.getName()) {
                    case "getLogger": return tmLog;
                    case "getServiceManager": return sm;
                    case "getFramework": return fw;
                    case "getDispatcher": return disp;
                    case "getConfiguration": return cfg;
                    case "getDiagnosisManager": return diag;
                    case "getEventBus": return bus;
                    case "getNightDayModeHandler": return nd;
                    default: return defaultVal(m.getReturnType());
                }
            });

        CarplayDSILifecycleController.DSICarplayListenerImpl listener =
            new CarplayDSILifecycleController.DSICarplayListenerImpl(log, disp, bus, ctx);
        DSICarplaySafeProxy safeProxy = new DSICarplaySafeProxy(log, listener);
        CarplayDSILifecycleController lc = new CarplayDSILifecycleController(ctx, factory, fakeDio, listener, safeProxy);
        ICarplayDSIController ctrl = lc.getDioDsiController();

        /* 1. RVC-off UNBORROW during STARTING overwrites SCREEN=3 -> 4 and wipes AUDIO=1 -> 0. */
        ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
            res(2, 1, 3, 1, 0, 0, 3),
            res(1, 1, 1, 2, 1, 1, 0)
        });
        check(modesBuf[0] == 3 && modesBuf[1] == 1, "initial start buf " + Arrays.toString(modesBuf));
        ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{
            res(2, 1, 4, 1, 0, 1, 1)
        }, "requestConstraintsChange");
        check(modesBuf[3] == 1 && modesBuf[0] == 4 && modesBuf[1] == 0,
            "stock must reproduce RVC-off buffer overwrite, got " + Arrays.toString(modesBuf));

        /* 2. App-only requestModeChange during STARTING wipes BOTH resources to 0. */
        ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
            res(2, 1, 3, 1, 0, 0, 3),
            res(1, 1, 1, 2, 1, 1, 0)
        });
        ctrl.requestModeChange(new IDSIAppState[]{app(3, 1, 1)}, new IDSIResource[0], "siri");
        check(modesBuf[0] == 0 && modesBuf[1] == 0 && modesBuf[2] == 1,
            "stock must reproduce app-only buffer wipe, got " + Arrays.toString(modesBuf));

        System.out.println("PASS: CarPlayStartModeStockControlTest (reproduced stock overwrite)");
    }
}
