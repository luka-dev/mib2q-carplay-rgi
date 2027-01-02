import com.luka.carplay.core.CarPlayAudioFocusPolicy;
import com.luka.carplay.core.CarPlayStartModeGate;
import com.luka.carplay.core.CarPlayStartModeGate.AppSnap;
import com.luka.carplay.core.CarPlayStartModeGate.LiveState;
import com.luka.carplay.core.CarPlayStartModeGate.ModeBatch;
import com.luka.carplay.core.CarPlayStartModeGate.ResourceSnap;
import com.luka.carplay.core.CarPlayStartModeGate.Sink;
import com.luka.carplay.core.CarPlayStartModeGate.StartToken;
import com.luka.carplay.core.CarPlayStartModeGate.WriterPermit;
import com.luka.carplay.input.ConsoleKeyCarPlay;
import de.audi.app.terminalmode.IContext;
import de.audi.app.terminalmode.INightDayModeHandler;
import de.audi.app.terminalmode.ITerminalLogger;
import de.audi.app.terminalmode.ITerminalModeConfiguration;
import de.audi.app.terminalmode.SmartphoneManager;
import de.audi.app.terminalmode.audio.IAudioManager;
import de.audi.app.terminalmode.device.IActiveDeviceStateListener;
import de.audi.app.terminalmode.device.IDeviceManager;
import de.audi.app.terminalmode.device.TMDevice;
import de.audi.app.terminalmode.device.TMDeviceID;
import de.audi.app.terminalmode.diagnosis.IDiagnosisManager;
import de.audi.app.terminalmode.dsi.IDSIAppState;
import de.audi.app.terminalmode.dsi.IDSIResource;
import de.audi.app.terminalmode.dsi.carplay.CarplayDSILifecycleController;
import de.audi.app.terminalmode.dsi.carplay.CarplayDSILifecycleController.DSICarplayListenerImpl;
import de.audi.app.terminalmode.dsi.carplay.DSICarplaySafe;
import de.audi.app.terminalmode.dsi.carplay.DSICarplaySafeProxy;
import de.audi.app.terminalmode.dsi.carplay.ICarplayDSIController;
import de.audi.app.terminalmode.dsi.carplay.ICarplayDSIControllerListener;
import de.audi.app.terminalmode.dsi.carplay.IDSICarplayTransferObjectFactory;
import de.audi.app.terminalmode.events.IEventBus;
import de.audi.app.terminalmode.events.IEventListener;
import de.audi.app.terminalmode.osgi.IServiceManager;
import de.audi.app.terminalmode.smartphone.IDSISmartphoneManager;
import de.audi.app.terminalmode.smartphone.carplay.CarPlayDSIManager;
import de.audi.app.terminalmode.smartphone.carplay.CarplaySmartphoneProperties;
import de.audi.app.terminalmode.statemachine.IRequestor;
import de.audi.app.terminalmode.statemachine.IStateHandler;
import de.audi.app.terminalmode.statemachine.Resource;
import de.audi.app.terminalmode.statemachine.ResourceOwner;
import de.audi.app.terminalmode.statemachine.ResourceState;
import de.audi.app.terminalmode.statemachine.StateHandlerImpl;
import de.audi.app.terminalmode.statemachine.TMState;
import de.audi.tghu.command.Command;
import de.audi.tghu.command.CommandList;
import de.audi.tghu.command.CommandListManager;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.log.LogChannel;
import de.audi.atip.utils.reactive.properties.LoggingPropertyFactory;
import de.audi.atip.utils.reactive.properties.Property;
import de.esolutions.fw.util.commons.job.DispatcherBase;
import de.esolutions.fw.util.commons.job.Job;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import org.dsi.ifc.base.DSIBase;
import org.dsi.ifc.carplay.AppState;
import org.dsi.ifc.carplay.AppStateRequest;
import org.dsi.ifc.carplay.DSICarplay;
import org.dsi.ifc.carplay.ResourceRequest;
import org.dsi.ifc.carplay.ServiceConfiguration;
import org.osgi.framework.BundleContext;
import sun.misc.Unsafe;

/**
 * Exhaustive regression suite for CarPlayStartModeGate and
 * CarplayDSILifecycleController (mhi2-carplay-b2r).
 *
 * Runs against all 5 stock JAR variants (us, eu, cn, cn1301, cn1404) using real
 * CarplayDSILifecycleController, DSICarplayListenerImpl, TMState, TMDevice and
 * LoggingPropertyFactory (NotifyOnAddProperty.observeNonSticky false->false),
 * plus independent controllable TM/CLM queues and a fake dio_manager that
 * faithfully models the shared manager+0x244 buffer memset and NO_SESSION /
 * SESSION_NO_CLIENT (-6735) / READY states.
 */
public final class CarPlayStartModeGateTest {
    private static final Unsafe U;
    static {
        try {
            Field f = Unsafe.class.getDeclaredField("theUnsafe");
            f.setAccessible(true);
            U = (Unsafe)f.get(null);
        } catch (Exception e) { throw new AssertionError(e); }
    }

    private static int passed;

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static void await(CountDownLatch latch, String msg) {
        try {
            if (!latch.await(5, TimeUnit.SECONDS)) {
                throw new AssertionError("TIMEOUT waiting for " + msg);
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new AssertionError("INTERRUPTED waiting for " + msg);
        }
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

    private static IDSIResource dsiRes(final int dsiId, final int owner, final int takeType,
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

    private static IDSIAppState dsiApp(final int id, final int owner, final int speech) {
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

    private static TMDevice makeDevice(String addr, SmartphoneManager.SmartphoneType type,
                                       boolean selected, TMDevice.ConnectionState conn) throws Exception {
        TMDevice d = new TMDevice(new TMDeviceID(addr, type));
        d.setSelected(selected);
        Method setConn = TMDevice.class.getDeclaredMethod("setConnectionState", TMDevice.ConnectionState.class);
        setConn.setAccessible(true);
        setConn.invoke(d, conn);
        Method setId = TMDevice.class.getDeclaredMethod("setId", int.class);
        setId.setAccessible(true);
        setId.invoke(d, Integer.valueOf(21));
        return d;
    }

    private static void setConn(TMDevice d, TMDevice.ConnectionState conn) throws Exception {
        Method setConn = TMDevice.class.getDeclaredMethod("setConnectionState", TMDevice.ConnectionState.class);
        setConn.setAccessible(true);
        setConn.invoke(d, conn);
    }

    private static final class SentMode {
        final ResourceRequest[] res;
        final AppStateRequest[] app;
        final String reason;
        final int dioState;
        SentMode(ResourceRequest[] res, AppStateRequest[] app, String reason, int dioState) {
            this.res = res; this.app = app; this.reason = reason; this.dioState = dioState;
        }
        public String toString() {
            return "SentMode{res=" + Arrays.toString(res) + ", app=" + Arrays.toString(app)
                + ", reason=" + reason + ", dioState=" + dioState + "}";
        }
    }

    private static final class QueueDispatcher extends DispatcherBase {
        ArrayDeque<Runnable> q;
        QueueDispatcher() { super("tm", null, null, null); }
        List<Runnable> delayed;      /* set by Harness: the constructor never runs */
        public Job execute(Object o, long ms) {
            synchronized (q) { delayed.add((Runnable)o); }
            return null;
        }
        public Job execute(Object o) {
            synchronized (q) {
                if (o instanceof Runnable) q.add((Runnable)o);
            }
            return null;
        }
    }

    private static final class Harness {
        static final int DIO_NO_SESSION = 0;
        static final int DIO_SESSION_NO_CLIENT = 1;
        static final int DIO_READY = 2;

        final boolean isCnVariant;
        final LogChannel log;
        final DispatcherBase tmDisp;
        final ArrayDeque<Runnable> tmQueue = new ArrayDeque<Runnable>();
        final ArrayDeque<Runnable> clmQueue = new ArrayDeque<Runnable>();
        final List<IEventListener> busListeners = new CopyOnWriteArrayList<IEventListener>();
        final List<IActiveDeviceStateListener> devListeners = new CopyOnWriteArrayList<IActiveDeviceStateListener>();
        final Property<Boolean> serviceStartedProp;
        final TMState tmState = new TMState();
        volatile TMDevice activeDevice = TMDevice.INVALID;
        volatile boolean includeStateHandler = true;
        volatile boolean includeDeviceManager = true;

        /* Fake dio_manager state */
        volatile int dioState = DIO_NO_SESSION;
        final Object dioLock = new Object();
        ResourceRequest bufScreen;
        ResourceRequest bufAudio;
        final List<AppStateRequest> bufApps = new ArrayList<AppStateRequest>();
        final List<String> logEvents = Collections.synchronizedList(new ArrayList<String>());
        final List<SentMode> sentModes = Collections.synchronizedList(new ArrayList<SentMode>());
        final List<Integer> sentUi = Collections.synchronizedList(new ArrayList<Integer>());
        final List<String> sentUi2 = Collections.synchronizedList(new ArrayList<String>());
        final List<Integer> forwardedAudioTypes = Collections.synchronizedList(new ArrayList<Integer>());
        final AtomicInteger startCount = new AtomicInteger();
        final AtomicInteger rejectedNoSession = new AtomicInteger();
        final AtomicInteger rejectedNoClient = new AtomicInteger();
        final AtomicInteger bindCount = new AtomicInteger();
        final AtomicInteger unbindCount = new AtomicInteger();
        final AtomicInteger activeTargetId = new AtomicInteger();
        final List<Integer> sentTargetIds = Collections.synchronizedList(new ArrayList<Integer>());

        volatile Runnable onStartService;
        volatile Runnable onRequestModeChange;
        volatile Runnable onRequestUi;
        volatile Runnable onGetCurrentState;

        final DSICarplayListenerImpl listener;
        final DSICarplaySafeProxy safeProxy;
        final CarplayDSILifecycleController lc;
        final ICarplayDSIController ctrl;
        final IContext ctx;
        final IStateHandler sh;
        volatile IDSISmartphoneManager dsiManager;
        volatile IStateHandler overrideStateHandler;

        Harness() throws Exception {
            this(true, true);
        }

        Harness(boolean withStateHandler, boolean withDeviceManager) throws Exception {
            this.includeStateHandler = withStateHandler;
            this.includeDeviceManager = withDeviceManager;
            boolean cn = false;
            try {
                IDSIResource.class.getMethod("getDSITakeType");
                cn = true;
            } catch (NoSuchMethodException e) {
                cn = false;
            }
            this.isCnVariant = cn;

            this.log = (LogChannel)U.allocateInstance(
                new LogChannel() {
                    public void log(int a,String b,Object c,Object d,Object e,Object f,long g,long h,long i,int j,Throwable k) {}
                    public void log(int a,int b,Object c,Object d,Object e,Object f,long g,long h,long i,int j,Throwable k) {}
                }.getClass());

            QueueDispatcher qd = (QueueDispatcher)U.allocateInstance(QueueDispatcher.class);
            qd.q = this.tmQueue;
            qd.delayed = new ArrayList<Runnable>();
            this.tmDisp = qd;

            this.serviceStartedProp = LoggingPropertyFactory.create().createProperty("serviceStarted", Boolean.FALSE);

            final DSICarplaySafe fakeDio = (DSICarplaySafe)Proxy.newProxyInstance(
                DSICarplaySafe.class.getClassLoader(), new Class<?>[]{DSICarplaySafe.class}, (p, m, a) -> {
                    String name = m.getName();
                    if ("startService".equals(name)) {
                        ServiceConfiguration cfg = (ServiceConfiguration)a[0];
                        synchronized (dioLock) {
                            bufScreen = null;
                            bufAudio = null;
                            bufApps.clear();
                            if (cfg.initialResources != null) {
                                for (ResourceRequest r : cfg.initialResources) {
                                    if (r.resourceID == 2) bufScreen = r;
                                    if (r.resourceID == 1) bufAudio = r;
                                }
                            }
                            if (cfg.initialAppState != null) {
                                bufApps.addAll(Arrays.asList(cfg.initialAppState));
                            }
                        }
                        startCount.incrementAndGet();
                        logEvents.add("START");
                        Runnable hook = onStartService;
                        if (hook != null) hook.run();
                    } else if ("requestModeChange".equals(name)) {
                        ResourceRequest[] rs = (ResourceRequest[])a[0];
                        AppStateRequest[] as = (AppStateRequest[])a[1];
                        String reason = (String)a[2];
                        int ds = dioState;
                        Runnable hook = onRequestModeChange;
                        if (hook != null) hook.run();
                        synchronized (dioLock) {
                            /* Faithful MU1316 hmi2IOSChangeModesRequest: memset(manager+0x244, 0, 44). */
                            bufScreen = null;
                            bufAudio = null;
                            bufApps.clear();
                            if (rs != null) {
                                for (ResourceRequest r : rs) {
                                    if (r.resourceID == 2) bufScreen = r;
                                    if (r.resourceID == 1) bufAudio = r;
                                }
                            }
                            if (as != null) bufApps.addAll(Arrays.asList(as));
                        }
                        if (ds == DIO_NO_SESSION) rejectedNoSession.incrementAndGet();
                        else if (ds == DIO_SESSION_NO_CLIENT) rejectedNoClient.incrementAndGet();
                        sentModes.add(new SentMode(rs, as, reason, ds));
                        sentTargetIds.add(Integer.valueOf(activeTargetId.get()));
                        logEvents.add("MODE:" + reason);
                    } else if ("requestUI".equals(name)) {
                        int id = ((Integer)a[0]).intValue();
                        Runnable hook = onRequestUi;
                        if (hook != null) hook.run();
                        sentUi.add(Integer.valueOf(id));
                        sentTargetIds.add(Integer.valueOf(activeTargetId.get()));
                        logEvents.add("UI:" + id);
                    } else if ("requestUI2".equals(name)) {
                        String url = (String)a[0];
                        sentUi2.add(url);
                        logEvents.add("UI2:" + url);
                    } else if ("postButtonEvent".equals(name)) {
                        logEvents.add("BUTTON:" + a[0] + ":" + a[1]);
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
            final IEventBus bus = (IEventBus)Proxy.newProxyInstance(
                IEventBus.class.getClassLoader(), new Class<?>[]{IEventBus.class}, (p, m, a) -> {
                    if ("registerListener".equals(m.getName())) {
                        IEventListener l = (IEventListener)a[0];
                        if (!busListeners.contains(l)) busListeners.add(l);
                        return Boolean.TRUE;
                    }
                    if ("unregisterListener".equals(m.getName())) {
                        return Boolean.valueOf(busListeners.remove(a[0]));
                    }
                    return defaultVal(m.getReturnType());
                });
            final INightDayModeHandler nd = noop(INightDayModeHandler.class);
            final IStateHandler sh = (IStateHandler)Proxy.newProxyInstance(
                IStateHandler.class.getClassLoader(), new Class<?>[]{IStateHandler.class}, (p, m, a) -> {
                    if ("getCurrentState".equals(m.getName())) {
                        Runnable hook = onGetCurrentState;
                        if (hook != null) hook.run();
                        return new TMState(tmState);
                    }
                    if ("getServiceStartedProperty".equals(m.getName())) return serviceStartedProp;
                    if ("setServiceStatus".equals(m.getName())) {
                        serviceStartedProp.accept((Boolean)a[0]);
                        return null;
                    }
                    return defaultVal(m.getReturnType());
                });
            final IDeviceManager dm = (IDeviceManager)Proxy.newProxyInstance(
                IDeviceManager.class.getClassLoader(), new Class<?>[]{IDeviceManager.class}, (p, m, a) -> {
                    if ("getActiveDevice".equals(m.getName())) return activeDevice;
                    if ("addActiveDeviceListener".equals(m.getName())) {
                        IActiveDeviceStateListener l = (IActiveDeviceStateListener)a[0];
                        if (!devListeners.contains(l)) {
                            devListeners.add(l);
                            l.updateActiveDeviceState(activeDevice);
                        }
                        return null;
                    }
                    if ("removeActiveDeviceListener".equals(m.getName())) {
                        devListeners.remove(a[0]);
                        return null;
                    }
                    return defaultVal(m.getReturnType());
                });
            final ICarplayDSIControllerListener dioListener = (ICarplayDSIControllerListener)Proxy.newProxyInstance(
                ICarplayDSIControllerListener.class.getClassLoader(),
                new Class<?>[]{ICarplayDSIControllerListener.class}, (p, m, a) -> {
                    if ("updateMainAudioType".equals(m.getName())) {
                        forwardedAudioTypes.add((Integer)a[0]);
                    }
                    return null;
                });

            final CommandListManager clm = (CommandListManager)U.allocateInstance(CommandListManager.class);
            for (Field cf : CommandListManager.class.getDeclaredFields()) {
                if (cf.getType() == LogChannel.class) {
                    cf.setAccessible(true);
                    cf.set(clm, log);
                }
            }
            final IContext ctx = (IContext)Proxy.newProxyInstance(
                IContext.class.getClassLoader(), new Class<?>[]{IContext.class}, (p, m, a) -> {
                    switch (m.getName()) {
                        case "getLogger": return tmLog;
                        case "getServiceManager": return sm;
                        case "getFramework": return fw;
                        case "getDispatcher": return this.tmDisp;
                        case "getConfiguration": return cfg;
                        case "getDiagnosisManager": return diag;
                        case "getEventBus": return bus;
                        case "getNightDayModeHandler": return nd;
                        case "getCommandListManager": return clm;
                        case "getDeviceManager": return includeDeviceManager ? dm : null;
                        case "getSmartphoneDSIManager": return dsiManager;
                        case "get":
                            if (a.length == 1 && a[0] == IStateHandler.class) {
                                if (overrideStateHandler != null) return overrideStateHandler;
                                return includeStateHandler ? sh : null;
                            }
                            if (a.length == 2 && a[1] == ICarplayDSIControllerListener.class) {
                                return dioListener;
                            }
                            return null;
                        default: return defaultVal(m.getReturnType());
                    }
                });
            this.ctx = ctx;
            this.sh = sh;

            this.listener = new DSICarplayListenerImpl(log, this.tmDisp, bus, ctx);
            Field dioField = DSICarplayListenerImpl.class.getDeclaredField("dioDSIControllerListener");
            dioField.setAccessible(true);
            dioField.set(this.listener, dioListener);
            this.safeProxy = new DSICarplaySafeProxy(log, this.listener) {
                protected synchronized void addDSIService(DSICarplay d) {
                    int id = bindCount.incrementAndGet();
                    activeTargetId.set(id);
                    logEvents.add("BIND:" + id);
                }
                protected synchronized void removeDSIService() {
                    activeTargetId.set(0);
                    unbindCount.incrementAndGet();
                    logEvents.add("UNBIND:" + unbindCount.get());
                }
            };
            this.lc = new CarplayDSILifecycleController(ctx, factory, fakeDio, this.listener, this.safeProxy);
            this.ctrl = this.lc.getDioDsiController();
        }

        void initController() throws Exception {
            Method m = ctrl.getClass().getMethod("init");
            m.setAccessible(true);
            m.invoke(ctrl);
        }

        void deinitController() throws Exception {
            Method m = ctrl.getClass().getMethod("deinit");
            m.setAccessible(true);
            m.invoke(ctrl);
        }

        void callAddDsi() throws Exception {
            Method m = CarplayDSILifecycleController.class.getDeclaredMethod("addDSIService", DSIBase.class);
            m.setAccessible(true);
            m.invoke(lc, noop(DSICarplay.class));
        }

        void callRemoveDsi() throws Exception {
            Method m = CarplayDSILifecycleController.class.getDeclaredMethod("removeDSIService");
            m.setAccessible(true);
            m.invoke(lc);
        }

        void fireDeviceActivated(final TMDevice dev) {
            tmDisp.execute(new Runnable() {
                public void run() {
                    for (IEventListener l : busListeners) {
                        l.deviceActivated(dev);
                    }
                }
            });
        }

        void notifyActiveDevice(TMDevice dev) {
            this.activeDevice = dev;
            for (IActiveDeviceStateListener l : devListeners) {
                l.updateActiveDeviceState(dev);
            }
        }

        int drainTm() {
            int n = 0;
            while (true) {
                Runnable r;
                synchronized (tmQueue) { r = tmQueue.poll(); }
                if (r == null) return n;
                r.run();
                n++;
            }
        }

        void enqueueClm(Runnable r) { clmQueue.add(r); }

        int drainClm() {
            int n = 0;
            while (!clmQueue.isEmpty()) {
                clmQueue.poll().run();
                n++;
            }
            return n;
        }

        void startRvcSession(TMDevice dev) throws Exception {
            this.activeDevice = dev;
            this.tmState.restrictAccessTo(Resource.SCREEN);
            this.tmState.allowAccessTo(Resource.AUDIO_MEDIA);
            this.dioState = DIO_NO_SESSION;
            /* On CN, restricted start sets BOTH resources to BORROW (3); on US, SCREEN=3 AUDIO=1. */
            int audioType = isCnVariant ? 3 : 1;
            ctrl.startService(
                new IDSIAppState[]{dsiApp(1, 0, 0), dsiApp(2, 0, 0), dsiApp(3, 0, 0)},
                new IDSIResource[]{
                    dsiRes(2, 1, 3, 1, 0, 0, 3),
                    dsiRes(1, 1, audioType, 2, 1, 1, 0)
                }
            );
        }

        void activate(TMDevice dev) throws Exception {
            /* Match stock TMDeviceControl.Active.enter() order: serviceStarted=true
             * BEFORE connectionState=ACTIVE, then deviceActivated on event bus. */
            this.serviceStartedProp.accept(Boolean.TRUE);
            setConn(dev, TMDevice.ConnectionState.ACTIVE);
            this.dioState = Harness.DIO_READY;
            this.fireDeviceActivated(dev);
            this.drainTm();
        }

        boolean isScreenOwnedByDevice() throws Exception {
            Method m = DSICarplayListenerImpl.class.getDeclaredMethod("isScreenOwnedByDevice");
            m.setAccessible(true);
            return ((Boolean)m.invoke(listener)).booleanValue();
        }

        void setPendingTelUrl(String url, long ms) throws Exception {
            Method m = DSICarplayListenerImpl.class.getDeclaredMethod("setPendingTelUrl", String.class);
            m.setAccessible(true);
            m.invoke(listener, url);
            Field f = DSICarplayListenerImpl.class.getDeclaredField("pendingTelUrlMs");
            f.setAccessible(true);
            f.setLong(listener, ms);
        }
    }

    private static void testDump002AndT4Lifecycle() throws Exception {
        Harness h = new Harness();
        h.initController();
        TMDevice dev = makeDevice("AA:BB:CC", SmartphoneManager.SmartphoneType.CARPLAY, true,
            TMDevice.ConnectionState.ACTIVATING);

        h.startRvcSession(dev);
        check(h.bufScreen != null && h.bufScreen.transferType == 3, "initial screen BORROW");
        int expectedAudio = h.isCnVariant ? 3 : 1;
        check(h.bufAudio != null && h.bufAudio.transferType == expectedAudio, "initial audio intact");
        if (h.isCnVariant) {
            check(h.bufScreen.transferPriority == 2 && h.bufScreen.unborrowConstraint == 0,
                "CN start conversion forces prio=2 unborrow=0");
        }

        /* RVC off during STARTING while NO_SESSION, then again while SESSION_NO_CLIENT (-6735). */
        h.enqueueClm(() -> {
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(
                new IDSIAppState[]{dsiApp(1, 0, 0), dsiApp(2, 0, 0), dsiApp(3, 0, 0)},
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)},
                "requestConstraintsChange"
            );
        });
        h.drainClm();
        h.dioState = Harness.DIO_SESSION_NO_CLIENT;
        h.ctrl.requestModeChange(
            new IDSIAppState[]{dsiApp(1, 0, 0)},
            new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)},
            "requestConstraintsChange"
        );

        /* GET /info buffer MUST remain completely untouched! */
        check(h.sentModes.isEmpty(), "no pre-start requestModeChange sent");
        check(h.rejectedNoSession.get() == 0 && h.rejectedNoClient.get() == 0, "no rejected sends");
        check(h.bufScreen != null && h.bufScreen.transferType == 3, "/info screen still BORROW");
        check(h.bufAudio != null && h.bufAudio.transferType == expectedAudio, "/info audio still intact");

        /* Valid/invalid updateMode (T5) and responseModeChange must NOT flush early. */
        h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{new org.dsi.ifc.carplay.Resource(2, 1)},
            new AppState[0], 0);
        h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{new org.dsi.ifc.carplay.Resource(2, 1)},
            new AppState[0], 1);
        h.listener.responseModeChange(new org.dsi.ifc.carplay.Resource[]{new org.dsi.ifc.carplay.Resource(2, 1)},
            new AppState[0], 1);
        h.drainTm();
        check(h.sentModes.isEmpty(), "T5/responseModeChange must not prematurely flush");

        /* Stale queued deviceActivated while still ACTIVATING / serviceStarted=false must be rejected. */
        h.fireDeviceActivated(dev);
        h.drainTm();
        check(h.sentModes.isEmpty(), "stale activation rejected while ACTIVATING");

        /* Activate without another T5 -> must flush cleanly (no T5 dependency). */
        h.activate(dev);
        check(h.sentModes.size() == 1, "expected 1 flushed mode change, got " + h.sentModes);
        SentMode sm = h.sentModes.get(0);
        check(sm.res.length == 1 && sm.res[0].resourceID == 2 && sm.res[0].transferType == 4,
            "expected single SCREEN UNBORROW (CN must NOT synthesize AUDIO UNBORROW), got " + sm);
        check(sm.app.length == 0, "unchanged app states dropped, got " + sm);
        check(h.sentUi.isEmpty(), "no unsolicited UI(0) over menu");

        /* Subsequent ACTIVE requestModeChange passes through directly. */
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3)}, "active-borrow");
        check(h.sentModes.size() == 2 && h.sentModes.get(1).res[0].transferType == 3, "ACTIVE pass-through");
        h.deinitController();
        passed++;
    }

    private static void testAppOnlyAndCallerMutation() throws Exception {
        Harness h = new Harness();
        h.initController();
        TMDevice dev = makeDevice("AA:01", SmartphoneManager.SmartphoneType.CARPLAY, true,
            TMDevice.ConnectionState.ACTIVATING);
        h.startRvcSession(dev);
        int expectedAudio = h.isCnVariant ? 3 : 1;

        /* App-only request during STARTING must NOT wipe manager+0x244 resources. */
        IDSIAppState[] apps = new IDSIAppState[]{dsiApp(3, 1, 1)};
        h.ctrl.requestModeChange(apps, new IDSIResource[0], "siri");
        /* Mutate caller array after call. */
        apps[0] = dsiApp(3, 0, 0);
        check(h.bufScreen != null && h.bufScreen.transferType == 3
            && h.bufAudio != null && h.bufAudio.transferType == expectedAudio,
            "app-only must not wipe /info resources");

        h.activate(dev);
        check(h.sentModes.size() == 1, "expected 1 app-only flush, got " + h.sentModes);
        check(h.sentModes.get(0).res.length == 0, "no resource entries");
        check(h.sentModes.get(0).app.length == 1
            && h.sentModes.get(0).app[0].appStateID == 3
            && h.sentModes.get(0).app[0].state
            && h.sentModes.get(0).app[0].speechMode == 1,
            "app-only delta preserved despite caller mutation");

        /* App-only returning to initial value -> zero sends. */
        h.sentModes.clear();
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.startRvcSession(dev);
        h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(3, 1, 1)}, new IDSIResource[0], "siri-on");
        h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(3, 0, 0)}, new IDSIResource[0], "siri-off");
        h.activate(dev);
        check(h.sentModes.isEmpty(), "canceled app-only produces no send");

        /* Explicit false/none on unknown baseline -> preserved. */
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 1, 2, 1, 1, 0)});
        h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(1, 0, 0)}, new IDSIResource[0], "explicit-false");
        h.activate(dev);
        check(h.sentModes.size() == 1 && h.sentModes.get(0).app.length == 1 && !h.sentModes.get(0).app[0].state,
            "explicit false on unknown baseline preserved");
        h.deinitController();
        passed++;
    }

    private static void testCoalescingMatrix() throws Exception {
        final List<ModeBatch> sent = new ArrayList<ModeBatch>();
        final AtomicInteger uiCount = new AtomicInteger();
        final AtomicReference<LiveState> live = new AtomicReference<LiveState>(
            new LiveState(true, false, false, false, false));

        Sink sink = new Sink() {
            public void sendModeChange(ModeBatch batch, boolean deferred) { sent.add(batch); }
            public void sendUiZero(long urlSeq) { uiCount.incrementAndGet(); }
            public LiveState probeLiveState() { return live.get(); }
            public boolean isActivationStillValid(Object s, Object e) { return true; }
            public void scheduleRebindCheck(long g, long ep) {}
        };
        CarPlayStartModeGate gate = new CarPlayStartModeGate(sink);

        /* Helper lambda */
        Runnable activate = () -> gate.onDeviceActivated("dev1");

        /* 1. BORROW -> UNBORROW -> BORROW (same wire tuple, US) -> zero sends. */
        ResourceSnap rvcBorrow = new ResourceSnap(2, 3, 1, 0, 0, 3, 1, 0);
        ResourceSnap rvcUnborrow = new ResourceSnap(2, 4, 1, 0, 1, 1, 1, 0);
        live.set(new LiveState(true, true, false, false, false));
        WriterPermit p = gate.acquireStartPermit("s");
        StartToken t = gate.beginStart(p, new ResourceSnap[]{rvcBorrow}, null, live.get(), "dev1", false);
        check(t != null, "start token");
        gate.completeStart(t); gate.releaseWriter(p);
        gate.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
        gate.submitModeChange(new ResourceSnap[]{rvcBorrow}, null, "requestConstraintsChange");
        activate.run();
        check(sent.isEmpty(), "US BORROW->UNBORROW->BORROW same tuple emits nothing");

        /* 2. BORROW (CN prio=2,u=0) -> UNBORROW -> BORROW (prio=1,u=3) -> emits updated BORROW, NO UNBORROW. */
        ResourceSnap cnBorrow = new ResourceSnap(2, 3, 2, 0, 0, 0, 1, 0);
        p = gate.acquireStartPermit("s");
        t = gate.beginStart(p, new ResourceSnap[]{cnBorrow}, null, live.get(), "dev1", false);
        gate.completeStart(t); gate.releaseWriter(p);
        gate.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
        gate.submitModeChange(new ResourceSnap[]{rvcBorrow}, null, "requestConstraintsChange");
        activate.run();
        check(sent.size() == 1 && sent.get(0).resources[0].transferType == 3
            && sent.get(0).resources[0].transferPriority == 1 && sent.get(0).resources[0].unborrowConstraint == 3,
            "CN changed BORROW tuple emitted");
        sent.clear();

        /* 3. TAKE -> BORROW -> UNBORROW -> cancels out. */
        ResourceSnap take = new ResourceSnap(2, 1, 2, 1, 1, 0, 1, 0);
        live.set(new LiveState(true, false, false, false, false));
        p = gate.acquireStartPermit("s");
        t = gate.beginStart(p, new ResourceSnap[]{take}, null, live.get(), "dev1", false);
        gate.completeStart(t); gate.releaseWriter(p);
        gate.submitModeChange(new ResourceSnap[]{rvcBorrow}, null, "requestConstraintsChange");
        gate.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
        activate.run();
        check(sent.isEmpty(), "TAKE->BORROW->UNBORROW cancels");

        /* 4. TAKE -> BORROW -> emits BORROW. */
        p = gate.acquireStartPermit("s");
        t = gate.beginStart(p, new ResourceSnap[]{take}, null, live.get(), "dev1", false);
        gate.completeStart(t); gate.releaseWriter(p);
        gate.submitModeChange(new ResourceSnap[]{rvcBorrow}, null, "requestConstraintsChange");
        activate.run();
        check(sent.size() == 1 && sent.get(0).resources[0].transferType == 3, "TAKE->BORROW emits BORROW");
        sent.clear();

        /* 5. TAKE / UNTAKE / initial UNBORROW + lone UNBORROW -> dropped, keeps app changes. */
        int[] baseTypes = new int[]{1, 2, 4};
        for (int bt : baseTypes) {
            ResourceSnap base = new ResourceSnap(2, bt, 2, 1, 1, 0, bt == 1 ? 1 : 2, 0);
            p = gate.acquireStartPermit("s");
            t = gate.beginStart(p, new ResourceSnap[]{base}, null, live.get(), "dev1", false);
            gate.completeStart(t); gate.releaseWriter(p);
            gate.submitModeChange(new ResourceSnap[]{rvcUnborrow},
                new AppSnap[]{new AppSnap(3, true, 1)}, "requestConstraintsChange");
            activate.run();
            check(sent.size() == 1 && sent.get(0).resources.length == 0 && sent.get(0).appStates.length == 1,
                "lone UNBORROW dropped for baseline type " + bt + " while keeping app delta");
            sent.clear();
        }

        /* 6. Unknown/missing baseline + lone UNBORROW -> preserved if unrestricted, vetoed if restricted. */
        live.set(new LiveState(true, false, false, false, false));
        p = gate.acquireStartPermit("s");
        t = gate.beginStart(p, new ResourceSnap[0], null, live.get(), "dev1", false);
        gate.completeStart(t); gate.releaseWriter(p);
        gate.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
        activate.run();
        check(sent.size() == 1 && sent.get(0).resources[0].transferType == 4, "unknown baseline lone UNBORROW kept");
        sent.clear();

        live.set(new LiveState(true, true, false, false, false));
        p = gate.acquireStartPermit("s");
        t = gate.beginStart(p, new ResourceSnap[0], null, live.get(), "dev1", false);
        gate.completeStart(t); gate.releaseWriter(p);
        gate.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
        activate.run();
        check(sent.isEmpty(), "unknown baseline lone UNBORROW vetoed when restricted");

        /* 7. TAKE -> UNTAKE -> BORROW -> UNBORROW retains UNTAKE. */
        ResourceSnap untake = new ResourceSnap(2, 2, 2, 1, 1, 0, 2, 0);
        live.set(new LiveState(true, false, false, false, false));
        p = gate.acquireStartPermit("s");
        t = gate.beginStart(p, new ResourceSnap[]{take}, null, live.get(), "dev1", false);
        gate.completeStart(t); gate.releaseWriter(p);
        gate.submitModeChange(new ResourceSnap[]{untake}, null, "changeState");
        gate.submitModeChange(new ResourceSnap[]{rvcBorrow}, null, "requestConstraintsChange");
        gate.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
        activate.run();
        check(sent.size() == 1 && sent.get(0).resources[0].transferType == 2,
            "TAKE->UNTAKE->BORROW->UNBORROW retains UNTAKE");
        sent.clear();

        /* 8. D3: TAKE -> UNTAKE -> BORROW (surviving hold) -> emits ONLY BORROW (no exposing UNTAKE before BORROW!). */
        live.set(new LiveState(true, true, false, false, false));
        p = gate.acquireStartPermit("s");
        t = gate.beginStart(p, new ResourceSnap[]{take}, null, new LiveState(true, false, false, false, false), "dev1", false);
        gate.completeStart(t); gate.releaseWriter(p);
        gate.submitModeChange(new ResourceSnap[]{untake}, null, "changeState");
        gate.submitModeChange(new ResourceSnap[]{rvcBorrow}, null, "requestConstraintsChange");
        activate.run();
        check(sent.size() == 1
            && sent.get(0).resources.length == 1 && sent.get(0).resources[0].transferType == 3,
            "TAKE->UNTAKE->BORROW must NOT emit exposing UNTAKE before BORROW");
        sent.clear();

        /* 8b. D3: Vetoed release + UNTAKE must NOT emit exposing UNTAKE. */
        live.set(new LiveState(true, true, false, false, false));
        p = gate.acquireStartPermit("s");
        t = gate.beginStart(p, new ResourceSnap[]{rvcBorrow}, null, live.get(), "dev1", false);
        gate.completeStart(t); gate.releaseWriter(p);
        gate.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
        gate.submitModeChange(new ResourceSnap[]{untake}, null, "changeState");
        /* live.screenRestricted is still true -> release vetoed, UNTAKE deferred. */
        activate.run();
        check(sent.isEmpty(), "vetoed release + UNTAKE must NOT emit UNTAKE");
        sent.clear();

        /* 9. BORROW -> UNBORROW + TAKE -> 2 separate sends: UNBORROW then TAKE. */
        live.set(new LiveState(true, true, false, false, false));
        p = gate.acquireStartPermit("s");
        t = gate.beginStart(p, new ResourceSnap[]{rvcBorrow}, null, live.get(), "dev1", false);
        gate.completeStart(t); gate.releaseWriter(p);
        gate.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
        gate.submitModeChange(new ResourceSnap[]{take}, null, "changeState");
        live.set(new LiveState(true, false, false, false, false));
        activate.run();
        check(sent.size() == 2
            && sent.get(0).resources[0].transferType == 4
            && sent.get(1).resources[0].transferType == 1,
            "BORROW->UNBORROW+TAKE emits UNBORROW then TAKE in separate sends");
        sent.clear();

        /* 10. Cross-thread seed race: initial TAKE, seed already restricted=true -> BORROW still sent! */
        live.set(new LiveState(true, true, false, false, false));
        p = gate.acquireStartPermit("s");
        t = gate.beginStart(p, new ResourceSnap[]{take}, null, live.get(), "dev1", false);
        gate.completeStart(t); gate.releaseWriter(p);
        gate.submitModeChange(new ResourceSnap[]{rvcBorrow}, null, "requestConstraintsChange");
        activate.run();
        check(sent.size() == 1 && sent.get(0).resources[0].transferType == 3,
            "initial TAKE with late-seeded restricted still emits BORROW");
        sent.clear();

        /* 11. Cross-thread seed race: initial BORROW, seed already restricted=false -> UNBORROW still sent! */
        live.set(new LiveState(true, false, false, false, false));
        p = gate.acquireStartPermit("s");
        t = gate.beginStart(p, new ResourceSnap[]{rvcBorrow}, null, live.get(), "dev1", false);
        gate.completeStart(t); gate.releaseWriter(p);
        gate.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
        activate.run();
        check(sent.size() == 1 && sent.get(0).resources[0].transferType == 4,
            "initial BORROW with early-cleared seed still emits UNBORROW");
        sent.clear();

        passed++;
    }

    private static void testIndependentHoldsAndOnlinePoi() throws Exception {
        Harness h = new Harness();
        h.initController();
        TMDevice dev = makeDevice("AA:02", SmartphoneManager.SmartphoneType.CARPLAY, true,
            TMDevice.ConnectionState.ACTIVATING);

        /* A. RVC ON -> MU call ON -> MU call OFF (RVC still ON) -> SCREEN stays held, zero sends. */
        h.startRvcSession(dev);
        h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(1, 1, 0)},
            new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3), dsiRes(1, 1, 3, 1, 0, 0, 3)},
            "mainunit call active");
        h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(1, 0, 0)},
            new IDSIResource[]{dsiRes(2, 1, 4, 0, 0, 0, 0), dsiRes(1, 1, 4, 0, 0, 0, 0)},
            "mainunit call inactive");
        h.activate(dev);
        check(h.sentModes.isEmpty(), "call ON->OFF under active RVC emits zero sends, got " + h.sentModes);

        /* B. RVC ON -> MU call ON (Online POI) -> RVC OFF with PHONE=false snapshot -> SCREEN stays held, PHONE=true kept! */
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.startRvcSession(dev);
        h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(1, 1, 0)},
            new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3), dsiRes(1, 1, 3, 1, 0, 0, 3)},
            "mainunit call active");
        h.tmState.allowAccessTo(Resource.SCREEN);
        h.ctrl.requestModeChange(
            new IDSIAppState[]{dsiApp(1, 0, 0), dsiApp(2, 0, 0), dsiApp(3, 0, 0)},
            new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)},
            "requestConstraintsChange");
        h.activate(dev);
        check(h.sentModes.size() == 1, "expected 1 flush for active call + RVC off, got " + h.sentModes);
        SentMode sm = h.sentModes.get(0);
        for (ResourceRequest r : sm.res) {
            check(r.transferType != 4, "must NOT emit UNBORROW while MU call active: " + sm);
        }
        check(sm.app.length == 1 && sm.app[0].appStateID == 1 && sm.app[0].state,
            "Online POI PHONE=true must not be erased by constraints snapshot PHONE=false: " + sm);
        h.sentModes.clear();

        /* C. Raw "rvc off" and HFP release while eCall/RVC still restricts SCREEN -> both vetoed! */
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.startRvcSession(dev);
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 0, 0, 0, 0)}, "rvc off");
        h.ctrl.requestModeChange(new IDSIAppState[0],
            new IDSIResource[]{dsiRes(2, 1, 4, 0, 0, 0, 0)},
            "unborrow after activating while call active");
        h.activate(dev);
        check(h.sentModes.isEmpty(), "raw rvc off & HFP must not clear attributed constraint hold");

        /* D. Paused/muted AUDIO: "mainunit call inactive" cannot unborrow paused audio; "audio play" can. */
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.tmState.allowAccessTo(Resource.SCREEN);
        h.tmState.setStateForResource(Resource.AUDIO_MEDIA, ResourceState.PAUSED_BY_MUTE);
        h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
            dsiRes(2, 1, 1, 2, 1, 1, 0),
            dsiRes(1, 1, 3, 1, 0, 0, 1)
        });
        h.ctrl.requestModeChange(new IDSIAppState[0],
            new IDSIResource[]{dsiRes(1, 1, 4, 0, 0, 0, 0)}, "mainunit call inactive");
        h.activate(dev);
        check(h.sentModes.isEmpty(), "call inactive must not unborrow paused/muted audio");

        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.tmState.setStateForResource(Resource.AUDIO_MEDIA, ResourceState.PAUSED);
        h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
            dsiRes(2, 1, 1, 2, 1, 1, 0),
            dsiRes(1, 1, 3, 1, 0, 0, 2)
        });
        h.tmState.setStateForResource(Resource.AUDIO_MEDIA, ResourceState.NORMAL);
        h.ctrl.requestModeChange(new IDSIAppState[0],
            new IDSIResource[]{dsiRes(1, 2, 4, 1, 0, 1, 1)}, "audio play");
        h.activate(dev);
        check(h.sentModes.size() == 1 && h.sentModes.get(0).res[0].resourceID == 1
            && h.sentModes.get(0).res[0].transferType == 4,
            "audio play releases paused audio");
        h.sentModes.clear();

        /* E. Existing suppression "Audio_Media: Borrow -> Unborrow" stays suppressed (never flushed). */
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.tmState.setStateForResource(Resource.AUDIO_MEDIA, ResourceState.PAUSED_BY_MUTE);
        h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
            dsiRes(1, 1, 3, 1, 0, 0, 1)
        });
        h.ctrl.requestModeChange(new IDSIAppState[0],
            new IDSIResource[]{dsiRes(1, 1, 4, 1, 0, 1, 1)}, "Audio_Media: Borrow -> Unborrow");
        h.activate(dev);
        check(h.sentModes.isEmpty(), "Audio_Media: Borrow -> Unborrow stays suppressed");

        /* F. DEVICE owner inversion: owner=2 TAKE -> wire UNTAKE (2), owner=2 BORROW -> wire UNBORROW (4). */
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.tmState.setStateForResource(Resource.AUDIO_MEDIA, ResourceState.NORMAL);
        h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
            dsiRes(2, 2, 1, 2, 1, 1, 0), /* wire 2 UNTAKE */
            dsiRes(1, 2, 3, 1, 0, 0, 1)  /* wire 4 UNBORROW */
        });
        check(h.bufScreen.transferType == 2 && h.bufAudio.transferType == 4, "DEVICE owner inversion at start");
        h.ctrl.requestModeChange(new IDSIAppState[0],
            new IDSIResource[]{dsiRes(1, 1, 4, 0, 0, 0, 0)}, "mainunit call inactive");
        h.activate(dev);
        check(h.sentModes.isEmpty(), "lone UNBORROW on initial wire-4 UNBORROW dropped");

        h.deinitController();
        passed++;
    }

    private static void testUiIntentDeferralAndCancellation() throws Exception {
        Harness h = new Harness();
        h.initController();
        TMDevice dev = makeDevice("AA:03", SmartphoneManager.SmartphoneType.CARPLAY, true,
            TMDevice.ConnectionState.ACTIVATING);

        /* 1. Paired constraint release + requestUI(0) with DEVICE owner -> MODE then UI(0). */
        h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
        h.startRvcSession(dev);
        h.tmState.allowAccessTo(Resource.SCREEN);
        h.ctrl.requestModeChange(new IDSIAppState[0],
            new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
        h.ctrl.requestUI(0);
        check(h.sentUi.isEmpty() && h.sentModes.isEmpty(), "both deferred while STARTING");
        /* UI(1) is NOT deferred. */
        h.ctrl.requestUI(1);
        check(h.sentUi.size() == 1 && h.sentUi.get(0).intValue() == 1, "UI(1) passes through immediately");
        h.activate(dev);
        int modeIdx = h.logEvents.indexOf("MODE:deferred:requestConstraintsChange");
        int uiIdx = h.logEvents.lastIndexOf("UI:0");
        check(modeIdx >= 0 && uiIdx > modeIdx, "UI(0) flushed strictly after MODE: " + h.logEvents);

        /* 2. Transient TAKE->BORROW->UNBORROW cancels mode delta, still emits UI(0). */
        h.sentModes.clear(); h.sentUi.clear(); h.logEvents.clear();
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.tmState.allowAccessTo(Resource.SCREEN);
        h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
        h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 1, 2, 1, 1, 0)});
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3)}, "requestConstraintsChange");
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
        h.ctrl.requestUI(0);
        h.activate(dev);
        check(h.sentModes.isEmpty() && h.sentUi.size() == 1 && h.sentUi.get(0).intValue() == 0,
            "UI(0) emitted even when transient borrow canceled");

        /* 3. Auto-restore cancelled when live owner flipped to MAINUNIT (Settings/Radio). */
        h.sentUi.clear(); h.sentModes.clear();
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
        h.startRvcSession(dev);
        h.tmState.allowAccessTo(Resource.SCREEN);
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
        h.ctrl.requestUI(0);
        h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
        h.activate(dev);
        check(h.sentUi.isEmpty(), "auto-restore suppressed when owner is MAINUNIT");

        /* 4. Explicit user tap preserved even when TMState owner is still MAINUNIT, not downgraded by auto-restore. */
        h.sentUi.clear(); h.sentModes.clear();
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
        h.startRvcSession(dev);
        h.ctrl.requestUI(0); /* explicit tap */
        h.tmState.allowAccessTo(Resource.SCREEN);
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
        h.ctrl.requestUI(0); /* must not downgrade explicit tap */
        h.activate(dev);
        check(h.sentUi.size() == 1 && h.sentUi.get(0).intValue() == 0, "explicit tap preserved over MAINUNIT owner");

        /* 5. Superseding callNumber (requestUI2) cancels pending UI(0). */
        h.sentUi.clear(); h.sentUi2.clear();
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.tmState.allowAccessTo(Resource.SCREEN);
        h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 1, 2, 1, 1, 0)});
        h.ctrl.requestUI(0);
        ((IEventListener)h.ctrl).callNumber("12345");
        h.activate(dev);
        check(h.sentUi2.size() == 1 && "tel:12345".equals(h.sentUi2.get(0)), "callNumber sent");
        check(h.sentUi.isEmpty(), "generic UI(0) cancelled by superseding callNumber");

        /* 6. Manual menu exit (SCREEN MAINUNIT TAKE) cancels even explicit user tap. */
        h.sentUi.clear(); h.sentModes.clear();
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 2, 1, 2, 1, 1, 0)});
        h.ctrl.requestUI(0);
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 1, 2, 1, 1, 0)}, "menu-exit");
        h.activate(dev);
        check(h.sentUi.isEmpty(), "manual menu exit cancels pending UI(0)");

        /* 7. Pending tel: URL replayed via requestUI2; expired URL falls back to requestUI(0); HOME falls back to UI(0). */
        h.sentUi.clear(); h.sentUi2.clear();
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 1, 2, 1, 1, 0)});
        h.setPendingTelUrl("tel:+1555", System.currentTimeMillis());
        h.ctrl.requestUI(0);
        h.activate(dev);
        check(h.sentUi2.size() == 1 && "tel:+1555".equals(h.sentUi2.get(0)) && h.sentUi.isEmpty(),
            "pending tel URL replayed via requestUI2");

        h.sentUi.clear(); h.sentUi2.clear();
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 1, 2, 1, 1, 0)});
        h.setPendingTelUrl("tel:+1999", System.currentTimeMillis() - 10000L);
        h.ctrl.requestUI(0);
        h.activate(dev);
        check(h.sentUi2.isEmpty() && h.sentUi.size() == 1 && h.sentUi.get(0).intValue() == 0,
            "expired pending tel URL falls back to UI(0)");

        h.sentUi.clear(); h.sentUi2.clear();
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 1, 2, 1, 1, 0)});
        h.setPendingTelUrl(ConsoleKeyCarPlay.URL_HOME, System.currentTimeMillis());
        h.ctrl.requestUI(0);
        h.activate(dev);
        check(h.sentUi2.isEmpty() && h.sentUi.size() == 1 && h.sentUi.get(0).intValue() == 0,
            "parked HOME sentinel falls through to UI(0)");

        /* Parked app:<bundle> must ALSO fall through to UI(0) (never black-screen if iOS drops app:),
         * then dispatch requestUI2("app:...") on screen hand-over; and off-screen urlRequester.open("app:...")
         * must issue requestUI(1) first rather than requestUI2("app:...") directly. */
        h.sentUi.clear(); h.sentUi2.clear();
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 1, 2, 1, 1, 0)});
        h.setPendingTelUrl("app:com.apple.MobileSMS", System.currentTimeMillis());
        h.ctrl.requestUI(0);
        h.activate(dev);
        check(h.sentUi2.isEmpty() && h.sentUi.size() == 1 && h.sentUi.get(0).intValue() == 0,
            "parked app:<bundle> falls through to UI(0) instead of suppressing screen takeover");
        h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{ new org.dsi.ifc.carplay.Resource(2, 2) },
            new org.dsi.ifc.carplay.AppState[0], 1);
        check(h.sentUi2.size() == 1 && "app:com.apple.MobileSMS".equals(h.sentUi2.get(0)),
            "parked app:<bundle> dispatches on DEVICE screen hand-over: " + h.sentUi2);

        try {
            Field kf = CarplayDSILifecycleController.class.getDeclaredField("keyEventController");
            kf.setAccessible(true);
            Object keyCtrl = kf.get(h.lc);
            Method install = keyCtrl.getClass().getDeclaredMethod("installTouchpadSink");
            install.setAccessible(true);
            install.invoke(keyCtrl);

            /* Off-screen app:<bundle>: requestUI(1) first, then requestUI2 on hand-over;
             * queued UI(0) captured with that seq is skipped once hand-over consumed it. */
            h.sentUi.clear(); h.sentUi2.clear();
            h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{ new org.dsi.ifc.carplay.Resource(2, 1) },
                new org.dsi.ifc.carplay.AppState[0], 1);
            ConsoleKeyCarPlay.openUrl("app:net.whatsapp.WhatsApp", null);
            check(h.sentUi.size() == 1 && h.sentUi.get(0).intValue() == 1 && h.sentUi2.isEmpty(),
                "off-screen app:<bundle> sends requestUI(1) first: ui=" + h.sentUi + " ui2=" + h.sentUi2);
            h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{ new org.dsi.ifc.carplay.Resource(2, 2) },
                new org.dsi.ifc.carplay.AppState[0], 1);
            check(h.sentUi2.size() == 1 && "app:net.whatsapp.WhatsApp".equals(h.sentUi2.get(0)),
                "hand-over dispatches app:<bundle>: " + h.sentUi2);

            /* On-screen app:<bundle>: sends requestUI2 directly without extra requestUI(1). */
            h.sentUi.clear(); h.sentUi2.clear();
            ConsoleKeyCarPlay.openUrl("app:com.spotify.client", null);
            check(h.sentUi.isEmpty() && h.sentUi2.size() == 1 && "app:com.spotify.client".equals(h.sentUi2.get(0)),
                "on-screen app:<bundle> sends requestUI2 directly: ui=" + h.sentUi + " ui2=" + h.sentUi2);

            /* Reverse order: off-screen openUrl("app:...") during STARTING -> queued UI(0) captures
             * its seq -> SCREEN=DEVICE hand-over consumes and dispatches app:... -> activate()
             * flushes gate and skips redundant UI(0) via PENDING_URL_CONSUMED. */
            h.sentUi.clear(); h.sentUi2.clear();
            setConn(dev, TMDevice.ConnectionState.ACTIVATING);
            h.serviceStartedProp.accept(Boolean.FALSE);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 1, 2, 1, 1, 0)});
            ConsoleKeyCarPlay.openUrl("app:com.apple.MobileSMS", null);
            check(h.sentUi.size() == 1 && h.sentUi.get(0).intValue() == 1 && h.sentUi2.isEmpty(),
                "reverse-order off-screen app: sends UI(1): ui=" + h.sentUi + " ui2=" + h.sentUi2);
            h.ctrl.requestUI(0);
            h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{ new org.dsi.ifc.carplay.Resource(2, 2) },
                new org.dsi.ifc.carplay.AppState[0], 1);
            check(h.sentUi2.size() == 1 && "app:com.apple.MobileSMS".equals(h.sentUi2.get(0)),
                "reverse-order hand-over dispatches app:com.apple.MobileSMS: " + h.sentUi2);
            h.activate(dev);
            check(h.sentUi.size() == 1 && h.sentUi.get(0).intValue() == 1,
                "queued UI(0) skipped via PENDING_URL_CONSUMED after app: hand-over: " + h.sentUi);
        } finally {
            ConsoleKeyCarPlay.setUiRequester(null);
            ConsoleKeyCarPlay.setUrlRequester(null);
            ConsoleKeyCarPlay.setScreenChecker(null);
            ConsoleKeyCarPlay.setScreenResetter(null);
        }

        /* 8. Surviving MU call screen hold cancels pending UI(0) even when TMState.screenRestricted is false. */
        h.sentUi.clear(); h.sentModes.clear();
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.tmState.allowAccessTo(Resource.SCREEN);
        h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 1, 2, 1, 1, 0)});
        h.ctrl.requestUI(0);
        h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(1, 1, 0)},
            new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3)}, "mainunit call active");
        h.activate(dev);
        check(h.sentUi.isEmpty(), "surviving MU call screen hold cancels pending UI(0)");

        h.deinitController();
        passed++;
    }

    private static void awaitWaiting(Thread t, String msg) {
        long deadline = System.currentTimeMillis() + 5000L;
        while (t.getState() != Thread.State.WAITING && t.getState() != Thread.State.TIMED_WAITING) {
            check(t.isAlive(), "thread exited before waiting: " + msg);
            check(System.currentTimeMillis() < deadline, "TIMEOUT waiting for thread wait: " + msg);
            Thread.yield();
        }
    }

    private static void joinChecked(Thread t, AtomicReference<Throwable> err, String msg) throws Exception {
        t.join(5000L);
        check(!t.isAlive(), "thread did not finish: " + msg);
        if (err != null && err.get() != null) {
            throw new AssertionError("worker failed (" + msg + "): " + err.get(), err.get());
        }
    }

    private static void testResetsAndRebind() throws Exception {
        Harness h = new Harness();
        h.initController();
        h.initController(); /* repeated init must not duplicate observers */
        check(h.devListeners.size() == 1, "repeated init keeps single activeDeviceListener");

        TMDevice dev = makeDevice("AA:04", SmartphoneManager.SmartphoneType.CARPLAY, true,
            TMDevice.ConnectionState.ACTIVATING);

        /* 1. Real LoggingPropertyFactory false->false resets STARTING (StopService after timeout). */
        h.startRvcSession(dev);
        h.tmState.allowAccessTo(Resource.SCREEN);
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
        check(Boolean.FALSE.equals(h.serviceStartedProp.get()), "property already false");
        h.serviceStartedProp.accept(Boolean.FALSE); /* false -> false! */
        h.activate(dev);
        check(h.sentModes.isEmpty(), "false->false reset discarded deferred release");

        /* 2. stopService, removeDSIService, non-CarPlay deviceActivated, device lost/replaced. */
        for (int mode = 0; mode < 4; mode++) {
            setConn(dev, TMDevice.ConnectionState.ACTIVATING);
            h.serviceStartedProp.accept(Boolean.FALSE);
            h.activeDevice = dev;
            h.startRvcSession(dev);
            h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            if (mode == 0) h.ctrl.stopService();
            else if (mode == 1) h.callRemoveDsi();
            else if (mode == 2) {
                TMDevice aa = makeDevice("BB:01", SmartphoneManager.SmartphoneType.ANDROIDAUTO2, true,
                    TMDevice.ConnectionState.ACTIVE);
                h.activeDevice = aa;
                h.fireDeviceActivated(aa);
                h.drainTm();
            } else {
                h.notifyActiveDevice(TMDevice.INVALID);
            }
            h.activeDevice = dev;
            h.activate(dev);
            check(h.sentModes.isEmpty(), "reset mode " + mode + " discarded deferred release");
        }

        /* 3. Different CarPlay device ID activation ignored. */
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.startRvcSession(dev);
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
        TMDevice other = makeDevice("CC:99", SmartphoneManager.SmartphoneType.CARPLAY, true,
            TMDevice.ConnectionState.ACTIVE);
        h.fireDeviceActivated(other);
        h.drainTm();
        check(h.sentModes.isEmpty(), "other CarPlay device activation rejected");

        /* 4. Already-ACTIVE DSI rebind: schedules next-turn TM check, does NOT flush synchronously. */
        h.sentModes.clear(); h.drainTm();
        setConn(dev, TMDevice.ConnectionState.ACTIVE);
        h.serviceStartedProp.accept(Boolean.TRUE);
        h.activeDevice = dev;
        h.callRemoveDsi();
        h.callAddDsi();
        h.startRvcSession(dev);
        h.tmState.allowAccessTo(Resource.SCREEN);
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
        check(h.sentModes.isEmpty(), "rebind waits for next TM dispatcher turn");
        h.dioState = Harness.DIO_READY;
        h.drainTm();
        check(h.sentModes.size() == 1 && h.sentModes.get(0).res[0].transferType == 4,
            "rebind drained on next TM dispatcher turn");

        /* 5. Rebind whose device moved to ACTIVATING waits for normal deviceActivated. */
        h.sentModes.clear(); h.drainTm();
        h.callRemoveDsi();
        h.callAddDsi();
        h.startRvcSession(dev);
        h.tmState.allowAccessTo(Resource.SCREEN);
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.drainTm();
        check(h.sentModes.isEmpty(), "rebind in ACTIVATING waits for deviceActivated");
        h.activate(dev);
        check(h.sentModes.size() == 1, "flushed once deviceActivated arrived");

        /* 6. Rebind whose binding changed before TM turn discards stale rebind check. */
        h.sentModes.clear(); h.drainTm();
        setConn(dev, TMDevice.ConnectionState.ACTIVE);
        h.serviceStartedProp.accept(Boolean.TRUE);
        h.startRvcSession(dev);
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
        h.callRemoveDsi();
        h.drainTm();
        check(h.sentModes.isEmpty(), "stale rebind check after removeDSIService ignored");

        h.deinitController();
        check(h.devListeners.isEmpty(), "deinit removed activeDeviceListener");
        passed++;
    }

    private static void testConcurrencyAndThrowingFakes() throws Exception {
        final Harness h = new Harness();
        h.initController();
        final TMDevice dev = makeDevice("AA:05", SmartphoneManager.SmartphoneType.CARPLAY, true,
            TMDevice.ConnectionState.ACTIVATING);

        /* 1. Activation arriving while startService is in flight -> drains after startService returns. */
        final CountDownLatch inStart = new CountDownLatch(1);
        final CountDownLatch releaseStart = new CountDownLatch(1);
        h.onStartService = () -> {
            inStart.countDown();
            await(releaseStart, "releaseStart");
        };
        final AtomicReference<Throwable> starterErr = new AtomicReference<Throwable>();
        Thread starter = new Thread(() -> {
            try { h.startRvcSession(dev); } catch (Throwable e) { starterErr.set(e); }
        });
        starter.start();
        await(inStart, "inStart");
        h.tmState.allowAccessTo(Resource.SCREEN);
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
        h.serviceStartedProp.accept(Boolean.TRUE);
        setConn(dev, TMDevice.ConnectionState.ACTIVE);
        h.dioState = Harness.DIO_READY;
        h.fireDeviceActivated(dev);
        h.drainTm();
        check(h.sentModes.isEmpty(), "must not flush before startService returns");
        releaseStart.countDown();
        joinChecked(starter, starterErr, "starter");
        check(h.sentModes.size() == 1 && h.sentModes.get(0).res[0].transferType == 4,
            "flushed right after startService returned");
        h.onStartService = null;

        /* 2. Pause writer during FLUSHING MODE -> insert newer BORROW -> UNBORROW first, UI skipped, BORROW second. */
        h.sentModes.clear(); h.sentUi.clear(); h.logEvents.clear();
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
        h.startRvcSession(dev);
        h.tmState.allowAccessTo(Resource.SCREEN);
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
        h.ctrl.requestUI(0);

        final CountDownLatch inFlushMode = new CountDownLatch(1);
        final CountDownLatch releaseFlushMode = new CountDownLatch(1);
        final AtomicBoolean pausedOnce = new AtomicBoolean(false);
        h.onRequestModeChange = () -> {
            if (pausedOnce.compareAndSet(false, true)) {
                inFlushMode.countDown();
                await(releaseFlushMode, "releaseFlushMode");
            }
        };
        final AtomicReference<Throwable> actErr = new AtomicReference<Throwable>();
        Thread activator = new Thread(() -> {
            try { h.activate(dev); } catch (Throwable e) { actErr.set(e); }
        });
        activator.start();
        await(inFlushMode, "inFlushMode");
        /* Newer BORROW arrives while FLUSHING. */
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3)}, "new-borrow");
        releaseFlushMode.countDown();
        joinChecked(activator, actErr, "activator");
        h.onRequestModeChange = null;
        check(h.sentModes.size() == 2
            && h.sentModes.get(0).res[0].transferType == 4
            && h.sentModes.get(1).res[0].transferType == 3,
            "strict FIFO: UNBORROW then new BORROW, got " + h.sentModes);
        check(h.sentUi.isEmpty(), "stale UI(0) cancelled by newer BORROW during FLUSHING");

        /* 3. Pause writer during FLUSHING MODE -> removeDSIService -> addDSIService -> old UI never hits new binding. */
        h.sentModes.clear(); h.sentUi.clear(); h.sentTargetIds.clear();
        int preBindTarget = h.activeTargetId.get();
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
        h.startRvcSession(dev);
        h.tmState.allowAccessTo(Resource.SCREEN);
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
        h.ctrl.requestUI(0);
        final CountDownLatch inMode2 = new CountDownLatch(1);
        final CountDownLatch relMode2 = new CountDownLatch(1);
        final CountDownLatch unbindDone = new CountDownLatch(1);
        final AtomicBoolean p2 = new AtomicBoolean(false);
        h.onRequestModeChange = () -> {
            if (p2.compareAndSet(false, true)) {
                inMode2.countDown();
                await(relMode2, "relMode2");
            }
        };
        final AtomicReference<Throwable> act2Err = new AtomicReference<Throwable>();
        Thread act2 = new Thread(() -> {
            try { h.activate(dev); } catch (Throwable e) { act2Err.set(e); }
        });
        act2.start();
        await(inMode2, "inMode2");
        final AtomicReference<Throwable> unbindErr = new AtomicReference<Throwable>();
        Thread unbinder = new Thread(() -> {
            try {
                h.callRemoveDsi();
                h.callAddDsi();
            } catch (Throwable e) { unbindErr.set(e); }
            unbindDone.countDown();
        });
        unbinder.start();
        awaitWaiting(unbinder, "unbinder waiting for in-flight send");
        check(unbindDone.getCount() == 1, "removeDSIService waits for in-flight send");
        relMode2.countDown();
        await(unbindDone, "unbindDone");
        joinChecked(act2, act2Err, "act2");
        joinChecked(unbinder, unbindErr, "unbinder");
        h.onRequestModeChange = null;
        check(h.sentUi.isEmpty(), "UI(0) discarded after removeDSIService during FLUSHING");
        check(h.sentTargetIds.size() == 1 && h.sentTargetIds.get(0).intValue() == preBindTarget,
            "no old-epoch send hit new bound target: " + h.sentTargetIds + " vs pre=" + preBindTarget);

        /* 4. Race IDLE send against startService + concurrent send behind start Baton. */
        h.sentModes.clear(); h.logEvents.clear();
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        final CountDownLatch inIdle = new CountDownLatch(1);
        final CountDownLatch relIdle = new CountDownLatch(1);
        final AtomicBoolean p3 = new AtomicBoolean(false);
        h.onRequestModeChange = () -> {
            if (p3.compareAndSet(false, true)) {
                inIdle.countDown();
                await(relIdle, "relIdle");
            }
        };
        final AtomicReference<Throwable> idleErr = new AtomicReference<Throwable>();
        Thread idleSender = new Thread(() -> {
            try {
                h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(1, 1, 4, 0, 0, 0, 0)}, "idle-pre");
            } catch (Throwable e) { idleErr.set(e); }
        });
        idleSender.start();
        await(inIdle, "inIdle");
        final AtomicReference<Throwable> start2Err = new AtomicReference<Throwable>();
        Thread start2 = new Thread(() -> {
            try { h.startRvcSession(dev); } catch (Throwable e) { start2Err.set(e); }
        });
        start2.start();
        awaitWaiting(start2, "start2 waiting for Baton");
        /* Enqueued while start2 waits for Baton: must NOT fire after start2 while STARTING! */
        h.tmState.allowAccessTo(Resource.SCREEN);
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
        relIdle.countDown();
        joinChecked(idleSender, idleErr, "idleSender");
        joinChecked(start2, start2Err, "start2");
        h.onRequestModeChange = null;
        check(h.sentModes.size() == 1 && "idle-pre".equals(h.sentModes.get(0).reason),
            "only idle-pre ran before startService, behind-baton send coalesced: " + h.sentModes);
        int idleIdx = h.logEvents.indexOf("MODE:idle-pre");
        int startIdx = h.logEvents.indexOf("START");
        check(idleIdx >= 0 && startIdx > idleIdx, "idle-pre finished before START: " + h.logEvents);
        check(h.bufScreen != null && h.bufScreen.transferType == 3, "START buffer intact after behind-baton race");
        h.activate(dev);
        check(h.sentModes.size() == 2 && h.sentModes.get(1).res[0].transferType == 4,
            "behind-baton send flushed after activation");

        /* 5. Throwing startService aborts gate to IDLE; throwing/reentrant requestModeChange does not wedge. */
        h.sentModes.clear();
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.onStartService = () -> { throw new RuntimeException("boom-start"); };
        boolean threw = false;
        try { h.startRvcSession(dev); } catch (RuntimeException e) { threw = "boom-start".equals(e.getMessage()); }
        h.onStartService = null;
        check(threw, "startService rethrows");
        /* Gate must be IDLE now so a subsequent request passes through and writer is not wedged. */
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 0, 0, 0, 0)}, "post-throw");
        check(h.sentModes.size() == 1, "post-throw IDLE send passed through");

        final AtomicBoolean reentered = new AtomicBoolean(false);
        h.onRequestModeChange = () -> {
            if (reentered.compareAndSet(false, true)) {
                h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3)}, "reentrant");
                throw new RuntimeException("boom-mode");
            }
        };
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 0, 0, 0, 0)}, "outer");
        h.onRequestModeChange = null;
        check(h.sentModes.size() == 2 && "reentrant".equals(h.sentModes.get(1).reason),
            "reentrant send drained after outer threw without deadlock: " + h.sentModes);

        h.deinitController();
        passed++;
    }

    private static void testOwnershipTrackingAndStandaloneListener() throws Exception {
        Harness h = new Harness();
        h.initController();
        TMDevice dev = makeDevice("AA:06", SmartphoneManager.SmartphoneType.CARPLAY, true,
            TMDevice.ConnectionState.ACTIVATING);
        h.activeDevice = dev;

        /* 1. Canceled AUDIO BORROW->UNBORROW (owner 1) must NOT clear lastForwardedAudioType. */
        h.tmState.allowAccessTo(Resource.SCREEN);
        h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(1, 2, 1, 2, 1, 1, 0)});
        h.listener.updateMainAudioType(2, 1); /* media playing -> held */
        h.drainTm();
        h.forwardedAudioTypes.clear();
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(1, 1, 3, 1, 0, 0, 1)}, "audio paused");
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(1, 2, 4, 1, 0, 1, 1)}, "audio play");
        h.activate(dev);
        check(h.sentModes.isEmpty(), "canceled audio borrow emitted nothing, got " + h.sentModes);
        h.listener.updateMainAudioType(0, 1);
        h.drainTm();
        check(h.forwardedAudioTypes.isEmpty(), "canceled owner-1 audio borrow must not clear media hold");

        /* 2. Surviving deferred AUDIO BORROW (owner 1) clears media hold ONLY when actually sent. */
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(1, 2, 1, 2, 1, 1, 0)});
        h.listener.updateMainAudioType(2, 1);
        h.drainTm();
        h.forwardedAudioTypes.clear();
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(1, 1, 3, 1, 0, 0, 1)}, "audio paused");
        /* Still deferred -> hold intact */
        h.listener.updateMainAudioType(0, 1);
        h.drainTm();
        check(h.forwardedAudioTypes.isEmpty(), "deferred owner-1 audio borrow does not clear hold before send");
        h.activate(dev);
        check(h.sentModes.size() == 1 && h.sentModes.get(0).res[0].resourceID == 1,
            "surviving audio borrow actually flushed, got " + h.sentModes);
        h.listener.updateMainAudioType(0, 1);
        h.drainTm();
        check(h.forwardedAudioTypes.size() == 1 && h.forwardedAudioTypes.get(0).intValue() == 0,
            "surviving owner-1 audio borrow clears hold at send");

        /* 3. Deferred SCREEN UNBORROW (pOwner=1) must NOT overwrite a newer real DEVICE report. */
        setConn(dev, TMDevice.ConnectionState.ACTIVATING);
        h.serviceStartedProp.accept(Boolean.FALSE);
        h.startRvcSession(dev);
        h.tmState.allowAccessTo(Resource.SCREEN);
        h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
        h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{new org.dsi.ifc.carplay.Resource(2, 2)},
            new AppState[0], 1);
        check(h.isScreenOwnedByDevice(), "inbound DEVICE report set screenOwnedByDevice=true");
        h.activate(dev);
        check(h.isScreenOwnedByDevice(), "deferred UNBORROW (pOwner=1) must not overwrite newer DEVICE report");

        /* 4. Standalone 4-arg listener with null context & minimal Harness without IStateHandler/IDeviceManager. */
        DSICarplayListenerImpl standalone = new DSICarplayListenerImpl(h.log, h.tmDisp, noop(IEventBus.class), null);
        standalone.updateMode(new org.dsi.ifc.carplay.Resource[]{new org.dsi.ifc.carplay.Resource(2, 2)},
            new AppState[0], 1);
        Harness minimal = new Harness(false, false);
        minimal.initController();
        minimal.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3)});
        minimal.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
        check(minimal.sentModes.isEmpty(), "minimal harness still defers");
        minimal.fireDeviceActivated(dev);
        minimal.drainTm();
        check(minimal.sentModes.size() == 1 && minimal.sentModes.get(0).res[0].transferType == 4,
            "minimal harness flushes on CarPlay deviceActivated");
        minimal.deinitController();

        h.deinitController();
        passed++;
    }

    private static void testCodexDiffReviewFindingsD1ToD7() throws Exception {
        final ResourceSnap rvcBorrow = new ResourceSnap(2, 3, 1, 0, 0, 3, 1, 0);
        final ResourceSnap rvcUnborrow = new ResourceSnap(2, 4, 1, 0, 1, 1, 1, 0);
        final ResourceSnap audioBorrow = new ResourceSnap(1, 3, 1, 0, 0, 3, 1, 0);
        final ResourceSnap audioUnborrow = new ResourceSnap(1, 4, 0, 0, 0, 0, 1, 0);
        final ResourceSnap screenTake = new ResourceSnap(2, 1, 2, 1, 1, 0, 1, 0);
        final ResourceSnap screenUntake = new ResourceSnap(2, 2, 2, 1, 1, 0, 2, 0);
        final ResourceSnap audioTake = new ResourceSnap(1, 1, 2, 1, 1, 0, 1, 0);

        /* D1a: remove between start permit acquisition and beginStart must invalidate start. */
        {
            final List<ModeBatch> sent = new ArrayList<ModeBatch>();
            final CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) { sent.add(b); }
                public void sendUiZero(long urlSeq) {}
                public LiveState probeLiveState() { return new LiveState(true, false, false, false, false); }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            WriterPermit pA = g.acquireStartPermit("start-A");
            final AtomicReference<Throwable> err = new AtomicReference<Throwable>();
            Thread tB = new Thread(() -> {
                try {
                    WriterPermit pB = g.acquireBindPermit(false, "remove");
                    g.commitBinding(pB);
                    g.releaseWriter(pB);
                } catch (Throwable t) { err.set(t); }
            });
            tB.start();
            long deadline = System.currentTimeMillis() + 5000L;
            while (g.getPendingBindingEpoch() == 0L) {
                check(System.currentTimeMillis() < deadline, "D1a pendingBindingEpoch");
                Thread.yield();
            }
            StartToken tokA = g.beginStart(pA, new ResourceSnap[]{rvcBorrow}, null,
                new LiveState(true, true, false, false, false), "A", false);
            check(tokA == null, "D1a superseded start must return null token");
            g.completeStart(tokA);
            g.releaseWriter(pA);
            joinChecked(tB, err, "D1a remove");
            check(g.getState() == CarPlayStartModeGate.STATE_IDLE, "D1a state IDLE");
            check(g.getSessionDeviceKey() == null, "D1a key null");
            check(g.getInstalledBindingEpoch() == 1L, "D1a installed epoch 1");
        }

        /* D1b: reset(stop) during IDLE reservation gap invalidates unbegun start. */
        {
            final CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) {}
                public void sendUiZero(long urlSeq) {}
                public LiveState probeLiveState() { return new LiveState(true, false, false, false, false); }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            WriterPermit p = g.acquireStartPermit("start");
            g.reset("stop");
            StartToken tok = g.beginStart(p, new ResourceSnap[]{rvcBorrow}, null,
                new LiveState(true, true, false, false, false), "A", false);
            check(tok == null && g.getState() == CarPlayStartModeGate.STATE_IDLE, "D1b stop invalidates unbegun start");
            g.releaseWriter(p);
        }

        /* D1c: submit UI inside ACTIVE callback, reset for stop -> UI must NOT fire in IDLE. */
        {
            final AtomicInteger uiCount = new AtomicInteger();
            final AtomicReference<CarPlayStartModeGate> gRef = new AtomicReference<CarPlayStartModeGate>();
            CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) {
                    gRef.get().submitUiZero(false, -1L, -1L);
                    gRef.get().reset("stop");
                }
                public void sendUiZero(long urlSeq) { uiCount.incrementAndGet(); }
                public LiveState probeLiveState() { return new LiveState(true, false, false, false, false); }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            gRef.set(g);
            WriterPermit p = g.acquireStartPermit("s");
            StartToken t = g.beginStart(p, new ResourceSnap[]{screenTake}, null,
                new LiveState(true, false, false, false, false), "A", false);
            g.completeStart(t); g.releaseWriter(p);
            g.onDeviceActivated("A");
            check(g.getState() == CarPlayStartModeGate.STATE_ACTIVE, "D1c active");
            g.submitModeChange(new ResourceSnap[]{rvcBorrow}, null, "active-cb");
            check(uiCount.get() == 0 && g.getState() == CarPlayStartModeGate.STATE_IDLE,
                "D1c queued UI dropped on stop in ACTIVE callback");
        }

        /* D2a: device key preserved across FLUSHING; switching target A->B inside first send blocks A's UI. */
        {
            final AtomicReference<Object> currentTarget = new AtomicReference<Object>("A");
            final AtomicReference<Object> seenKeyInFlush = new AtomicReference<Object>();
            final AtomicInteger uiCount = new AtomicInteger();
            final AtomicReference<CarPlayStartModeGate> gRef = new AtomicReference<CarPlayStartModeGate>();
            CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) {
                    seenKeyInFlush.set(gRef.get().getSessionDeviceKey());
                    currentTarget.set("B");
                }
                public void sendUiZero(long urlSeq) { uiCount.incrementAndGet(); }
                public LiveState probeLiveState() { return new LiveState(true, false, false, false, false); }
                public boolean isActivationStillValid(Object s, Object e) {
                    return s != null && s.equals(currentTarget.get()) && (e == null || e.equals(currentTarget.get()));
                }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            gRef.set(g);
            WriterPermit p = g.acquireStartPermit("s");
            StartToken t = g.beginStart(p, new ResourceSnap[]{rvcBorrow}, null,
                new LiveState(true, true, false, false, false), "A", false);
            g.completeStart(t); g.releaseWriter(p);
            g.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
            g.submitUiZero(false, -1L, -1L);
            g.onDeviceActivated("A");
            check("A".equals(seenKeyInFlush.get()), "D2a session key A visible during FLUSHING, got " + seenKeyInFlush.get());
            check(uiCount.get() == 0, "D2a A's explicit UI must NOT fire on B");
        }

        /* D2c/D2d: stale non-CarPlay deviceActivated ignored while CarPlay still selected; unequal keys rejected with null dm. */
        {
            Harness h = new Harness();
            h.initController();
            TMDevice cp = makeDevice("AA:10", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            TMDevice aa = makeDevice("BB:10", SmartphoneManager.SmartphoneType.ANDROIDAUTO2, false,
                TMDevice.ConnectionState.CONNECTED);
            h.startRvcSession(cp);
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            h.fireDeviceActivated(aa);
            h.drainTm();
            h.activate(cp);
            check(h.sentModes.size() == 1, "D2c stale non-CarPlay callback did not reset selected CarPlay");
            h.deinitController();
        }

        /* D3a/D3b: call-end UNBORROW and PHONE=false snapshot filtered during FLUSHING while screen restricted / call active. */
        {
            final List<ModeBatch> sent = new ArrayList<ModeBatch>();
            final List<Boolean> delayedFlags = new ArrayList<Boolean>();
            final AtomicReference<LiveState> live = new AtomicReference<LiveState>(
                new LiveState(true, true, false, false, false));
            final AtomicReference<CarPlayStartModeGate> gRef = new AtomicReference<CarPlayStartModeGate>();
            CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) {
                    sent.add(b);
                    delayedFlags.add(Boolean.valueOf(d));
                    if (sent.size() == 1) {
                        /* Full PHONE=false snapshot during active call -> filtered! */
                        gRef.get().submitModeChange(new ResourceSnap[0],
                            new AppSnap[]{new AppSnap(1, false, 0)}, "requestConstraintsChange");
                        /* Call end UNBORROW while screenRestricted still true -> screen UNBORROW filtered, audio + PHONE=false kept! */
                        gRef.get().submitModeChange(new ResourceSnap[]{rvcUnborrow, audioUnborrow},
                            new AppSnap[]{new AppSnap(1, false, 0)}, "mainunit call inactive");
                    }
                }
                public void sendUiZero(long urlSeq) {}
                public LiveState probeLiveState() { return live.get(); }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            gRef.set(g);
            WriterPermit p = g.acquireStartPermit("s");
            StartToken t = g.beginStart(p, new ResourceSnap[]{rvcBorrow},
                new AppSnap[]{new AppSnap(1, false, 0)}, live.get(), "A", false);
            g.completeStart(t); g.releaseWriter(p);
            g.submitModeChange(new ResourceSnap[]{rvcBorrow, audioBorrow},
                new AppSnap[]{new AppSnap(1, true, 0)}, "mainunit call active");
            g.onDeviceActivated("A");
            check(sent.size() == 2, "D3a/D3b expected 2 sends (PHONE=false snapshot fully dropped), got " + sent.size());
            check(Boolean.TRUE.equals(delayedFlags.get(1)), "D6 queued flushing send gets delayed=true");
            ModeBatch second = sent.get(1);
            for (ResourceSnap r : second.resources) {
                check(r.resourceId != 2, "D3a screen UNBORROW must be filtered while screenRestricted=true");
            }
            check(second.resources.length == 1 && second.resources[0].resourceId == 1, "D3a audio UNBORROW preserved");
            check(second.appStates.length == 1 && !second.appStates[0].state, "D3a PHONE=false preserved");
        }

        /* D3c: unattributed initial BORROW -> constraint ON -> HFP release -> constraint OFF -> emits HFP UNBORROW! */
        {
            final List<ModeBatch> sent = new ArrayList<ModeBatch>();
            final AtomicReference<LiveState> live = new AtomicReference<LiveState>(
                new LiveState(true, false, false, false, false));
            CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) { sent.add(b); }
                public void sendUiZero(long urlSeq) {}
                public LiveState probeLiveState() { return live.get(); }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            WriterPermit p = g.acquireStartPermit("s");
            StartToken t = g.beginStart(p, new ResourceSnap[]{rvcBorrow}, null, live.get(), "A", false);
            g.completeStart(t); g.releaseWriter(p);
            g.submitModeChange(new ResourceSnap[]{rvcBorrow}, null, "requestConstraintsChange");
            g.submitModeChange(new ResourceSnap[]{new ResourceSnap(2, 4, 0, 0, 0, 0, 1, 0)},
                null, "unborrow after activating while call active");
            g.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
            g.onDeviceActivated("A");
            check(sent.size() == 1 && sent.get(0).resources[0].transferType == 4,
                "D3c remembered HFP release emitted once constraint cleared");
        }

        /* D3d: unknown SRC_OTHER release does NOT clear seeded unattributed baseline (e.g. CN dual audio borrow). */
        {
            final List<ModeBatch> sent = new ArrayList<ModeBatch>();
            CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) { sent.add(b); }
                public void sendUiZero(long urlSeq) {}
                public LiveState probeLiveState() { return new LiveState(true, false, false, false, false); }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            WriterPermit p = g.acquireStartPermit("s");
            StartToken t = g.beginStart(p, new ResourceSnap[]{audioBorrow}, null,
                new LiveState(true, true, false, false, false), "A", false);
            g.completeStart(t); g.releaseWriter(p);
            g.submitModeChange(new ResourceSnap[]{audioUnborrow}, null, "unknown-other");
            g.onDeviceActivated("A");
            check(sent.isEmpty(), "D3d SRC_OTHER must not clear seeded unattributed borrow");
        }

        /* D3e: deferred exposing UNTAKE emits in separate follow-up send when hold clears during FLUSHING. */
        {
            final List<ModeBatch> sent = new ArrayList<ModeBatch>();
            final AtomicReference<LiveState> live = new AtomicReference<LiveState>(
                new LiveState(true, true, false, false, false));
            final AtomicReference<CarPlayStartModeGate> gRef = new AtomicReference<CarPlayStartModeGate>();
            CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) {
                    sent.add(b);
                    if (sent.size() == 1) {
                        live.set(new LiveState(true, false, false, false, false));
                        gRef.get().submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
                    }
                }
                public void sendUiZero(long urlSeq) {}
                public LiveState probeLiveState() { return live.get(); }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            gRef.set(g);
            WriterPermit p = g.acquireStartPermit("s");
            StartToken t = g.beginStart(p, new ResourceSnap[]{screenTake}, null,
                new LiveState(true, false, false, false, false), "A", false);
            g.completeStart(t); g.releaseWriter(p);
            g.submitModeChange(new ResourceSnap[]{screenUntake}, null, "changeState");
            g.submitModeChange(new ResourceSnap[]{rvcBorrow}, null, "requestConstraintsChange");
            g.onDeviceActivated("A");
            check(sent.size() == 3
                && sent.get(0).resources[0].transferType == 3
                && sent.get(1).resources[0].transferType == 4
                && sent.get(2).resources[0].transferType == 2,
                "D3e BORROW, then UNBORROW, then deferred UNTAKE in 3 separate sends, got " + sent.size());
        }

        /* D4a/D4b/D4c: invalid early B doesn't suppress rebind; negative rebind doesn't reset ACTIVE. */
        {
            final AtomicInteger rechecks = new AtomicInteger();
            final AtomicReference<long[]> lastRecheck = new AtomicReference<long[]>();
            CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) {}
                public void sendUiZero(long urlSeq) {}
                public LiveState probeLiveState() { return new LiveState(true, false, false, false, false); }
                public boolean isActivationStillValid(Object s, Object e) { return "A".equals(s) && "A".equals(e); }
                public void scheduleRebindCheck(long gen, long ep) {
                    rechecks.incrementAndGet();
                    lastRecheck.set(new long[]{gen, ep});
                }
            });
            WriterPermit p = g.acquireStartPermit("rebind");
            StartToken t = g.beginStart(p, new ResourceSnap[]{rvcBorrow}, null,
                new LiveState(true, true, false, false, false), "A", true);
            g.onDeviceActivated("B"); /* mismatched early event */
            g.completeStart(t);
            g.releaseWriter(p);
            check(rechecks.get() == 1, "D4a invalid early B must still schedule rebind check");

            /* Activate via A, then run stale negative rebind check -> must NOT reset ACTIVE! */
            g.onDeviceActivated("A");
            check(g.getState() == CarPlayStartModeGate.STATE_ACTIVE, "D4c active");
            long[] rc = lastRecheck.get();
            g.onRebindCheck(rc[0], rc[1], false, false);
            check(g.getState() == CarPlayStartModeGate.STATE_ACTIVE, "D4c negative rebind must not reset ACTIVE");

            /* D4b: valid A followed by mismatched B before completeStart -> A preserved. */
            p = g.acquireStartPermit("rebind2");
            t = g.beginStart(p, new ResourceSnap[]{rvcBorrow}, null,
                new LiveState(true, true, false, false, false), "A", true);
            g.onDeviceActivated("A");
            g.onDeviceActivated("B");
            g.completeStart(t);
            g.releaseWriter(p);
            check(g.getState() == CarPlayStartModeGate.STATE_ACTIVE, "D4b valid A preserved over later B");
        }

        /* D5a/D5b/D5d: stale auto token rejected; cancelPendingUi drops queued UI; auto rejected on null probe. */
        {
            final AtomicInteger uiCount = new AtomicInteger();
            final AtomicReference<LiveState> live = new AtomicReference<LiveState>(
                new LiveState(true, false, false, false, false));
            final AtomicReference<CarPlayStartModeGate> gRef = new AtomicReference<CarPlayStartModeGate>();
            CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) {
                    /* D5b: submit UI then cancelPendingUi inside FLUSHING callback. */
                    gRef.get().submitUiZero(false, -1L, -1L);
                    gRef.get().cancelPendingUi();
                }
                public void sendUiZero(long urlSeq) { uiCount.incrementAndGet(); }
                public LiveState probeLiveState() { return live.get(); }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            gRef.set(g);
            WriterPermit p = g.acquireStartPermit("s1");
            StartToken t1 = g.beginStart(p, new ResourceSnap[]{rvcBorrow}, null,
                new LiveState(true, true, false, false, false), "A", false);
            g.completeStart(t1); g.releaseWriter(p);

            p = g.acquireStartPermit("s2");
            StartToken t2 = g.beginStart(p, new ResourceSnap[]{rvcBorrow}, null,
                new LiveState(true, true, false, false, false), "A", false);
            g.completeStart(t2); g.releaseWriter(p);
            g.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
            /* D5a: stale t1 generation auto-restore must be rejected, not promoted to explicit! */
            g.submitUiZero(true, t1.generation, t1.bindingEpoch);
            g.onDeviceActivated("A");
            check(uiCount.get() == 0, "D5a/D5b stale auto and canceled queued UI must NOT fire");

            /* D5d: auto-restore rejected when probeLiveState returns null. */
            live.set(null);
            p = g.acquireStartPermit("s3");
            StartToken t3 = g.beginStart(p, new ResourceSnap[]{screenTake}, null,
                new LiveState(true, false, false, false, true), "A", false);
            g.completeStart(t3); g.releaseWriter(p);
            g.submitUiZero(true, t3.generation, t3.bindingEpoch);
            g.onDeviceActivated("A");
            check(uiCount.get() == 0, "D5d auto-restore rejected when probeLiveState returns null");
        }

        /* D5e: consuming a parked URL before generic replay does not resend it. */
        {
            Harness h = new Harness();
            h.initController();
            TMDevice dev = makeDevice("AA:11", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 1, 2, 1, 1, 0)});
            h.setPendingTelUrl("tel:+1777", System.currentTimeMillis());
            h.ctrl.requestUI(0);
            /* Real DEVICE report consumes the parked URL before activation flush. */
            h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{new org.dsi.ifc.carplay.Resource(2, 2)},
                new AppState[0], 1);
            check(h.sentUi2.size() == 1 && "tel:+1777".equals(h.sentUi2.get(0)), "parked URL consumed on DEVICE");
            h.activate(dev);
            check(h.sentUi2.size() == 1 && h.sentUi.isEmpty(),
                "D5e consumed URL must NOT be sent twice or followed by generic UI(0): " + h.logEvents);
            h.deinitController();
        }

        /* D6b: synchronous throw from requestModeChange rolls back speculative ownership/audio hold
         * unless a reentrant inbound report bumped the revision. */
        {
            Harness h = new Harness();
            h.initController();
            TMDevice dev = makeDevice("AA:12", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(1, 2, 1, 2, 1, 1, 0)});
            h.activate(dev);
            h.listener.updateMainAudioType(2, 1);
            h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{new org.dsi.ifc.carplay.Resource(2, 2)},
                new AppState[0], 1);
            h.drainTm();
            h.forwardedAudioTypes.clear();
            h.onRequestModeChange = () -> { throw new RuntimeException("sync-fail"); };
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3), dsiRes(1, 1, 3, 1, 0, 0, 1)}, "audio paused");
            h.onRequestModeChange = null;
            check(h.isScreenOwnedByDevice(), "D6b screenOwnedByDevice rolled back on throw");
            h.listener.updateMainAudioType(0, 1);
            h.drainTm();
            check(h.forwardedAudioTypes.isEmpty(), "D6b media hold rolled back on throw");
            h.deinitController();
        }

        /* D7: failed first batch cancels dependent UI and dependent second-batch resource, keeps independent resource. */
        {
            final List<ModeBatch> sent = new ArrayList<ModeBatch>();
            final AtomicInteger uiCount = new AtomicInteger();
            final AtomicBoolean first = new AtomicBoolean(true);
            CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) {
                    sent.add(b);
                    if (first.compareAndSet(true, false)) {
                        throw new RuntimeException("first-failed");
                    }
                }
                public void sendUiZero(long urlSeq) { uiCount.incrementAndGet(); }
                public LiveState probeLiveState() { return new LiveState(true, false, false, false, true); }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            WriterPermit p = g.acquireStartPermit("s");
            StartToken t = g.beginStart(p, new ResourceSnap[]{rvcBorrow, audioBorrow}, null,
                new LiveState(true, true, true, false, true), "A", false);
            g.completeStart(t); g.releaseWriter(p);
            g.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
            g.submitModeChange(new ResourceSnap[]{screenTake}, null, "changeState");
            g.submitUiZero(false, -1L, -1L);
            g.onDeviceActivated("A");
            check(sent.size() == 1, "D7 dependent second batch (same resId=2) cancelled after first threw, got " + sent.size());
            check(uiCount.get() == 0, "D7 dependent UI cancelled after first threw");
            check(g.getState() == CarPlayStartModeGate.STATE_ACTIVE, "D7 writer recovered cleanly");
        }

        /* D1d: unbegun start queued behind IDLE send + behind-baton send + stop -> neither runs. */
        {
            final List<String> ops = Collections.synchronizedList(new ArrayList<String>());
            final CountDownLatch inIdle = new CountDownLatch(1);
            final CountDownLatch relIdle = new CountDownLatch(1);
            final CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) {
                    ops.add(b.reason);
                    if ("idle".equals(b.reason)) {
                        inIdle.countDown();
                        await(relIdle, "D1d relIdle");
                    }
                }
                public void sendUiZero(long urlSeq) { ops.add("UI"); }
                public LiveState probeLiveState() { return new LiveState(true, false, false, false, false); }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            final AtomicReference<Throwable> e1 = new AtomicReference<Throwable>();
            final AtomicReference<Throwable> e2 = new AtomicReference<Throwable>();
            final AtomicReference<StartToken> gotTok = new AtomicReference<StartToken>();
            Thread t1 = new Thread(() -> {
                try { g.submitModeChange(new ResourceSnap[]{audioTake}, null, "idle"); }
                catch (Throwable t) { e1.set(t); }
            });
            t1.start();
            await(inIdle, "D1d inIdle");
            Thread t2 = new Thread(() -> {
                try {
                    WriterPermit p = g.acquireStartPermit("start");
                    gotTok.set(g.beginStart(p, new ResourceSnap[]{rvcBorrow}, null,
                        new LiveState(true, true, false, false, false), "A", false));
                    g.releaseWriter(p);
                } catch (Throwable t) { e2.set(t); }
            });
            t2.start();
            awaitWaiting(t2, "D1d start waiting");
            g.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "behind-baton");
            g.reset("stop");
            relIdle.countDown();
            joinChecked(t1, e1, "D1d idle");
            joinChecked(t2, e2, "D1d start");
            check(gotTok.get() == null, "D1d superseded start returned null");
            check(ops.size() == 1 && "idle".equals(ops.get(0)), "D1d behind-baton dropped on stop: " + ops);
        }

        /* D2b & D2d: handleActiveDeviceState A->B during FLUSHING resets A; unequal keys rejected with null dm. */
        {
            Harness h = new Harness(true, false);
            h.initController();
            TMDevice devA = makeDevice("AA:20", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            TMDevice devB = makeDevice("BB:20", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVE);
            h.serviceStartedProp.accept(Boolean.TRUE);
            Method m = h.ctrl.getClass().getDeclaredMethod("checkActivationStillValid", Object.class, Object.class);
            m.setAccessible(true);
            check(!((Boolean)m.invoke(h.ctrl, devA.getUniqueID(), devB.getUniqueID())).booleanValue(),
                "D2d unequal keys rejected even when IDeviceManager is null");
            h.deinitController();

            Harness hb = new Harness();
            hb.initController();
            hb.startRvcSession(devA);
            hb.tmState.allowAccessTo(Resource.SCREEN);
            hb.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            hb.ctrl.requestUI(0);
            hb.onRequestModeChange = () -> hb.notifyActiveDevice(devB);
            hb.activate(devA);
            hb.onRequestModeChange = null;
            check(hb.sentUi.isEmpty(), "D2b handleActiveDeviceState A->B during FLUSHING stopped A's UI");
            hb.deinitController();
        }

        /* D5c: paired constraint release + UI(0) queued during FLUSHING preserves autoRestore and rejects on MAINUNIT. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:21", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.startRvcSession(dev);
            h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(3, 1, 1)}, new IDSIResource[0], "siri");
            final AtomicBoolean fired = new AtomicBoolean(false);
            h.onRequestModeChange = () -> {
                if (fired.compareAndSet(false, true)) {
                    h.tmState.allowAccessTo(Resource.SCREEN);
                    h.ctrl.requestModeChange(new IDSIAppState[0],
                        new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
                    h.ctrl.requestUI(0);
                    h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
                }
            };
            h.activate(dev);
            h.onRequestModeChange = null;
            check(h.sentUi.isEmpty(), "D5c paired UI queued during FLUSHING stayed autoRestore and dropped on MAINUNIT");
            h.deinitController();
        }

        /* D6a: queued owner-1 UNBORROW during FLUSHING must NOT overwrite newer inbound DEVICE report. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:22", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.startRvcSession(dev);
            h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(3, 1, 1)}, new IDSIResource[0], "siri");
            final AtomicBoolean fired = new AtomicBoolean(false);
            h.onRequestModeChange = () -> {
                if (fired.compareAndSet(false, true)) {
                    h.tmState.allowAccessTo(Resource.SCREEN);
                    h.ctrl.requestModeChange(new IDSIAppState[0],
                        new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
                    h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{new org.dsi.ifc.carplay.Resource(2, 2)},
                        new AppState[0], 1);
                }
            };
            h.activate(dev);
            h.onRequestModeChange = null;
            check(h.sentModes.size() == 2 && h.sentModes.get(1).res[0].transferType == 4, "D6a queued UNBORROW sent");
            check(h.isScreenOwnedByDevice(), "D6a queued owner-1 UNBORROW preserved newer inbound DEVICE ownership");
            h.deinitController();
        }

        /* D6b (reentrant): reentrant inbound report before throw is NOT erased by rollback. */
        {
            final Harness h = new Harness();
            h.initController();
            TMDevice dev = makeDevice("AA:23", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(1, 2, 1, 2, 1, 1, 0)});
            h.activate(dev);
            h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{new org.dsi.ifc.carplay.Resource(2, 1)},
                new AppState[0], 1);
            check(!h.isScreenOwnedByDevice(), "D6b-r initially MAINUNIT");
            h.onRequestModeChange = () -> {
                h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{new org.dsi.ifc.carplay.Resource(2, 2)},
                    new AppState[0], 1);
                throw new RuntimeException("sync-fail-after-report");
            };
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3)}, "borrow");
            h.onRequestModeChange = null;
            check(h.isScreenOwnedByDevice(), "D6b-r rollback did not erase reentrant DEVICE report");
            h.deinitController();
        }

        /* D8: verify real stock CarplayUtils inversion / CN dual-borrow table via reflection. */
        {
            Class<?> cu = Class.forName("de.audi.app.terminalmode.dsi.carplay.CarplayUtils");
            boolean isCn = false;
            try {
                Method m = cu.getMethod("getDsiTransferType", int.class, boolean.class);
                isCn = true;
                int screenT = ((Integer)m.invoke(null, Integer.valueOf(1), Boolean.TRUE)).intValue();
                int audioT = ((Integer)m.invoke(null, Integer.valueOf(1), Boolean.FALSE)).intValue();
                check(screenT == 3 && audioT == 3,
                    "D8 CN CarplayUtils row 1 (RVC restricted) must be dual BORROW (3,3), got " + screenT + "," + audioT);
            } catch (NoSuchMethodException e) {
                Method m = cu.getMethod("getDsiTransferType", int.class, boolean.class, boolean.class);
                int screenT = ((Integer)m.invoke(null, Integer.valueOf(1), Boolean.TRUE, Boolean.TRUE)).intValue();
                int audioT = ((Integer)m.invoke(null, Integer.valueOf(1), Boolean.FALSE, Boolean.TRUE)).intValue();
                check(screenT == 3 && audioT == 1,
                    "D8 US CarplayUtils row 1 (RVC restricted) must be (3,1), got " + screenT + "," + audioT);
            }
        }

        passed++;
    }

    private static IDSIResource stockCarPlayRes(int hmiId, int owner, int row) throws Exception {
        Class<?> cls = Class.forName("de.audi.app.terminalmode.dsi.carplay.CarPlayResource");
        return (IDSIResource)cls.getConstructor(int.class, int.class, int.class)
            .newInstance(Integer.valueOf(hmiId), Integer.valueOf(owner), Integer.valueOf(row));
    }

    private static int findResType(SentMode sm, int dsiId) {
        if (sm == null || sm.res == null) return 0;
        for (ResourceRequest r : sm.res) {
            if (r.resourceID == dsiId) return r.transferType;
        }
        return 0;
    }

    private static List<Integer> screenTransfers(List<SentMode> modes) {
        List<Integer> out = new ArrayList<Integer>();
        for (SentMode sm : modes) {
            int t = findResType(sm, 2);
            if (t != 0) out.add(Integer.valueOf(t));
        }
        return out;
    }

    private static List<Integer> audioTransfers(List<SentMode> modes) {
        List<Integer> out = new ArrayList<Integer>();
        for (SentMode sm : modes) {
            int t = findResType(sm, 1);
            if (t != 0) out.add(Integer.valueOf(t));
        }
        return out;
    }

    private static CarPlayStartModeGate getGate(Harness h) throws Exception {
        Field f = h.ctrl.getClass().getDeclaredField("startModeGate");
        f.setAccessible(true);
        return (CarPlayStartModeGate)f.get(h.ctrl);
    }

    private static int getGateListSize(CarPlayStartModeGate g, String fieldName) throws Exception {
        Field f = CarPlayStartModeGate.class.getDeclaredField(fieldName);
        f.setAccessible(true);
        Object v = f.get(g);
        if (v == null) return 0;
        return ((java.util.List<?>)v).size();
    }

    private static CarPlayDSIManager createStockManager(Harness h, IStateHandler stateHandler) throws Exception {
        CarplaySmartphoneProperties props = null;
        for (java.lang.reflect.Constructor<?> c : CarplaySmartphoneProperties.class.getConstructors()) {
            Class<?>[] pt = c.getParameterTypes();
            if (pt.length == 2) {
                props = (CarplaySmartphoneProperties)c.newInstance(h.lc, h.log);
                break;
            } else if (pt.length == 3) {
                props = (CarplaySmartphoneProperties)c.newInstance(h.lc, h.log, noop(pt[2]));
                break;
            }
        }
        check(props != null, "createStockManager: constructed CarplaySmartphoneProperties");
        CarPlayDSIManager mgr = new CarPlayDSIManager(h.ctx, h.lc, stateHandler, props);
        h.dsiManager = mgr;
        return mgr;
    }

    private static void testRoundTwoFindingsR1ToR7() throws Exception {
        final ResourceSnap rvcBorrow = new ResourceSnap(2, 3, 1, 0, 0, 3, 1, 0);
        final ResourceSnap rvcUnborrow = new ResourceSnap(2, 4, 1, 0, 1, 1, 1, 0);
        final ResourceSnap screenTake = new ResourceSnap(2, 1, 2, 1, 1, 0, 1, 0);
        final ResourceSnap screenUntake = new ResourceSnap(2, 2, 2, 1, 1, 0, 2, 0);
        final ResourceSnap audioTake = new ResourceSnap(1, 1, 2, 1, 1, 0, 1, 0);

        /* R1: renewed RVC inside first release must NOT emit UNTAKE (2) before BORROW (3). */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:30", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.MAINUNIT);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                stockCarPlayRes(1, 1, 5), stockCarPlayRes(3, 1, 5)
            });
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            h.ctrl.requestUI(0);
            /* Owner change to DEVICE using real stock CarPlayResource row 0 (inverts TAKE -> UNTAKE). */
            h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{
                stockCarPlayRes(1, 2, 0), stockCarPlayRes(3, 2, 0)
            }, "changeState");
            final AtomicBoolean renewed = new AtomicBoolean(false);
            h.onRequestModeChange = () -> {
                if (renewed.compareAndSet(false, true)) {
                    h.tmState.restrictAccessTo(Resource.SCREEN);
                    h.ctrl.requestModeChange(new IDSIAppState[0],
                        new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3)}, "requestConstraintsChange");
                }
            };
            h.activate(dev);
            h.onRequestModeChange = null;
            List<Integer> st = screenTransfers(h.sentModes);
            check(st.equals(Arrays.asList(Integer.valueOf(4), Integer.valueOf(3))),
                "R1 screen transfers must be [4, 3] with NO exposing UNTAKE (2), got " + st);
            check(h.sentUi.isEmpty(), "R1 UI cancelled on renewed RVC");

            /* R2 follow-through: later release in ACTIVE emits the parked UNTAKE (2) once! */
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            st = screenTransfers(h.sentModes);
            check(st.equals(Arrays.asList(Integer.valueOf(4), Integer.valueOf(3), Integer.valueOf(4), Integer.valueOf(2))),
                "R1+R2 after ACTIVE release screen transfers must be [4, 3, 4, 2], got " + st);
            h.deinitController();
        }

        /* R1b: pure-gate initial TAKE, pending UNTAKE, no recorded hold, live screenRestricted=true -> withheld! */
        {
            final List<ModeBatch> sent = new ArrayList<ModeBatch>();
            final AtomicReference<LiveState> live = new AtomicReference<LiveState>(
                new LiveState(true, true, false, false, false));
            CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) { sent.add(b); }
                public void sendUiZero(long u) {}
                public LiveState probeLiveState() { return live.get(); }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            WriterPermit p = g.acquireStartPermit("s");
            StartToken t = g.beginStart(p, new ResourceSnap[]{screenTake}, null,
                new LiveState(true, false, false, false, false), "A", false);
            g.completeStart(t); g.releaseWriter(p);
            g.submitModeChange(new ResourceSnap[]{screenUntake}, null, "changeState");
            g.onDeviceActivated("A");
            check(sent.isEmpty(), "R1b UNTAKE withheld when live screenRestricted=true before command arrives");
        }

        /* R2 variants: TAKE->UNTAKE->BORROW->ACTIVE->(failed release | release | superseded TAKE | stop). */
        {
            /* (a) release in ACTIVE emits UNTAKE once; second release does not duplicate. */
            final List<ModeBatch> sent = new ArrayList<ModeBatch>();
            final AtomicReference<LiveState> live = new AtomicReference<LiveState>(
                new LiveState(true, true, false, false, false));
            final AtomicBoolean failNext = new AtomicBoolean(false);
            CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) {
                    if (failNext.compareAndSet(true, false)) throw new RuntimeException("rel-fail");
                    sent.add(b);
                }
                public void sendUiZero(long u) {}
                public LiveState probeLiveState() { return live.get(); }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            WriterPermit p = g.acquireStartPermit("s");
            StartToken t = g.beginStart(p, new ResourceSnap[]{screenTake}, null,
                new LiveState(true, false, false, false, false), "A", false);
            g.completeStart(t); g.releaseWriter(p);
            g.submitModeChange(new ResourceSnap[]{screenUntake}, null, "changeState");
            g.submitModeChange(new ResourceSnap[]{rvcBorrow}, null, "requestConstraintsChange");
            g.onDeviceActivated("A");
            check(sent.size() == 1 && sent.get(0).resources[0].transferType == 3, "R2 only BORROW emitted on activate");

            /* Failed ACTIVE release must NOT emit UNTAKE. */
            live.set(new LiveState(true, false, false, false, false));
            failNext.set(true);
            g.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
            check(sent.size() == 1, "R2 failed ACTIVE release did not emit UNTAKE");

            /* Successful ACTIVE release emits UNBORROW then UNTAKE once. */
            g.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
            check(sent.size() == 3
                && sent.get(1).resources[0].transferType == 4
                && sent.get(2).resources[0].transferType == 2,
                "R2 ACTIVE release emits UNBORROW then UNTAKE once");
            g.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
            check(sent.size() == 4 && sent.get(3).resources[0].transferType == 4,
                "R2 second UNBORROW does not duplicate UNTAKE");

            /* (b) newer TAKE supersedes deferred UNTAKE. */
            sent.clear();
            live.set(new LiveState(true, true, false, false, false));
            p = g.acquireStartPermit("s2");
            t = g.beginStart(p, new ResourceSnap[]{screenTake}, null,
                new LiveState(true, false, false, false, false), "A", false);
            g.completeStart(t); g.releaseWriter(p);
            g.submitModeChange(new ResourceSnap[]{screenUntake}, null, "changeState");
            g.submitModeChange(new ResourceSnap[]{rvcBorrow}, null, "requestConstraintsChange");
            g.onDeviceActivated("A");
            g.submitModeChange(new ResourceSnap[]{screenTake}, null, "take-back");
            live.set(new LiveState(true, false, false, false, false));
            g.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
            check(sent.size() == 3 && sent.get(2).resources[0].transferType == 4,
                "R2 newer TAKE superseded deferred UNTAKE");

            /* (c) stop clears deferred UNTAKE. */
            sent.clear();
            live.set(new LiveState(true, true, false, false, false));
            p = g.acquireStartPermit("s3");
            t = g.beginStart(p, new ResourceSnap[]{screenTake}, null,
                new LiveState(true, false, false, false, false), "A", false);
            g.completeStart(t); g.releaseWriter(p);
            g.submitModeChange(new ResourceSnap[]{screenUntake}, null, "changeState");
            g.submitModeChange(new ResourceSnap[]{rvcBorrow}, null, "requestConstraintsChange");
            g.onDeviceActivated("A");
            g.reset("stop");
            live.set(new LiveState(true, false, false, false, false));
            g.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "requestConstraintsChange");
            check(sent.size() == 2 && sent.get(1).resources[0].transferType == 4,
                "R2 stop cleared deferred UNTAKE");
        }

        /* R3: null start key pinned to first validated A, then switching to B stops A's UI (both orders). */
        {
            Harness h = new Harness();
            h.initController();
            TMDevice devA = makeDevice("AA:31", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            TMDevice devB = makeDevice("BB:31", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVE);
            h.activeDevice = TMDevice.INVALID; /* start with absent device -> null start key */
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3)});
            h.activeDevice = devA;
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            h.ctrl.requestUI(0);
            h.onRequestModeChange = () -> h.notifyActiveDevice(devB);
            h.activate(devA);
            h.onRequestModeChange = null;
            check(h.sentUi.isEmpty(), "R3 null start key pinned to A; A's UI blocked when B replaced A: " + h.logEvents);
            h.deinitController();
        }

        /* R4: failed queued release cancels paired auto UI, keeps explicit tap. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:32", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.startRvcSession(dev);
            h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(3, 1, 1)}, new IDSIResource[0], "siri");
            final AtomicInteger step = new AtomicInteger();
            h.onRequestModeChange = () -> {
                int s = step.incrementAndGet();
                if (s == 1) {
                    h.tmState.allowAccessTo(Resource.SCREEN);
                    h.ctrl.requestModeChange(new IDSIAppState[0],
                        new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
                    h.ctrl.requestUI(0); /* paired auto-restore */
                } else if (s == 2) {
                    throw new RuntimeException("queued-release-fail");
                }
            };
            h.activate(dev);
            h.onRequestModeChange = null;
            check(h.sentUi.isEmpty(), "R4 failed queued release cancelled dependent paired UI(0)");
            h.deinitController();
        }

        /* R5: explicit UI pending + paired auto-restore during FLUSHING preserves explicit intent over MAINUNIT. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:33", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.startRvcSession(dev);
            h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(3, 1, 1)}, new IDSIResource[0], "siri");
            h.ctrl.requestUI(0); /* explicit tap while STARTING */
            final AtomicBoolean fired = new AtomicBoolean(false);
            h.onRequestModeChange = () -> {
                if (fired.compareAndSet(false, true)) {
                    h.tmState.allowAccessTo(Resource.SCREEN);
                    h.ctrl.requestModeChange(new IDSIAppState[0],
                        new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
                    h.ctrl.requestUI(0); /* paired auto-restore while explicit already pending */
                    h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
                }
            };
            h.activate(dev);
            h.onRequestModeChange = null;
            check(h.sentUi.size() == 1 && h.sentUi.get(0).intValue() == 0,
                "R5 explicit tap preserved when paired auto-restore arrived in FLUSHING: " + h.logEvents);
            h.deinitController();

            /* R5b: RVC already released in STARTING + explicit tap, then 2nd paired release inside first send -> explicit preserved. */
            final Harness h2 = new Harness();
            h2.initController();
            final TMDevice dev2 = makeDevice("AA:33B", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h2.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h2.startRvcSession(dev2);
            h2.ctrl.requestUI(0);
            h2.tmState.allowAccessTo(Resource.SCREEN);
            h2.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            final AtomicBoolean fired2 = new AtomicBoolean(false);
            h2.onRequestModeChange = () -> {
                if (fired2.compareAndSet(false, true)) {
                    h2.ctrl.requestModeChange(new IDSIAppState[0],
                        new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
                    h2.ctrl.requestUI(0);
                    h2.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
                }
            };
            h2.activate(dev2);
            h2.onRequestModeChange = null;
            check(h2.sentUi.size() == 1 && h2.sentUi.get(0).intValue() == 0,
                "R5b explicit tap preserved on 2nd paired release during FLUSHING: " + h2.logEvents);
            h2.deinitController();
        }

        /* R6a: superseded start's pending mode does NOT leak in IDLE before start B begins. */
        {
            final List<String> ops = Collections.synchronizedList(new ArrayList<String>());
            final CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) { ops.add("mode:" + b.reason); }
                public void sendUiZero(long u) { ops.add("ui"); }
                public LiveState probeLiveState() { return new LiveState(true, false, false, false, false); }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            WriterPermit pA = g.acquireStartPermit("A");
            long genA = g.getGeneration();
            g.submitModeChange(new ResourceSnap[]{rvcUnborrow}, null, "behind-A");
            final AtomicReference<Throwable> err = new AtomicReference<Throwable>();
            Thread tB = new Thread(() -> {
                try {
                    WriterPermit pB = g.acquireStartPermit("B");
                    StartToken t = g.beginStart(pB, new ResourceSnap[]{rvcBorrow}, null,
                        new LiveState(true, true, false, false, false), "B", false);
                    check(t != null, "R6a start B succeeded");
                    ops.add("startB");
                    g.completeStart(t);
                    g.releaseWriter(pB);
                } catch (Throwable t) { err.set(t); }
            });
            tB.start();
            long deadline = System.currentTimeMillis() + 5000L;
            while (g.getGeneration() == genA) {
                check(System.currentTimeMillis() < deadline, "R6a gen change");
                Thread.yield();
            }
            check(g.beginStart(pA, new ResourceSnap[]{rvcBorrow}, null,
                new LiveState(true, true, false, false, false), "A", false) == null, "R6a startA null");
            g.releaseWriter(pA);
            joinChecked(tB, err, "R6a tB");
            check(ops.equals(Collections.singletonList("startB")),
                "R6a superseded pending mode must not leak in IDLE: " + ops);
        }

        /* R6b: nested executeBind(add) behind queued remove runs in strict FIFO (physical-remove then physical-add). */
        {
            final List<String> ops = Collections.synchronizedList(new ArrayList<String>());
            final AtomicReference<CarPlayStartModeGate> gRef = new AtomicReference<CarPlayStartModeGate>();
            final CountDownLatch inCb = new CountDownLatch(1);
            final CountDownLatch relCb = new CountDownLatch(1);
            CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) {
                    inCb.countDown();
                    await(relCb, "R6b relCb");
                    gRef.get().executeBind(true, "add", () -> ops.add("physical-add"));
                }
                public void sendUiZero(long u) {}
                public LiveState probeLiveState() { return new LiveState(true, false, false, false, false); }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            gRef.set(g);
            final AtomicReference<Throwable> e1 = new AtomicReference<Throwable>();
            final AtomicReference<Throwable> e2 = new AtomicReference<Throwable>();
            Thread t1 = new Thread(() -> {
                try { g.submitModeChange(new ResourceSnap[]{audioTake}, null, "cb"); }
                catch (Throwable t) { e1.set(t); }
            });
            t1.start();
            await(inCb, "R6b inCb");
            Thread t2 = new Thread(() -> {
                try { g.executeBind(false, "remove", () -> ops.add("physical-remove")); }
                catch (Throwable t) { e2.set(t); }
            });
            t2.start();
            long deadline = System.currentTimeMillis() + 5000L;
            while (g.getPendingBindingEpoch() == 0L) {
                check(System.currentTimeMillis() < deadline, "R6b pending epoch");
                Thread.yield();
            }
            relCb.countDown();
            joinChecked(t1, e1, "R6b t1");
            joinChecked(t2, e2, "R6b t2");
            check(ops.equals(Arrays.asList("physical-remove", "physical-add")),
                "R6b nested bind must preserve FIFO: " + ops);
            check(g.getInstalledBindingEpoch() == 2L && g.getPendingBindingEpoch() == 2L,
                "R6b installed=pending=2");
        }

        /* R7: real stock CarPlayResource 4-row owner matrix (US vs CN). */
        int[][] matrix = new int[][]{
            /* {screenOwner, mediaOwner, row, usScreen, usAudio, cnScreen, cnAudio, expectUnborrow, expectUi} */
            {1, 1, 5, 3, 1, 3, 3, 1, 0},
            {2, 1, 5, 4, 1, 4, 3, 0, 1},
            {1, 2, 1, 3, 2, 3, 4, 1, 0},
            {2, 2, 1, 4, 2, 4, 4, 0, 1}
        };
        for (int[] row : matrix) {
            Harness h = new Harness();
            h.initController();
            TMDevice dev = makeDevice("AA:40", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.tmState.setOwnerForResource(Resource.SCREEN, row[0] == 2 ? ResourceOwner.DEVICE : ResourceOwner.MAINUNIT);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, row[1] == 2 ? ResourceOwner.DEVICE : ResourceOwner.MAINUNIT);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                stockCarPlayRes(1, row[0], row[2]), stockCarPlayRes(3, row[1], row[2])
            });
            int expS = h.isCnVariant ? row[5] : row[3];
            int expA = h.isCnVariant ? row[6] : row[4];
            check(h.bufScreen.transferType == expS && h.bufAudio.transferType == expA,
                "R7 matrix initial row " + Arrays.toString(row) + " got " + h.bufScreen.transferType + "," + h.bufAudio.transferType);
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            if (row[0] == 2) h.ctrl.requestUI(0);
            h.activate(dev);
            if (row[7] == 1) {
                check(h.sentModes.size() == 1 && h.sentModes.get(0).res.length == 1
                    && h.sentModes.get(0).res[0].resourceID == 2 && h.sentModes.get(0).res[0].transferType == 4,
                    "R7 matrix expected screen UNBORROW for " + Arrays.toString(row));
            } else {
                check(h.sentModes.isEmpty(), "R7 matrix expected no mode for " + Arrays.toString(row));
            }
            check(h.sentUi.size() == row[8], "R7 matrix UI count for " + Arrays.toString(row));
            h.deinitController();
        }

        passed++;
    }

    private static void testRoundThreeInterleavings() throws Exception {
        /* 1. Renewed SCREEN restriction between plan build and first dispatch:
         *    (a) with BORROW queued -> UNBORROW(4) dropped, only BORROW(3) sent;
         *    (b) with state changed only (command outstanding) -> NOTHING sent (no 4 under restriction!). */
        for (final boolean alsoQueueBorrow : new boolean[]{true, false}) {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:50", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.MAINUNIT);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                stockCarPlayRes(1, 1, 5), stockCarPlayRes(3, 1, 5)
            });
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            h.ctrl.requestUI(0);
            /* Also include an unrelated app change to confirm unrelated entries are preserved. */
            h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(3, 1, 1)}, new IDSIResource[0], "siri");

            final AtomicInteger stateCalls = new AtomicInteger();
            h.onGetCurrentState = () -> {
                /* Call 1 is planToBuild (unrestricted); call 2 is planForFirst (right before DSI). */
                if (stateCalls.incrementAndGet() == 2) {
                    h.tmState.restrictAccessTo(Resource.SCREEN);
                    if (alsoQueueBorrow) {
                        h.ctrl.requestModeChange(new IDSIAppState[0],
                            new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3)}, "requestConstraintsChange");
                    }
                }
            };
            h.activate(dev);
            h.onGetCurrentState = null;

            List<Integer> st = screenTransfers(h.sentModes);
            if (alsoQueueBorrow) {
                check(st.equals(Collections.singletonList(Integer.valueOf(3))),
                    "R3-1a pre-DSI renewal with queued BORROW must drop 4, got " + st);
            } else {
                check(st.isEmpty(),
                    "R3-1b pre-DSI renewal (command outstanding) must send no 4, got " + st);
            }
            /* Unrelated app state (SPEECH=3) still survived! */
            boolean sawSpeech = false;
            for (SentMode sm : h.sentModes) {
                for (AppStateRequest a : sm.app) {
                    if (a.appStateID == 3 && a.state) sawSpeech = true;
                }
            }
            check(sawSpeech, "R3-1 unrelated app change preserved when UNBORROW dropped");
            check(h.sentUi.isEmpty(), "R3-1 dependent auto UI cancelled when UNBORROW dropped");
            h.deinitController();
        }

        /* 2a. Late paired requestUI(0) arriving AFTER a queued FLUSHING release already threw and drained to ACTIVE. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:51", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.startRvcSession(dev);
            h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(3, 1, 1)}, new IDSIResource[0], "siri");
            final CountDownLatch inSiri = new CountDownLatch(1);
            final CountDownLatch relSiri = new CountDownLatch(1);
            final AtomicInteger step = new AtomicInteger();
            h.onRequestModeChange = () -> {
                int s = step.incrementAndGet();
                if (s == 1) {
                    inSiri.countDown();
                    await(relSiri, "R3-2a relSiri");
                } else if (s == 2) {
                    throw new RuntimeException("queued-release-fail-late-ui");
                }
            };
            final AtomicReference<Throwable> actErr = new AtomicReference<Throwable>();
            Thread act = new Thread(() -> {
                try { h.activate(dev); } catch (Throwable t) { actErr.set(t); }
            });
            act.start();
            await(inSiri, "R3-2a inSiri");
            /* Caller submits release only (before calling requestUI(0)). */
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            /* Let writer drain to ACTIVE and throw on the queued release. */
            relSiri.countDown();
            joinChecked(act, actErr, "R3-2a act");
            h.onRequestModeChange = null;
            /* Same caller now invokes the paired requestUI(0) -> must be suppressed! */
            h.ctrl.requestUI(0);
            check(h.sentUi.isEmpty(), "R3-2a late paired UI after failed queued release suppressed: " + h.logEvents);
            /* Independent explicit tap right after -> MUST still succeed! */
            h.ctrl.requestUI(0);
            check(h.sentUi.size() == 1 && h.sentUi.get(0).intValue() == 0,
                "R3-2a independent explicit tap still works after failed paired release");
            h.deinitController();
        }

        /* 2b. Late paired requestUI(0) arriving AFTER a STARTING release threw during activation between the two calls. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:52", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.startRvcSession(dev);
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            /* Activation drains on another thread and throws on the coalesced release before caller calls requestUI(0). */
            h.onRequestModeChange = () -> { throw new RuntimeException("start-release-fail-late-ui"); };
            final AtomicReference<Throwable> actErr = new AtomicReference<Throwable>();
            Thread act = new Thread(() -> {
                try { h.activate(dev); } catch (Throwable t) { actErr.set(t); }
            });
            act.start();
            joinChecked(act, actErr, "R3-2b act");
            h.onRequestModeChange = null;
            h.ctrl.requestUI(0);
            check(h.sentUi.isEmpty(), "R3-2b late paired UI after failed STARTING release suppressed: " + h.logEvents);
            h.deinitController();
        }

        passed++;
    }

    /** Why a MEDIA press that reaches stock pauses the iPhone: losing audio focus while CarPlay is
     *  active makes stock TAKE main audio with constraint 2 (user initiated), so iOS may not
     *  resume by itself.  Real StateHandlerImpl -> CarPlayDSIManager -> controller chain. */
    private static void testFocusLossTakesMainAudio() throws Exception {
        final Harness h = new Harness();
        final StateHandlerImpl realSh = new StateHandlerImpl(h.ctx);
        realSh.init();
        h.overrideStateHandler = realSh;
        h.initController();
        /* activate() also wires device properties the harness has no source for; take only its
         * owner-change actions. */
        final CarPlayDSIManager mgr = createStockManager(h, realSh);
        Method hooks = null;
        for (Method m : CarPlayDSIManager.class.getDeclaredMethods()) {
            if (m.getName().equals("addRequestModeChanges")) hooks = m;
        }
        check(hooks != null, "stock addRequestModeChanges present");
        hooks.setAccessible(true);
        final Object actions = Class.forName("de.audi.atip.utils.generics.Generics")
            .getMethod("newHashMap").invoke(null);
        hooks.invoke(mgr, actions);
        StateHandlerImpl.class.getMethod("addStateChangeActions", hooks.getParameterTypes()[0])
            .invoke(realSh, actions);
        Field ml = mgr.getClass().getSuperclass().getDeclaredField("smartphoneManagerListener");
        ml.setAccessible(true);
        ml.set(mgr, noop(ml.getType()));
        realSh.addStateListener(mgr);            /* as stock init() does */
        final TMDevice dev = makeDevice("AA:7F", SmartphoneManager.SmartphoneType.CARPLAY, true,
            TMDevice.ConnectionState.ACTIVATING);
        h.activeDevice = dev;
        h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
            stockCarPlayRes(1, 2, 0), stockCarPlayRes(3, 2, 0)
        });
        realSh.setServiceStatus(true);
        setConn(dev, TMDevice.ConnectionState.ACTIVE);
        h.dioState = Harness.DIO_READY;
        h.fireDeviceActivated(dev);
        h.drainTm();
        realSh.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.DEVICE);

        /* A MEDIA press mapped to CarPlay only enters the CarPlay screen (what stock
         * commands.HMIActivated does): it must ask for the screen and leave main audio alone,
         * whether or not the phone's media audio has been handed over yet. */
        for (ResourceOwner audio : new ResourceOwner[]{ResourceOwner.MAINUNIT, ResourceOwner.DEVICE}) {
            realSh.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
            realSh.setOwnerForResource(Resource.AUDIO_MEDIA, audio);
            h.sentModes.clear();
            h.sentUi.clear();
            TMState enter = realSh.getCurrentState();
            enter.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            for (Object o : realSh.changeState(enter, IRequestor.MAINUNIT, -1L).getCommands()) {
                if (o.getClass().getSimpleName().equals("RequestModeChangeCarPlay")) ((Command)o).execute();
            }
            check(h.sentUi.equals(Collections.singletonList(Integer.valueOf(0)))
                    && audioTransfers(h.sentModes).isEmpty(),
                "entering CarPlay with audio " + audio + " sent " + h.sentModes + " ui " + h.sentUi);
        }
        realSh.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
        h.sentModes.clear();

        /* What stock commands.AudioFocusChanged(false) does. */
        TMState lost = realSh.getCurrentState();
        lost.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.MAINUNIT);
        List<String> names = new ArrayList<String>();
        for (Object o : realSh.changeState(lost, IRequestor.MAINUNIT, -1L).getCommands()) {
            names.add(o.getClass().getSimpleName());
            if (o.getClass().getSimpleName().equals("RequestModeChangeCarPlay")) ((Command)o).execute();
        }
        check(audioTransfers(h.sentModes).equals(Collections.singletonList(Integer.valueOf(1))),
            "focus loss must TAKE main audio, commands " + names + " sent " + h.sentModes);
        for (ResourceRequest r : h.sentModes.get(0).res) {
            if (r.resourceID == 1) check(r.takeConstraint == 2, "take constraint " + r.takeConstraint);
        }

        /* A held MEDIA key: Audi's Media has the screen and the audio.  A report the iPhone sent
         * before it heard of that still names itself as screen owner, and stock
         * commands.UpdateMode then switches back to CarPlay: silent music, no Media screen.
         * ConsoleKeyCarPlay.keepCarScreen() is there for this. */
        realSh.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
        realSh.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.MAINUNIT);
        TMState stale = realSh.getCurrentState();
        stale.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
        names.clear();
        for (Object o : realSh.changeState(stale, IRequestor.DEVICE, -1L).getCommands()) {
            names.add(o.getClass().getSimpleName());
        }
        check(names.contains("ScreenChange") && !names.contains("RequestAudioFocus"),
            "late report after a hold: " + names);
        h.deinitController();
    }

    private static void testRoundFiveStockChainAndFindings() throws Exception {
        /* 1. Codex H1a: double RVC cycle during second getCurrentState via real CarPlayDSIManager
         *    must emit screen [3, 4] AND preserve the newest valid paired UI(0). */
        {
            final Harness h = new Harness();
            h.initController();
            final CarPlayDSIManager mgr = createStockManager(h, h.sh);
            final TMDevice dev = makeDevice("AA:60", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.MAINUNIT);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                stockCarPlayRes(1, 1, 5), stockCarPlayRes(3, 1, 5)
            });
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.tmState.allowAccessTo(Resource.SCREEN);
            mgr.requestConstraintsChange(h.tmState, Resource.SCREEN, false);

            final AtomicInteger stateCalls = new AtomicInteger();
            h.onGetCurrentState = () -> {
                if (stateCalls.incrementAndGet() == 2) {
                    h.tmState.restrictAccessTo(Resource.SCREEN);
                    mgr.requestConstraintsChange(h.tmState, Resource.SCREEN, true);
                    h.tmState.allowAccessTo(Resource.SCREEN);
                    mgr.requestConstraintsChange(h.tmState, Resource.SCREEN, false);
                }
            };
            h.activate(dev);
            h.onGetCurrentState = null;

            List<Integer> st = screenTransfers(h.sentModes);
            check(st.equals(Arrays.asList(Integer.valueOf(3), Integer.valueOf(4))),
                "R5-H1a double RVC cycle screen transfers expected [3, 4], got " + st);
            check(h.sentUi.equals(Collections.singletonList(Integer.valueOf(0))),
                "R5-H1a newest paired UI(0) must survive old veto, got " + h.sentUi);
            h.deinitController();
        }

        /* 2. Codex H1b: unrelated app-only (siri) first-batch throw preserves independent
         *    explicit UI(0) enqueued during the throw. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:61", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
            h.ctrl.startService(new IDSIAppState[]{dsiApp(3, 0, 0)}, new IDSIResource[]{
                dsiRes(2, 1, 1, 2, 1, 1, 0)
            });
            h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(3, 1, 1)}, new IDSIResource[0], "siri");
            final AtomicBoolean threw = new AtomicBoolean();
            h.onRequestModeChange = () -> {
                if (threw.compareAndSet(false, true)) {
                    h.ctrl.requestUI(0);
                    throw new RuntimeException("siri-throw");
                }
            };
            h.activate(dev);
            h.onRequestModeChange = null;
            check(h.sentUi.equals(Collections.singletonList(Integer.valueOf(0))),
                "R5-H1b explicit UI(0) must survive unrelated app-only throw, got " + h.sentUi);
            h.deinitController();
        }

        /* 3. Codex H2: STARTING screen release suppressed by surviving MU call BORROW +
         *    activation finishes BEFORE paired requestUI(0) (split via proxy) -> no UI(0). */
        {
            final Harness h = new Harness();
            h.initController();
            final CarPlayDSIManager mgr = createStockManager(h, h.sh);
            final TMDevice dev = makeDevice("AA:62", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.startRvcSession(dev);
            h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(1, 1, 0)},
                new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3)}, "mainunit call active");
            h.tmState.allowAccessTo(Resource.SCREEN);

            final AtomicBoolean splitDone = new AtomicBoolean();
            final ICarplayDSIController realCtrl = h.ctrl;
            ICarplayDSIController proxyCtrl = (ICarplayDSIController)Proxy.newProxyInstance(
                ICarplayDSIController.class.getClassLoader(),
                new Class<?>[]{ICarplayDSIController.class},
                (p, m, a) -> {
                    Object res = m.invoke(realCtrl, a);
                    if ("requestModeChange".equals(m.getName()) && splitDone.compareAndSet(false, true)) {
                        final AtomicReference<Throwable> err = new AtomicReference<Throwable>();
                        Thread t = new Thread(() -> {
                            try { h.activate(dev); } catch (Throwable th) { err.set(th); }
                        });
                        t.start();
                        joinChecked(t, err, "R5-H2 activate");
                    }
                    return res;
                });
            Field cf = CarPlayDSIManager.class.getDeclaredField("carPlayDSIController");
            cf.setAccessible(true);
            cf.set(mgr, proxyCtrl);
            mgr.requestConstraintsChange(h.tmState, Resource.SCREEN, false);
            List<Integer> st = screenTransfers(h.sentModes);
            check(!st.contains(Integer.valueOf(4)), "R5-H2 must not emit UNBORROW while MU call holds: " + st);
            check(h.sentUi.isEmpty(), "R5-H2 late paired UI(0) must be suppressed while MU call holds: " + h.sentUi);
            h.deinitController();
        }

        /* 4. Codex H3: CN restricted row-5 start -> allow SCREEN -> DEVICE switch for both
         *    resources -> AUDIO UNTAKE (2) emitted on both US and CN (none stranded), plus
         *    genuine audio blocker control AND ACTIVE-carry variant. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:63", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.tmState.allowAccessTo(Resource.AUDIO_MEDIA);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.MAINUNIT);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                stockCarPlayRes(1, 1, 5), stockCarPlayRes(3, 1, 5)
            });
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.DEVICE);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{stockCarPlayRes(1, 2, 0), stockCarPlayRes(3, 2, 0)}, "user action");
            h.activate(dev);
            List<Integer> at = audioTransfers(h.sentModes);
            List<Integer> st = screenTransfers(h.sentModes);
            check(st.equals(Arrays.asList(Integer.valueOf(4), Integer.valueOf(2))),
                "R5-H3 screen expected [4, 2], got " + st);
            check(at.equals(Collections.singletonList(Integer.valueOf(2))),
                "R5-H3 audio expected [2] (cn=" + h.isCnVariant + "), got " + at);
            check(getGateListSize(getGate(h), "activeDeferredBases") == 0,
                "R5-H3 no remaining activeDeferredBases");
            h.deinitController();
        }
        /* 4b. Codex H3 genuine audio blocker control (audio pause at start): AUDIO UNTAKE stays parked. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:64", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.MAINUNIT);
            h.tmState.setStateForResource(Resource.AUDIO_MEDIA, ResourceState.PAUSED_BY_MUTE);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                dsiRes(2, 1, 3, 1, 0, 0, 3), dsiRes(1, 1, 3, 1, 0, 0, 3)
            });
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(1, 2, 1, 2, 1, 1, 0)}, "user action");
            h.activate(dev);
            check(audioTransfers(h.sentModes).isEmpty(),
                "R5-H3b genuine audio mute blocker must keep AUDIO UNTAKE parked: " + audioTransfers(h.sentModes));
            check(getGateListSize(getGate(h), "activeDeferredBases") == 1,
                "R5-H3b parked AUDIO UNTAKE carried into ACTIVE");
            h.deinitController();
        }
        /* 4c. Codex H3 ACTIVE-carry variant: CN AUDIO UNTAKE parked while SCREEN still restricted,
         *     then SCREEN allow arrives in ACTIVE -> emits AUDIO UNTAKE (2). */
        if (true) {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:65", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.tmState.allowAccessTo(Resource.AUDIO_MEDIA);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.MAINUNIT);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                stockCarPlayRes(1, 1, 5), stockCarPlayRes(3, 1, 5)
            });
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{stockCarPlayRes(3, 2, 0)}, "user action");
            h.activate(dev);
            if (h.isCnVariant) {
                check(audioTransfers(h.sentModes).isEmpty(),
                    "R5-H3c CN audio parked while screen restricted");
                check(getGateListSize(getGate(h), "activeDeferredBases") == 1,
                    "R5-H3c CN audio carried to ACTIVE");
                h.tmState.allowAccessTo(Resource.SCREEN);
                h.ctrl.requestModeChange(new IDSIAppState[0],
                    new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
                check(audioTransfers(h.sentModes).equals(Collections.singletonList(Integer.valueOf(2))),
                    "R5-H3c CN audio UNTAKE emitted after ACTIVE screen allow: " + audioTransfers(h.sentModes));
                check(getGateListSize(getGate(h), "activeDeferredBases") == 0,
                    "R5-H3c CN activeDeferredBases cleared");
            } else {
                check(audioTransfers(h.sentModes).equals(Collections.singletonList(Integer.valueOf(2))),
                    "R5-H3c US audio UNTAKE emitted at flush");
            }
            h.deinitController();
        }

        /* 5a. Codex M1 ACTIVE: audio play after mute sent BEFORE TMState transitions to NORMAL
         *     -> emits [3, 4, 2] and clears activeDeferredBases. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:66", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.tmState.allowAccessTo(Resource.AUDIO_MEDIA);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                dsiRes(2, 1, 1, 2, 1, 1, 0), dsiRes(1, 1, 1, 2, 1, 1, 0)
            });
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(1, 2, 1, 2, 1, 1, 0)}, "user action");
            h.tmState.setStateForResource(Resource.AUDIO_MEDIA, ResourceState.PAUSED_BY_MUTE);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(1, 1, 3, 1, 0, 0, 3)}, "audio paused by mute");
            h.activate(dev);
            check(audioTransfers(h.sentModes).equals(Collections.singletonList(Integer.valueOf(3))),
                "R5-M1a initial flush audio [3], got " + audioTransfers(h.sentModes));
            check(getGateListSize(getGate(h), "activeDeferredBases") == 1,
                "R5-M1a deferred audio UNTAKE parked in ACTIVE");
            /* Send audio play after mute BEFORE updating TMState to NORMAL (matches stock order). */
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(1, 1, 4, 1, 0, 1, 1)}, "audio play after mute");
            h.tmState.setStateForResource(Resource.AUDIO_MEDIA, ResourceState.NORMAL);
            h.drainTm();
            check(audioTransfers(h.sentModes).equals(Arrays.asList(
                Integer.valueOf(3), Integer.valueOf(4), Integer.valueOf(2))),
                "R5-M1a expected audio [3, 4, 2], got " + audioTransfers(h.sentModes));
            check(getGateListSize(getGate(h), "activeDeferredBases") == 0,
                "R5-M1a activeDeferredBases cleared");
            h.deinitController();
        }

        /* 5b. Codex M1 FLUSHING: audio play after mute queued during FLUSHING while TMState
         *     is still PAUSED_BY_MUTE -> follow-up UNTAKE emits [3, 4, 2]. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:67", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.tmState.allowAccessTo(Resource.AUDIO_MEDIA);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                dsiRes(2, 1, 1, 2, 1, 1, 0), dsiRes(1, 1, 1, 2, 1, 1, 0)
            });
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(1, 2, 1, 2, 1, 1, 0)}, "user action");
            h.tmState.setStateForResource(Resource.AUDIO_MEDIA, ResourceState.PAUSED_BY_MUTE);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(1, 1, 3, 1, 0, 0, 3)}, "audio paused by mute");
            final AtomicBoolean queuedResume = new AtomicBoolean();
            h.onRequestModeChange = () -> {
                if (queuedResume.compareAndSet(false, true)) {
                    /* Still PAUSED_BY_MUTE when stock submits audio play after mute! */
                    h.ctrl.requestModeChange(new IDSIAppState[0],
                        new IDSIResource[]{dsiRes(1, 1, 4, 1, 0, 1, 1)}, "audio play after mute");
                }
            };
            h.activate(dev);
            h.onRequestModeChange = null;
            check(audioTransfers(h.sentModes).equals(Arrays.asList(
                Integer.valueOf(3), Integer.valueOf(4), Integer.valueOf(2))),
                "R5-M1b FLUSHING resume expected [3, 4, 2], got " + audioTransfers(h.sentModes));
            check(getGateListSize(getGate(h), "activeDeferredBases") == 0,
                "R5-M1b activeDeferredBases cleared");
            h.deinitController();
        }

        /* 6. Claude L3: SCREEN UNTAKE parked solely due to live screenRestricted (no hold flag)
         *    must NOT fire on unrelated "mainunit call inactive"; only on constraint UNBORROW. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:68", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                dsiRes(2, 1, 1, 2, 1, 1, 0)
            });
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 2, 1, 2, 1, 1, 0)}, "user action");
            /* Flip live screenRestricted without submitting a BORROW -> parked purely by live state. */
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.activate(dev);
            check(screenTransfers(h.sentModes).isEmpty(), "R5-L3 parked by live restriction");
            check(getGateListSize(getGate(h), "activeDeferredBases") == 1, "R5-L3 1 carried base");
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "mainunit call inactive");
            check(screenTransfers(h.sentModes).equals(Collections.singletonList(Integer.valueOf(4))),
                "R5-L3 unrelated call release must NOT emit live-parked UNTAKE: " + screenTransfers(h.sentModes));
            check(getGateListSize(getGate(h), "activeDeferredBases") == 1, "R5-L3 still parked");
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            check(screenTransfers(h.sentModes).equals(Arrays.asList(
                Integer.valueOf(4), Integer.valueOf(4), Integer.valueOf(2))),
                "R5-L3 constraint release emits parked UNTAKE: " + screenTransfers(h.sentModes));
            check(getGateListSize(getGate(h), "activeDeferredBases") == 0, "R5-L3 cleared");
            h.deinitController();
        }

        /* 7a. Codex M2 / Claude L2: ACTIVE immediate release where DSI callback flips SCREEN
         *     from DEVICE to MAINUNIT so stock manager skips UI -> next same-thread explicit
         *     requestUI(0) still sends [UI:0] even while TMState is MAINUNIT. */
        {
            final Harness h = new Harness();
            h.initController();
            final CarPlayDSIManager mgr = createStockManager(h, h.sh);
            final TMDevice dev = makeDevice("AA:69", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.startRvcSession(dev);
            h.activate(dev);
            h.tmState.allowAccessTo(Resource.SCREEN);
            final AtomicBoolean flipped = new AtomicBoolean();
            h.onRequestModeChange = () -> {
                if (flipped.compareAndSet(false, true)) {
                    h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
                }
            };
            mgr.requestConstraintsChange(h.tmState, Resource.SCREEN, false);
            h.onRequestModeChange = null;
            check(h.sentUi.isEmpty(), "R5-M2a manager skipped UI after owner flip");
            /* Next same-thread explicit tap while TMState still says MAINUNIT must NOT be swallowed. */
            h.ctrl.requestUI(0);
            check(h.sentUi.equals(Collections.singletonList(Integer.valueOf(0))),
                "R5-M2a next explicit tap must send UI(0), got " + h.sentUi);
            h.deinitController();
        }

        /* 7b. Codex M2 cross-thread cancel: callNumber("123") on thread 2 between STARTING
         *     release and its paired requestUI(0) invalidates the paired UI(0). */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:6A", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.startRvcSession(dev);
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            final AtomicReference<Throwable> err = new AtomicReference<Throwable>();
            Thread t = new Thread(() -> {
                try { ((IEventListener)h.ctrl).callNumber("123"); } catch (Throwable th) { err.set(th); }
            });
            t.start();
            joinChecked(t, err, "R5-M2b callNumber");
            h.ctrl.requestUI(0);
            h.activate(dev);
            check(h.sentUi2.equals(Collections.singletonList("tel:123")),
                "R5-M2b dial sent UI2:tel:123, got " + h.sentUi2);
            check(h.sentUi.isEmpty(), "R5-M2b paired UI(0) cancelled by cross-thread dial: " + h.sentUi);
            h.deinitController();
        }

        /* 8. Codex M3 / Claude L5: ConsoleKeyCarPlay.resumeCarPlayScreen() during STARTING
         *    routes through gate (deferred before activation, fires after activation). */
        {
            final Harness h = new Harness();
            h.initController();
            try {
                Field kf = CarplayDSILifecycleController.class.getDeclaredField("keyEventController");
                kf.setAccessible(true);
                Object keyCtrl = kf.get(h.lc);
                Method install = keyCtrl.getClass().getDeclaredMethod("installTouchpadSink");
                install.setAccessible(true);
                install.invoke(keyCtrl);
                final TMDevice dev = makeDevice("AA:6B", SmartphoneManager.SmartphoneType.CARPLAY, true,
                    TMDevice.ConnectionState.ACTIVATING);
                h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
                h.startRvcSession(dev);
                h.tmState.allowAccessTo(Resource.SCREEN);
                h.ctrl.requestModeChange(new IDSIAppState[0],
                    new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
                h.ctrl.requestUI(0);
                boolean ok = ConsoleKeyCarPlay.resumeCarPlayScreen();
                check(ok, "R5-M3 resumeCarPlayScreen returned true");
                check(h.sentUi.isEmpty(), "R5-M3 UI(0) must NOT fire before activation: " + h.sentUi);
                h.activate(dev);
                check(h.sentUi.equals(Collections.singletonList(Integer.valueOf(0))),
                    "R5-M3 UI(0) fires once after activation: " + h.sentUi);
            } finally {
                ConsoleKeyCarPlay.setUiRequester(null);
                ConsoleKeyCarPlay.setUrlRequester(null);
                ConsoleKeyCarPlay.setScreenChecker(null);
                h.deinitController();
            }
        }

        /* 9. Codex L1: throwing SCREEN BORROW never grows failedReleaseSeqs;
         *    100 throwing SCREEN UNBORROW calls stay bounded at 64. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:6C", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.startRvcSession(dev);
            h.activate(dev);
            h.onRequestModeChange = () -> { throw new RuntimeException("boom"); };
            for (int i = 0; i < 100; i++) {
                h.ctrl.requestModeChange(new IDSIAppState[0],
                    new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3)}, "requestConstraintsChange");
            }
            check(getGateListSize(getGate(h), "failedReleaseSeqs") == 0,
                "R5-L1 throwing BORROW must not grow failedReleaseSeqs");
            for (int i = 0; i < 100; i++) {
                h.ctrl.requestModeChange(new IDSIAppState[0],
                    new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            }
            int sz = getGateListSize(getGate(h), "failedReleaseSeqs");
            check(sz == 64, "R5-L1 throwing UNBORROW bounded at 64, got " + sz);
            h.onRequestModeChange = null;
            h.deinitController();
        }

        /* 10. Codex L2: unrelated AUDIO BORROW during SCREEN live probe does NOT trigger
         *     an extra re-probe loop (first send happens right after probe 2, not after burst). */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:6D", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.startRvcSession(dev);
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            final AtomicInteger probes = new AtomicInteger();
            final AtomicInteger firstSendAtProbe = new AtomicInteger(-1);
            h.onGetCurrentState = () -> {
                int n = probes.incrementAndGet();
                if (n >= 2 && n <= 16) {
                    h.ctrl.requestModeChange(new IDSIAppState[0],
                        new IDSIResource[]{dsiRes(1, 1, 3, 1, 0, 0, 3)}, "audio paused");
                }
            };
            h.onRequestModeChange = () -> {
                firstSendAtProbe.compareAndSet(-1, probes.get());
            };
            h.activate(dev);
            h.onGetCurrentState = null;
            h.onRequestModeChange = null;
            check(firstSendAtProbe.get() == 2,
                "R5-L2 AUDIO BORROW must not starve SCREEN probe; first send at probe " + firstSendAtProbe.get());
            check(screenTransfers(h.sentModes).equals(Collections.singletonList(Integer.valueOf(4))),
                "R5-L2 SCREEN UNBORROW still emitted");
            h.deinitController();
        }

        /* 11. Claude M1: rejected onDeviceActivated (serviceStarted=false) followed by
         *     handleActiveDeviceState(ACTIVE) + TM dispatcher drain heals STARTING and flushes. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:6E", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.startRvcSession(dev);
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            /* Fire deviceActivated while serviceStarted is still FALSE -> rejected! */
            setConn(dev, TMDevice.ConnectionState.ACTIVE);
            h.dioState = Harness.DIO_READY;
            h.fireDeviceActivated(dev);
            h.drainTm();
            check(getGate(h).getState() == CarPlayStartModeGate.STATE_STARTING,
                "R5-CM1 stays STARTING after rejected activation");
            check(getGate(h).hadRejectedActivation(),
                "R5-CM1 rejectedActivation flag set");
            check(h.sentModes.isEmpty(), "R5-CM1 nothing sent yet");
            /* Now serviceStarted becomes true and active-device listener fires ACTIVE. */
            h.serviceStartedProp.accept(Boolean.TRUE);
            h.notifyActiveDevice(dev);
            h.drainTm();
            check(getGate(h).getState() == CarPlayStartModeGate.STATE_ACTIVE,
                "R5-CM1 healed to ACTIVE");
            check(!getGate(h).hadRejectedActivation(), "R5-CM1 rejectedActivation cleared");
            check(screenTransfers(h.sentModes).equals(Collections.singletonList(Integer.valueOf(4))),
                "R5-CM1 deferred UNBORROW flushed after heal: " + screenTransfers(h.sentModes));
            h.deinitController();
        }

        /* 12. Claude M2: real stock StateHandlerImpl -> RequestConstraintsChange ->
         *     CarPlayDSIManager -> patched controller chain for RVC-off while STARTING
         *     (serviceStarted=false) and RVC-off while ACTIVE with owner DEVICE. */
        {
            final Harness h = new Harness();
            final StateHandlerImpl realSh = new StateHandlerImpl(h.ctx);
            realSh.init();
            h.overrideStateHandler = realSh;
            h.initController();
            createStockManager(h, realSh);
            final TMDevice dev = makeDevice("AA:6F", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            TMState restrict = realSh.getCurrentState();
            restrict.restrictAccessTo(Resource.SCREEN);
            CommandList cl0 = realSh.changeState(restrict, null);
            for (Object o : cl0.getCommands()) {
                Command c = (Command)o;
                if (c.getClass().getSimpleName().equals("RequestConstraintsChange")) {
                    /* Start session first, then test release. */
                }
            }
            /* Note changeStateHighPriorityResources already updated realSh.currentState to restricted. */
            check(realSh.getCurrentState().isAccessRestricted(Resource.SCREEN),
                "R5-CM2 realSh screen restricted");
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                stockCarPlayRes(1, 1, 5), stockCarPlayRes(3, 1, 5)
            });
            h.sentModes.clear();
            h.sentUi.clear();
            /* RVC-off while STARTING (serviceStarted == false): StateHandlerImpl still emits RequestConstraintsChange. */
            TMState allow = realSh.getCurrentState();
            allow.allowAccessTo(Resource.SCREEN);
            CommandList cl1 = realSh.changeState(allow, null);
            int ran = 0;
            for (Object o : cl1.getCommands()) {
                if (o.getClass().getSimpleName().equals("RequestConstraintsChange")) {
                    ((Command)o).execute();
                    ran++;
                }
            }
            check(ran == 1, "R5-CM2 StateHandlerImpl emitted RequestConstraintsChange while serviceStarted=false");
            check(h.sentModes.isEmpty(), "R5-CM2 deferred while STARTING");
            /* Activate via realSh serviceStarted property + ACTIVE + deviceActivated. */
            realSh.setServiceStatus(true);
            setConn(dev, TMDevice.ConnectionState.ACTIVE);
            h.dioState = Harness.DIO_READY;
            h.fireDeviceActivated(dev);
            h.drainTm();
            check(screenTransfers(h.sentModes).equals(Collections.singletonList(Integer.valueOf(4))),
                "R5-CM2 flushed [4] after activation: " + screenTransfers(h.sentModes));
            /* Now ACTIVE with SCREEN owner DEVICE: RVC on then off via StateHandlerImpl emits [3, 4] + UI(0). */
            h.sentModes.clear();
            h.sentUi.clear();
            realSh.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            TMState rOn = realSh.getCurrentState();
            rOn.restrictAccessTo(Resource.SCREEN);
            for (Object o : realSh.changeState(rOn, null).getCommands()) {
                if (o.getClass().getSimpleName().equals("RequestConstraintsChange")) ((Command)o).execute();
            }
            TMState rOff = realSh.getCurrentState();
            rOff.allowAccessTo(Resource.SCREEN);
            for (Object o : realSh.changeState(rOff, null).getCommands()) {
                if (o.getClass().getSimpleName().equals("RequestConstraintsChange")) ((Command)o).execute();
            }
            check(screenTransfers(h.sentModes).equals(Arrays.asList(Integer.valueOf(3), Integer.valueOf(4))),
                "R5-CM2 ACTIVE RVC cycle screen [3, 4], got " + screenTransfers(h.sentModes));
            check(h.sentUi.equals(Collections.singletonList(Integer.valueOf(0))),
                "R5-CM2 ACTIVE RVC off with owner DEVICE emits UI(0), got " + h.sentUi);
            h.deinitController();
        }

        /* 13. Claude L1: throwing executeBind still commits installedBindingEpoch == pendingBindingEpoch
         *     so subsequent startService succeeds. */
        {
            CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) {}
                public void sendUiZero(long u) {}
                public LiveState probeLiveState() { return new LiveState(true, false, false, false, false); }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            boolean caught = false;
            try {
                g.executeBind(false, "unbind-throws", () -> { throw new RuntimeException("unbind-err"); });
            } catch (RuntimeException e) {
                caught = "unbind-err".equals(e.getMessage());
            }
            check(caught, "R5-CL1 executeBind rethrew exception");
            check(g.getInstalledBindingEpoch() == g.getPendingBindingEpoch()
                && g.getInstalledBindingEpoch() == 1L,
                "R5-CL1 installed == pending == 1 after throw");
            WriterPermit p = g.acquireStartPermit("after-throw");
            StartToken tok = g.beginStart(p, new ResourceSnap[]{new ResourceSnap(2, 1, 2, 1, 1, 0, 1, 0)},
                null, new LiveState(true, false, false, false, false), "DEV", false);
            check(tok != null, "R5-CL1 subsequent beginStart succeeded after throwing bind");
            g.completeStart(tok);
            g.releaseWriter(p);
        }

        passed++;
    }

    private static void wrapMgrControllerAfterModeChange(CarPlayDSIManager mgr, final ICarplayDSIController realCtrl,
                                                         final Runnable afterModeChange) throws Exception {
        final AtomicBoolean fired = new AtomicBoolean();
        ICarplayDSIController proxyCtrl = (ICarplayDSIController)Proxy.newProxyInstance(
            ICarplayDSIController.class.getClassLoader(),
            new Class<?>[]{ICarplayDSIController.class},
            (p, m, a) -> {
                Object res = m.invoke(realCtrl, a);
                if ("requestModeChange".equals(m.getName()) && fired.compareAndSet(false, true)) {
                    afterModeChange.run();
                }
                return res;
            });
        Field cf = CarPlayDSIManager.class.getDeclaredField("carPlayDSIController");
        cf.setAccessible(true);
        cf.set(mgr, proxyCtrl);
    }

    private static void testRoundSixFindings() throws Exception {
        /* 1. Codex rev6 H1a/b/c: ACTIVE inline release succeeded, then a 2nd thread intervenes
         *    AFTER requestModeChange returns and BEFORE CarPlayDSIManager calls requestUI(0):
         *    (a) renew restriction, (b) dial tel:123, (c) stop (serviceStarted=false).
         *    In all three cases the stale paired UI(0) must be suppressed. */
        for (final String mode : new String[]{"renew", "dial", "stop"}) {
            final Harness h = new Harness();
            h.initController();
            final CarPlayDSIManager mgr = createStockManager(h, h.sh);
            final TMDevice dev = makeDevice("AA:70", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.startRvcSession(dev);
            h.activate(dev);
            h.sentModes.clear();
            h.sentUi.clear();
            h.sentUi2.clear();
            h.tmState.allowAccessTo(Resource.SCREEN);
            wrapMgrControllerAfterModeChange(mgr, h.ctrl, () -> {
                final AtomicReference<Throwable> err = new AtomicReference<Throwable>();
                Thread t = new Thread(() -> {
                    try {
                        if ("renew".equals(mode)) {
                            h.tmState.restrictAccessTo(Resource.SCREEN);
                            h.ctrl.requestModeChange(new IDSIAppState[0],
                                new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3)}, "requestConstraintsChange");
                        } else if ("dial".equals(mode)) {
                            ((IEventListener)h.ctrl).callNumber("123");
                        } else {
                            h.serviceStartedProp.accept(Boolean.FALSE);
                        }
                    } catch (Throwable th) { err.set(th); }
                });
                t.start();
                try { joinChecked(t, err, "R6-H1-" + mode); }
                catch (RuntimeException e) { throw e; }
                catch (Exception e) { throw new RuntimeException(e); }
            });
            mgr.requestConstraintsChange(h.tmState, Resource.SCREEN, false);
            check(h.sentUi.isEmpty(), "R6-H1-" + mode + " stale paired UI(0) suppressed, got " + h.sentUi);
            if ("renew".equals(mode)) {
                check(screenTransfers(h.sentModes).equals(Arrays.asList(Integer.valueOf(4), Integer.valueOf(3))),
                    "R6-H1-renew screen [4, 3], got " + screenTransfers(h.sentModes));
            } else if ("dial".equals(mode)) {
                check(h.sentUi2.equals(Collections.singletonList("tel:123")), "R6-H1-dial sent tel:123");
            }
            h.deinitController();
        }

        /* 2. Codex rev6 H1d: STARTING release where owner flips to MAINUNIT in the gap AFTER
         *    requestModeChange returns so manager skips UI(0). After activation, a subsequent
         *    same-thread explicit requestUI(0) (while TMState is still MAINUNIT) must NOT be swallowed. */
        {
            final Harness h = new Harness();
            h.initController();
            final CarPlayDSIManager mgr = createStockManager(h, h.sh);
            final TMDevice dev = makeDevice("AA:71", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.startRvcSession(dev);
            h.tmState.allowAccessTo(Resource.SCREEN);
            wrapMgrControllerAfterModeChange(mgr, h.ctrl, () -> {
                h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
            });
            mgr.requestConstraintsChange(h.tmState, Resource.SCREEN, false);
            h.activate(dev);
            check(h.sentUi.isEmpty(), "R6-H1d manager skipped paired UI");
            h.ctrl.requestUI(0);
            check(h.sentUi.equals(Collections.singletonList(Integer.valueOf(0))),
                "R6-H1d later explicit tap must NOT be swallowed by skipped manager token, got " + h.sentUi);
            h.deinitController();
        }

        /* 3. Codex rev6 H2: CN restricted row-5 start with SCREEN=DEVICE (wire 4) and
         *    AUDIO=MAINUNIT (wire 3 on CN, 1 on US) -> allow SCREEN -> DEVICE audio UNTAKE
         *    -> AUDIO UNTAKE (2) emitted on both US and CN, nothing parked. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:72", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.tmState.allowAccessTo(Resource.AUDIO_MEDIA);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.MAINUNIT);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                stockCarPlayRes(1, 2, 5), stockCarPlayRes(3, 1, 5)
            });
            check(h.bufScreen.transferType == 4, "R6-H2 initial screen wire 4");
            check(h.bufAudio.transferType == (h.isCnVariant ? 3 : 1), "R6-H2 initial audio wire");
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            h.ctrl.requestUI(0);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.DEVICE);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{stockCarPlayRes(3, 2, 0)}, "user action");
            h.activate(dev);
            check(audioTransfers(h.sentModes).equals(Collections.singletonList(Integer.valueOf(2))),
                "R6-H2 audio UNTAKE [2] (cn=" + h.isCnVariant + "), got " + audioTransfers(h.sentModes));
            check(getGateListSize(getGate(h), "activeDeferredBases") == 0,
                "R6-H2 no stranded audio base");
            h.deinitController();
        }

        /* 4a. Codex rev6 M1a: CN H3 + mute BORROW after user command -> activate -> resume
         *     before NORMAL -> emits audio [3, 4, 2] on both US and CN, nothing parked. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:73", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.tmState.allowAccessTo(Resource.AUDIO_MEDIA);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.MAINUNIT);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                stockCarPlayRes(1, 1, 5), stockCarPlayRes(3, 1, 5)
            });
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.DEVICE);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{stockCarPlayRes(3, 2, 0)}, "user action");
            h.tmState.setStateForResource(Resource.AUDIO_MEDIA, ResourceState.PAUSED_BY_MUTE);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(1, 1, 3, 1, 0, 0, 3)}, "audio paused by mute");
            h.activate(dev);
            /* Resume before NORMAL update. */
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(1, 1, 4, 1, 0, 1, 1)}, "audio play after mute");
            h.tmState.setStateForResource(Resource.AUDIO_MEDIA, ResourceState.NORMAL);
            h.drainTm();
            List<Integer> at = audioTransfers(h.sentModes);
            if (h.isCnVariant) {
                /* Initial CN audio was already BORROW(3), so flush may omit duplicate 3 or emit [3] depending on wire. */
                check(!at.isEmpty() && at.get(at.size() - 1).intValue() == 2 && at.contains(Integer.valueOf(4)),
                    "R6-M1a CN audio must release & emit UNTAKE(2), got " + at);
            } else {
                check(at.equals(Arrays.asList(Integer.valueOf(3), Integer.valueOf(4), Integer.valueOf(2))),
                    "R6-M1a US audio [3, 4, 2], got " + at);
            }
            check(getGateListSize(getGate(h), "activeDeferredBases") == 0,
                "R6-M1a nothing parked after resume");
            h.deinitController();
        }

        /* 4b. Codex rev6 M1b: CN H3 where SCREEN restriction renews at the 2nd live read
         *     (between plan build and first dispatch) -> CN must NOT emit audio [2] while restricted! */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:74", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.tmState.allowAccessTo(Resource.AUDIO_MEDIA);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.MAINUNIT);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                stockCarPlayRes(1, 1, 5), stockCarPlayRes(3, 1, 5)
            });
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.DEVICE);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{stockCarPlayRes(3, 2, 0)}, "user action");
            final AtomicInteger reads = new AtomicInteger();
            h.onGetCurrentState = () -> {
                if (reads.incrementAndGet() == 2) {
                    h.tmState.restrictAccessTo(Resource.SCREEN);
                    h.ctrl.requestModeChange(new IDSIAppState[0],
                        new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3)}, "requestConstraintsChange");
                }
            };
            h.activate(dev);
            h.onGetCurrentState = null;
            check(screenTransfers(h.sentModes).equals(Collections.singletonList(Integer.valueOf(3))),
                "R6-M1b screen [3], got " + screenTransfers(h.sentModes));
            if (h.isCnVariant) {
                check(audioTransfers(h.sentModes).isEmpty(),
                    "R6-M1b CN must hold audio UNTAKE under renewed screen restriction, got " + audioTransfers(h.sentModes));
                check(getGateListSize(getGate(h), "activeDeferredBases") == 1,
                    "R6-M1b CN audio re-parked");
            }
            h.deinitController();
        }

        /* 5. Codex rev6 M2: STARTING audio TAKE -> DEVICE UNTAKE -> mute -> resume ->
         *    activate BEFORE TMState NORMAL update -> emits audio UNTAKE (2) and clears base. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:75", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.tmState.allowAccessTo(Resource.AUDIO_MEDIA);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                dsiRes(2, 1, 1, 2, 1, 1, 0), dsiRes(1, 1, 1, 2, 1, 1, 0)
            });
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.DEVICE);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(1, 2, 1, 2, 1, 1, 0)}, "user action");
            h.tmState.setStateForResource(Resource.AUDIO_MEDIA, ResourceState.PAUSED_BY_MUTE);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(1, 1, 3, 1, 0, 0, 3)}, "audio paused by mute");
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(1, 1, 4, 1, 0, 1, 1)}, "audio play after mute");
            /* Activate while TMState is still PAUSED_BY_MUTE! */
            h.activate(dev);
            h.tmState.setStateForResource(Resource.AUDIO_MEDIA, ResourceState.NORMAL);
            check(audioTransfers(h.sentModes).equals(Collections.singletonList(Integer.valueOf(2))),
                "R6-M2 STARTING resume before NORMAL expected audio [2], got " + audioTransfers(h.sentModes));
            check(getGateListSize(getGate(h), "activeDeferredBases") == 0,
                "R6-M2 activeDeferredBases cleared");
            h.deinitController();
        }

        /* 6. Codex rev6 M3: FLUSHING must match recorded live-only park source before detaching
         *    deferred UNTAKE (unrelated "mainunit call inactive" must NOT detach it). */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:76", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                dsiRes(2, 1, 1, 2, 1, 1, 0)
            });
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 2, 1, 2, 1, 1, 0)}, "user action");
            h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(3, 1, 1)}, new IDSIResource[0], "siri");
            h.tmState.restrictAccessTo(Resource.SCREEN);
            final AtomicBoolean injected = new AtomicBoolean();
            h.onRequestModeChange = () -> {
                if (injected.compareAndSet(false, true)) {
                    /* Keep FLUSHING open during siri send; clear live restriction & send unrelated call release. */
                    h.tmState.allowAccessTo(Resource.SCREEN);
                    h.ctrl.requestModeChange(new IDSIAppState[0],
                        new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "mainunit call inactive");
                }
            };
            h.activate(dev);
            h.onRequestModeChange = null;
            check(screenTransfers(h.sentModes).equals(Collections.singletonList(Integer.valueOf(4))),
                "R6-M3 FLUSHING unrelated call release must NOT emit live-parked UNTAKE: " + screenTransfers(h.sentModes));
            check(getGateListSize(getGate(h), "activeDeferredBases") == 1,
                "R6-M3 parked UNTAKE retained");
            h.deinitController();
        }

        /* 7. Codex rev6 M4: Console resume during STARTING captures pending tel URL sequence so
         *    when DEVICE ownership consumes tel:123 before activation, no redundant UI(0) fires. */
        {
            final Harness h = new Harness();
            h.initController();
            try {
                Field kf = CarplayDSILifecycleController.class.getDeclaredField("keyEventController");
                kf.setAccessible(true);
                Object keyCtrl = kf.get(h.lc);
                Method install = keyCtrl.getClass().getDeclaredMethod("installTouchpadSink");
                install.setAccessible(true);
                install.invoke(keyCtrl);
                final TMDevice dev = makeDevice("AA:77", SmartphoneManager.SmartphoneType.CARPLAY, true,
                    TMDevice.ConnectionState.ACTIVATING);
                h.startRvcSession(dev);
                h.setPendingTelUrl("tel:123", System.currentTimeMillis());
                check(ConsoleKeyCarPlay.resumeCarPlayScreen(), "R6-M4 resume returned true");
                /* Simulate DEVICE screen hand-over consuming tel:123 before activation. */
                h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{new org.dsi.ifc.carplay.Resource(2, 2)},
                    new AppState[0], 1);
                h.activate(dev);
                check(h.sentUi2.equals(Collections.singletonList("tel:123")),
                    "R6-M4 tel:123 sent on hand-over, got " + h.sentUi2);
                check(h.sentUi.isEmpty(),
                    "R6-M4 consumed tel URL must suppress deferred console UI(0), got " + h.sentUi);
            } finally {
                ConsoleKeyCarPlay.setUiRequester(null);
                ConsoleKeyCarPlay.setUrlRequester(null);
                ConsoleKeyCarPlay.setScreenChecker(null);
                h.deinitController();
            }
        }

        /* 8. Codex rev6 L1: bounded release history fails CLOSED on eviction (delayed oldest UI
         *    suppressed after 64+ further releases in STARTING when coalesced send throws). */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:78", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.startRvcSession(dev);
            h.tmState.allowAccessTo(Resource.SCREEN);
            /* First paired release (holds ThreadLocal token on main thread). */
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            /* 70 more releases on a second thread to evict the first seq past cap 64. */
            final AtomicReference<Throwable> err = new AtomicReference<Throwable>();
            Thread t = new Thread(() -> {
                try {
                    for (int i = 0; i < 70; i++) {
                        h.ctrl.requestModeChange(new IDSIAppState[0],
                            new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
                    }
                    h.onRequestModeChange = () -> { throw new RuntimeException("coalesced-fail"); };
                    h.activate(dev);
                } catch (Throwable th) { err.set(th); }
            });
            t.start();
            joinChecked(t, err, "R6-L1 flood+activate");
            h.onRequestModeChange = null;
            /* Oldest delayed paired UI must fail CLOSED (suppressed). */
            h.ctrl.requestUI(0);
            check(h.sentUi.isEmpty(), "R6-L1 evicted oldest paired UI must fail closed, got " + h.sentUi);
            h.deinitController();
        }

        /* 9. Codex rev6 L2: mode queued during a throwing executeBind(unbind) is dropped and
         *    must NOT hit the old target, while subsequent start/send still succeeds. */
        {
            final List<String> ops = Collections.synchronizedList(new ArrayList<String>());
            final AtomicReference<CarPlayStartModeGate> gRef = new AtomicReference<CarPlayStartModeGate>();
            CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) { ops.add("SEND:" + b.reason); }
                public void sendUiZero(long u) {}
                public LiveState probeLiveState() { return new LiveState(true, false, false, false, false); }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            gRef.set(g);
            boolean threw = false;
            try {
                g.executeBind(false, "unbind-throws", () -> {
                    gRef.get().submitModeChange(new ResourceSnap[]{new ResourceSnap(1, 1, 2, 1, 1, 0, 1, 0)},
                        null, "during-throw");
                    throw new RuntimeException("detach-fail");
                });
            } catch (RuntimeException e) {
                threw = "detach-fail".equals(e.getMessage());
            }
            check(threw, "R6-L2 rethrew");
            check(ops.isEmpty(), "R6-L2 mode queued during throwing bind must be dropped: " + ops);
            check(g.getInstalledBindingEpoch() == g.getPendingBindingEpoch() && g.getInstalledBindingEpoch() == 1L,
                "R6-L2 epochs still converged");
            g.submitModeChange(new ResourceSnap[]{new ResourceSnap(1, 1, 2, 1, 1, 0, 1, 0)}, null, "after-throw");
            check(ops.equals(Collections.singletonList("SEND:after-throw")),
                "R6-L2 subsequent send works: " + ops);
        }

        /* 10. Claude rev6 L-a: serviceStarted flipping TRUE (without a second active-device event)
         *     retries a previously rejected activation. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:79", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.startRvcSession(dev);
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            setConn(dev, TMDevice.ConnectionState.ACTIVE);
            h.dioState = Harness.DIO_READY;
            h.fireDeviceActivated(dev);
            h.drainTm();
            check(getGate(h).getState() == CarPlayStartModeGate.STATE_STARTING && getGate(h).hadRejectedActivation(),
                "R6-CLa rejected while serviceStarted=false");
            /* Only serviceStarted flips TRUE — NO notifyActiveDevice call! */
            h.serviceStartedProp.accept(Boolean.TRUE);
            h.drainTm();
            check(getGate(h).getState() == CarPlayStartModeGate.STATE_ACTIVE,
                "R6-CLa healed via serviceStarted=TRUE");
            check(screenTransfers(h.sentModes).equals(Collections.singletonList(Integer.valueOf(4))),
                "R6-CLa flushed [4]");
            h.deinitController();
        }

        passed++;
    }

    private static void testRoundSevenFindings() throws Exception {
        /* 1. Codex rev7 M1: CN unmatched audio release (pre-existing MU call ending in
         *    STARTING, FLUSHING, or ACTIVE, or AUDIO_MEDIA constraint release in ACTIVE)
         *    must NOT clear cnScreenInducedAudioBorrow while SCREEN restriction is renewed. */
        for (final String phase : new String[]{"STARTING", "FLUSHING", "ACTIVE", "ACTIVE_AUDIO_CONSTRAINT"}) {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:80", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.tmState.allowAccessTo(Resource.AUDIO_MEDIA);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.MAINUNIT);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                stockCarPlayRes(1, 1, 5), stockCarPlayRes(3, 1, 5)
            });
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.DEVICE);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{stockCarPlayRes(1, 2, 0), stockCarPlayRes(3, 2, 0)}, "user action");
            /* Renew SCREEN restriction before unmatched audio release. */
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3)}, "requestConstraintsChange");
            final String relReason = "ACTIVE_AUDIO_CONSTRAINT".equals(phase)
                ? "requestConstraintsChange" : "mainunit call inactive";
            if ("STARTING".equals(phase)) {
                h.ctrl.requestModeChange(new IDSIAppState[0],
                    new IDSIResource[]{dsiRes(1, 1, 4, 1, 0, 1, 1)}, relReason);
                h.activate(dev);
            } else if ("FLUSHING".equals(phase)) {
                final AtomicInteger reads = new AtomicInteger();
                h.onGetCurrentState = () -> {
                    if (reads.incrementAndGet() == 1) {
                        h.ctrl.requestModeChange(new IDSIAppState[0],
                            new IDSIResource[]{dsiRes(1, 1, 4, 1, 0, 1, 1)}, relReason);
                    }
                };
                h.activate(dev);
                h.onGetCurrentState = null;
            } else {
                h.activate(dev);
                h.ctrl.requestModeChange(new IDSIAppState[0],
                    new IDSIResource[]{dsiRes(1, 1, 4, 1, 0, 1, 1)}, relReason);
            }
            if (h.isCnVariant) {
                check(!audioTransfers(h.sentModes).contains(Integer.valueOf(2)),
                    "R7-M1-" + phase + " CN must NOT emit audio UNTAKE(2) while SCREEN restricted: "
                        + audioTransfers(h.sentModes));
                /* Once SCREEN is allowed, CN parked audio UNTAKE(2) MUST be emitted! */
                h.tmState.allowAccessTo(Resource.SCREEN);
                h.ctrl.requestModeChange(new IDSIAppState[0],
                    new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
                check(audioTransfers(h.sentModes).contains(Integer.valueOf(2)),
                    "R7-M1-" + phase + " CN audio UNTAKE(2) emitted once SCREEN allowed: "
                        + audioTransfers(h.sentModes));
            }
            h.deinitController();
        }

        /* 2. Codex rev7 M2: ACTIVE automatic restore queued behind a busy writer must NOT
         *    erase an already-queued explicit tap (neither when release throws nor when
         *    owner flips to MAINUNIT), and must emit exactly one UI(0) on success. */
        for (final String outcome : new String[]{"throw", "flipOwner", "ok"}) {
            final Harness h = new Harness();
            h.initController();
            final CarPlayDSIManager mgr = createStockManager(h, h.sh);
            final TMDevice dev = makeDevice("AA:81", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
            h.startRvcSession(dev);
            h.activate(dev);
            h.sentModes.clear();
            h.sentUi.clear();
            final AtomicInteger step = new AtomicInteger();
            h.onRequestModeChange = () -> {
                int s = step.incrementAndGet();
                if (s == 1) {
                    /* Writer is busy in ACTIVE app-only send. Queue explicit tap, then SCREEN allow + paired auto UI. */
                    h.ctrl.requestUI(0);
                    h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
                    h.tmState.allowAccessTo(Resource.SCREEN);
                    mgr.requestConstraintsChange(h.tmState, Resource.SCREEN, false);
                    if ("flipOwner".equals(outcome)) {
                        h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
                    }
                } else if (s == 2 && "throw".equals(outcome)) {
                    throw new RuntimeException("queued-release-fail");
                }
            };
            h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(3, 1, 1)}, new IDSIResource[0], "busy");
            h.onRequestModeChange = null;
            check(h.sentUi.equals(Collections.singletonList(Integer.valueOf(0))),
                "R7-M2-" + outcome + " must preserve explicit tap and emit exactly 1 UI(0), got " + h.sentUi);
            h.deinitController();
        }

        /* 3. Codex rev7 L1: older failing unbind (epoch 1) must NOT cancel a newer queued
         *    rebind (epoch 2) and its start reservation (epoch 2); epochs reach 2/2 and START runs. */
        {
            final List<String> ops = Collections.synchronizedList(new ArrayList<String>());
            final CountDownLatch inRemove = new CountDownLatch(1);
            final CountDownLatch relRemove = new CountDownLatch(1);
            final CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) { ops.add("MODE:" + b.reason); }
                public void sendUiZero(long u) { ops.add("UI:0"); }
                public LiveState probeLiveState() { return new LiveState(true, false, false, false, false); }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            final AtomicReference<Throwable> eAdd = new AtomicReference<Throwable>();
            final AtomicReference<Throwable> eStart = new AtomicReference<Throwable>();
            final AtomicBoolean removeThrew = new AtomicBoolean();
            Thread tRem = new Thread(() -> {
                try {
                    g.executeBind(false, "remove", () -> {
                        inRemove.countDown();
                        await(relRemove, "R7-L1 relRemove");
                        ops.add("UNBIND:1");
                        throw new RuntimeException("remove-fail");
                    });
                } catch (RuntimeException ex) {
                    removeThrew.set("remove-fail".equals(ex.getMessage()));
                }
            });
            tRem.start();
            await(inRemove, "R7-L1 inRemove");
            Thread tAdd = new Thread(() -> {
                try { g.executeBind(true, "add", () -> ops.add("BIND:1")); }
                catch (Throwable t) { eAdd.set(t); }
            });
            tAdd.start();
            long dl = System.currentTimeMillis() + 5000L;
            while (g.getPendingBindingEpoch() < 2L) {
                check(System.currentTimeMillis() < dl, "R7-L1 wait add epoch 2");
                Thread.yield();
            }
            Field psf = CarPlayStartModeGate.class.getDeclaredField("pendingStartSeq");
            psf.setAccessible(true);
            Thread tStart = new Thread(() -> {
                try {
                    WriterPermit p = g.acquireStartPermit("start2");
                    StartToken tok = g.beginStart(p,
                        new ResourceSnap[]{new ResourceSnap(2, 1, 2, 1, 1, 0, 1, 0)},
                        null, new LiveState(true, false, false, false, false), "DEV2", false);
                    check(tok != null, "R7-L1 start2 token must NOT be null");
                    ops.add("START");
                    g.completeStart(tok);
                    g.releaseWriter(p);
                } catch (Throwable t) { eStart.set(t); }
            });
            tStart.start();
            dl = System.currentTimeMillis() + 5000L;
            while (psf.getLong(g) == 0L) {
                check(System.currentTimeMillis() < dl, "R7-L1 wait start2 reservation");
                Thread.yield();
            }
            relRemove.countDown();
            tRem.join(5000L);
            check(removeThrew.get(), "R7-L1 remove threw");
            joinChecked(tAdd, eAdd, "R7-L1 tAdd");
            joinChecked(tStart, eStart, "R7-L1 tStart");
            g.onDeviceActivated("DEV2");
            g.submitUiZero(false, -1L, -1L);
            check(g.getInstalledBindingEpoch() == 2L && g.getPendingBindingEpoch() == 2L,
                "R7-L1 epochs 2/2");
            check(psf.getLong(g) == 0L, "R7-L1 pendingStartSeq cleared");
            check(g.getState() == CarPlayStartModeGate.STATE_ACTIVE, "R7-L1 state ACTIVE");
            check(ops.equals(Arrays.asList("UNBIND:1", "BIND:1", "START", "UI:0")),
                "R7-L1 trace expected [UNBIND:1, BIND:1, START, UI:0], got " + ops);
        }

        /* 4. Codex rev8 M1: queued start (behindStart) keeps strict FIFO so an explicit tap
         *    followed by MAINUNIT TAKE is NOT hoisted past TAKE by a subsequent autoRestore. */
        {
            final Harness h = new Harness();
            h.initController();
            final CarPlayDSIManager mgr = createStockManager(h, h.sh);
            final TMDevice dev = makeDevice("AA:82", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.MAINUNIT);
            final CountDownLatch inBusy = new CountDownLatch(1);
            final CountDownLatch relBusy = new CountDownLatch(1);
            final AtomicBoolean busyDone = new AtomicBoolean();
            h.onRequestModeChange = () -> {
                if (busyDone.compareAndSet(false, true)) {
                    inBusy.countDown();
                    await(relBusy, "R8-M1 relBusy");
                }
            };
            final AtomicReference<Throwable> eBusy = new AtomicReference<Throwable>();
            final AtomicReference<Throwable> eStart = new AtomicReference<Throwable>();
            Thread tBusy = new Thread(() -> {
                try {
                    h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(3, 1, 1)}, new IDSIResource[0], "busy");
                } catch (Throwable t) { eBusy.set(t); }
            });
            tBusy.start();
            await(inBusy, "R8-M1 inBusy");
            Thread tStart = new Thread(() -> {
                try {
                    h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                        stockCarPlayRes(1, 2, 5), stockCarPlayRes(3, 1, 5)
                    });
                } catch (Throwable t) { eStart.set(t); }
            });
            tStart.start();
            Field psf = CarPlayStartModeGate.class.getDeclaredField("pendingStartSeq");
            psf.setAccessible(true);
            CarPlayStartModeGate g = getGate(h);
            long dl = System.currentTimeMillis() + 5000L;
            while (psf.getLong(g) == 0L) {
                check(System.currentTimeMillis() < dl, "R8-M1 wait pendingStart");
                Thread.yield();
            }
            /* While start waits: explicit UI(0), then MAINUNIT TAKE, then SCREEN allow (owner still DEVICE),
             * then publish MAINUNIT before unblocking writer and activating. */
            h.ctrl.requestUI(0);
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 1, 2, 1, 1, 0)}, "user action");
            mgr.requestConstraintsChange(h.tmState, Resource.SCREEN, false);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
            relBusy.countDown();
            joinChecked(tBusy, eBusy, "R8-M1 tBusy");
            joinChecked(tStart, eStart, "R8-M1 tStart");
            h.onRequestModeChange = null;
            h.activate(dev);
            check(screenTransfers(h.sentModes).equals(Collections.singletonList(Integer.valueOf(1))),
                "R8-M1 screen expected [1] (MAINUNIT TAKE), got " + screenTransfers(h.sentModes));
            check(h.sentUi.isEmpty(),
                "R8-M1 tap cancelled by MAINUNIT TAKE must NOT revive as UI(0), got " + h.sentUi);
            h.deinitController();
        }

        passed++;
    }

    private static void testRoundTenFindings() throws Exception {
        /* 1. Codex rev10 M1: OnlinePOICallHandler ending a call in ACTIVE sends
         *    "mainunit call inactive" (SRC_MU_CALL) BEFORE StateHandlerImpl.updateState()
         *    clears AUDIO_MEDIA restriction. Deferred audio UNTAKE must emit once
         *    updateState fires, on both US and CN (both screen owners). */
        for (final ResourceOwner screenOwner : new ResourceOwner[]{ResourceOwner.MAINUNIT, ResourceOwner.DEVICE}) {
            final Harness h = new Harness();
            final StateHandlerImpl realSh = new StateHandlerImpl(h.ctx);
            realSh.init();
            h.overrideStateHandler = realSh;
            h.initController();
            createStockManager(h, realSh);
            final TMDevice dev = makeDevice("AA:90", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            TMState s0 = realSh.getCurrentState();
            s0.restrictAccessTo(Resource.SCREEN);
            s0.setOwnerForResource(Resource.SCREEN, screenOwner);
            s0.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.MAINUNIT);
            realSh.updateState(s0);
            int sOwnInt = screenOwner == ResourceOwner.DEVICE ? 2 : 1;
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                stockCarPlayRes(1, sOwnInt, 5), stockCarPlayRes(3, 1, 5)
            });
            /* RVC clears, then user requests DEVICE audio, then Online POI call starts. */
            TMState s1 = realSh.getCurrentState();
            s1.allowAccessTo(Resource.SCREEN);
            s1.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.DEVICE);
            realSh.updateState(s1);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{stockCarPlayRes(3, 2, 0)}, "user action");
            /* OnlinePOICallHandler.updatePOICall(true): call=true then restrict AUDIO_MEDIA via updateState. */
            h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(1, 1, 0)},
                new IDSIResource[]{dsiRes(1, 1, 3, 1, 0, 0, 3)}, "mainunit call active");
            TMState sCall = realSh.getCurrentState();
            sCall.restrictAccessTo(Resource.AUDIO_MEDIA);
            realSh.updateState(sCall);
            /* Activate. */
            realSh.setServiceStatus(true);
            setConn(dev, TMDevice.ConnectionState.ACTIVE);
            h.dioState = Harness.DIO_READY;
            h.fireDeviceActivated(dev);
            h.drainTm();
            check(getGateListSize(getGate(h), "activeDeferredBases") == 1,
                "R10-M1 audio UNTAKE parked while Online POI call active");
            /* OnlinePOICallHandler.updatePOICall(false): call=false FIRST, THEN updateState clears AUDIO_MEDIA! */
            h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(1, 0, 0)},
                new IDSIResource[]{dsiRes(1, 1, 4, 1, 0, 1, 1)}, "mainunit call inactive");
            check(!audioTransfers(h.sentModes).contains(Integer.valueOf(2)),
                "R10-M1 still held before updateState clears AUDIO_MEDIA");
            TMState sEnd = realSh.getCurrentState();
            sEnd.allowAccessTo(Resource.AUDIO_MEDIA);
            realSh.updateState(sEnd);
            h.drainTm();
            List<Integer> at = audioTransfers(h.sentModes);
            check(!at.isEmpty() && at.get(at.size() - 1).intValue() == 2 && at.contains(Integer.valueOf(4)),
                "R10-M1 (" + screenOwner + ", cn=" + h.isCnVariant + ") expected [..., 4, 2], got " + at);
            check(getGateListSize(getGate(h), "activeDeferredBases") == 0,
                "R10-M1 activeDeferredBases cleared");
            h.deinitController();
        }

        /* 2a. Codex rev10 M2: pre-existing Online POI call (AUDIO_MEDIA restricted BEFORE RVC start).
         *     Clear SCREEN, end call in stock order during STARTING, request DEVICE audio, activate
         *     -> CN emits audio UNTAKE (2) and clears parked base (no phantom SRC_CONSTRAINT hold). */
        for (final ResourceOwner screenOwner : new ResourceOwner[]{ResourceOwner.MAINUNIT, ResourceOwner.DEVICE}) {
            final Harness h = new Harness();
            final StateHandlerImpl realSh = new StateHandlerImpl(h.ctx);
            realSh.init();
            h.overrideStateHandler = realSh;
            h.initController();
            final TMDevice dev = makeDevice("AA:91", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            TMState s0 = realSh.getCurrentState();
            s0.restrictAccessTo(Resource.SCREEN);
            s0.restrictAccessTo(Resource.AUDIO_MEDIA);
            s0.setOwnerForResource(Resource.SCREEN, screenOwner);
            s0.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.MAINUNIT);
            realSh.updateState(s0);
            int sOwnInt = screenOwner == ResourceOwner.DEVICE ? 2 : 1;
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                stockCarPlayRes(1, sOwnInt, 5), stockCarPlayRes(3, 1, 5)
            });
            /* Clear SCREEN. */
            TMState s1 = realSh.getCurrentState();
            s1.allowAccessTo(Resource.SCREEN);
            realSh.updateState(s1);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            /* End pre-existing call in stock order during STARTING. */
            h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(1, 0, 0)},
                new IDSIResource[]{dsiRes(1, 1, 4, 1, 0, 1, 1)}, "mainunit call inactive");
            TMState s2 = realSh.getCurrentState();
            s2.allowAccessTo(Resource.AUDIO_MEDIA);
            s2.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.DEVICE);
            realSh.updateState(s2);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{stockCarPlayRes(3, 2, 0)}, "user action");
            realSh.setServiceStatus(true);
            setConn(dev, TMDevice.ConnectionState.ACTIVE);
            h.dioState = Harness.DIO_READY;
            h.fireDeviceActivated(dev);
            h.drainTm();
            List<Integer> at = audioTransfers(h.sentModes);
            check(at.contains(Integer.valueOf(2)),
                "R10-M2a (" + screenOwner + ", cn=" + h.isCnVariant + ") expected audio UNTAKE(2), got " + at);
            check(getGateListSize(getGate(h), "activeDeferredBases") == 0,
                "R10-M2a zero parked");
            h.deinitController();
        }

        /* 2b. Codex rev10 M2 control: independent AUDIO_MEDIA restriction still active (e.g. eCall)
         *     when MU call ends -> audio UNTAKE stays parked until AUDIO_MEDIA actually clears. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:92", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.tmState.restrictAccessTo(Resource.AUDIO_MEDIA);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.MAINUNIT);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                stockCarPlayRes(1, 1, 5), stockCarPlayRes(3, 1, 5)
            });
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(1, 0, 0)},
                new IDSIResource[]{dsiRes(1, 1, 4, 1, 0, 1, 1)}, "mainunit call inactive");
            /* Note AUDIO_MEDIA remains restricted! */
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{stockCarPlayRes(3, 2, 0)}, "user action");
            h.activate(dev);
            check(!audioTransfers(h.sentModes).contains(Integer.valueOf(2)),
                "R10-M2b independent AUDIO_MEDIA restriction must keep audio UNTAKE parked: "
                    + audioTransfers(h.sentModes));
            h.deinitController();
        }

        /* 3. Codex rev10 M3: RVC-off while start permit waits behind a busy writer preserves
         *    CN restricted-start seed captured alongside initRes -> CN emits audio UNTAKE (2). */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:93", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.tmState.allowAccessTo(Resource.AUDIO_MEDIA);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.MAINUNIT);
            final CountDownLatch inBusy = new CountDownLatch(1);
            final CountDownLatch relBusy = new CountDownLatch(1);
            final AtomicBoolean busyDone = new AtomicBoolean();
            h.onRequestModeChange = () -> {
                if (busyDone.compareAndSet(false, true)) {
                    inBusy.countDown();
                    await(relBusy, "R10-M3 relBusy");
                }
            };
            final AtomicReference<Throwable> eBusy = new AtomicReference<Throwable>();
            final AtomicReference<Throwable> eStart = new AtomicReference<Throwable>();
            Thread tBusy = new Thread(() -> {
                try { h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(3, 1, 1)}, new IDSIResource[0], "busy"); }
                catch (Throwable t) { eBusy.set(t); }
            });
            tBusy.start();
            await(inBusy, "R10-M3 inBusy");
            Thread tStart = new Thread(() -> {
                try {
                    h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                        stockCarPlayRes(1, 1, 5), stockCarPlayRes(3, 1, 5)
                    });
                } catch (Throwable t) { eStart.set(t); }
            });
            tStart.start();
            Field psf = CarPlayStartModeGate.class.getDeclaredField("pendingStartSeq");
            psf.setAccessible(true);
            CarPlayStartModeGate g = getGate(h);
            long dl = System.currentTimeMillis() + 5000L;
            while (psf.getLong(g) == 0L) {
                check(System.currentTimeMillis() < dl, "R10-M3 wait pendingStart");
                Thread.yield();
            }
            /* Allow SCREEN and request row-0 DEVICE screen/audio while startService is waiting. */
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.DEVICE);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{stockCarPlayRes(1, 2, 0), stockCarPlayRes(3, 2, 0)}, "user action");
            relBusy.countDown();
            joinChecked(tBusy, eBusy, "R10-M3 tBusy");
            joinChecked(tStart, eStart, "R10-M3 tStart");
            h.onRequestModeChange = null;
            h.activate(dev);
            check(audioTransfers(h.sentModes).equals(Collections.singletonList(Integer.valueOf(2))),
                "R10-M3 (cn=" + h.isCnVariant + ") expected audio [2], got " + audioTransfers(h.sentModes));
            check(getGateListSize(getGate(h), "activeDeferredBases") == 0,
                "R10-M3 zero parked");
            h.deinitController();
        }

        /* 4. Codex rev10 L1: serviceStarted=TRUE arrives while isActivationStillValid() is in flight
         *    and about to return false -> notifyActivationSignal() triggers bounded re-check and flushes. */
        {
            final List<String> ops = Collections.synchronizedList(new ArrayList<String>());
            final AtomicBoolean nowValid = new AtomicBoolean(false);
            final CountDownLatch inProbe = new CountDownLatch(1);
            final CountDownLatch relProbe = new CountDownLatch(1);
            final AtomicInteger calls = new AtomicInteger();
            final CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) { ops.add("MODE:" + b.reason); }
                public void sendUiZero(long u) {}
                public LiveState probeLiveState() { return new LiveState(true, false, false, false, false); }
                public boolean isActivationStillValid(Object s, Object e) {
                    boolean v = nowValid.get();
                    if (calls.incrementAndGet() == 1) {
                        inProbe.countDown();
                        await(relProbe, "R10-L1 relProbe");
                    }
                    return v;
                }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            WriterPermit p = g.acquireStartPermit("s");
            StartToken tok = g.beginStart(p, new ResourceSnap[]{new ResourceSnap(2, 3, 1, 0, 0, 3, 1, 0)},
                null, new LiveState(true, true, false, false, false), "D", false);
            g.completeStart(tok);
            g.releaseWriter(p);
            g.submitModeChange(new ResourceSnap[]{new ResourceSnap(2, 4, 1, 0, 1, 1, 1, 0)},
                null, "requestConstraintsChange");
            final AtomicReference<Throwable> err = new AtomicReference<Throwable>();
            Thread tAct = new Thread(() -> {
                try { g.onDeviceActivated("D"); } catch (Throwable t) { err.set(t); }
            });
            tAct.start();
            await(inProbe, "R10-L1 inProbe");
            /* Concurrent signal completes BEFORE thread 1 returns false from first probe. */
            nowValid.set(true);
            g.notifyActivationSignal();
            check(!g.hadRejectedActivation(), "R10-L1 not yet rejected when signal fired");
            relProbe.countDown();
            joinChecked(tAct, err, "R10-L1 tAct");
            check(g.getState() == CarPlayStartModeGate.STATE_ACTIVE, "R10-L1 flushed to ACTIVE");
            check(ops.equals(Collections.singletonList("MODE:deferred:requestConstraintsChange")),
                "R10-L1 flushed release: " + ops);
            check(calls.get() == 4,
                "R10-L1 expected 4 validity probes (initial + retry + planToBuild + planForFirst), got " + calls.get());
        }

        /* 5. Codex rev11 M1: pre-existing POI call + RVC on CN, allow SCREEN, end call, request
         *    DEVICE audio, mute, renew SCREEN, activate, resume before NORMAL -> CN must keep
         *    audio UNTAKE parked while SCREEN is restricted, then emit on SCREEN allow. */
        {
            final Harness h = new Harness();
            h.initController();
            final TMDevice dev = makeDevice("AA:94", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.tmState.restrictAccessTo(Resource.AUDIO_MEDIA);
            h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.MAINUNIT);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                stockCarPlayRes(1, 1, 5), stockCarPlayRes(3, 1, 5)
            });
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            h.ctrl.requestModeChange(new IDSIAppState[]{dsiApp(1, 0, 0)},
                new IDSIResource[]{dsiRes(1, 1, 4, 1, 0, 1, 1)}, "mainunit call inactive");
            h.tmState.allowAccessTo(Resource.AUDIO_MEDIA);
            h.tmState.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.DEVICE);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{stockCarPlayRes(3, 2, 0)}, "user action");
            h.tmState.setStateForResource(Resource.AUDIO_MEDIA, ResourceState.PAUSED_BY_MUTE);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(1, 1, 3, 1, 0, 0, 3)}, "audio paused by mute");
            h.tmState.restrictAccessTo(Resource.SCREEN);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 3, 1, 0, 0, 3)}, "requestConstraintsChange");
            h.activate(dev);
            /* Resume before NORMAL while SCREEN is still restricted. */
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(1, 1, 4, 1, 0, 1, 1)}, "audio play after mute");
            h.tmState.setStateForResource(Resource.AUDIO_MEDIA, ResourceState.NORMAL);
            if (h.isCnVariant) {
                check(!audioTransfers(h.sentModes).contains(Integer.valueOf(2)),
                    "R11-M1 CN must NOT emit audio UNTAKE(2) while SCREEN restricted: "
                        + audioTransfers(h.sentModes));
                h.tmState.allowAccessTo(Resource.SCREEN);
                h.ctrl.requestModeChange(new IDSIAppState[0],
                    new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
                check(audioTransfers(h.sentModes).contains(Integer.valueOf(2)),
                    "R11-M1 CN emits audio UNTAKE(2) once SCREEN allowed: " + audioTransfers(h.sentModes));
            }
            h.deinitController();
        }

        /* 6. Codex rev11 M2 + L1:
         *    (a) onLiveStateUpdated racing an applyActiveDeferredBasesAfterSend probe re-probes and emits;
         *    (b) onLiveStateUpdated restricting audio during recheckActiveDeferredBasesAsWriter re-probes and holds;
         *    (c) unseeded probe (exception from getCurrentState) on a seeded recheck does NOT release parked base. */
        {
            final List<String> ops = Collections.synchronizedList(new ArrayList<String>());
            final AtomicBoolean restricted = new AtomicBoolean(true);
            final AtomicBoolean throwNextProbe = new AtomicBoolean(false);
            final AtomicInteger probeIdx = new AtomicInteger();
            final AtomicReference<Runnable> onProbe = new AtomicReference<Runnable>();
            final CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) {
                    ops.add(b.reason + ":" + b.resources[0].transferType);
                }
                public void sendUiZero(long u) {}
                public LiveState probeLiveState() {
                    probeIdx.incrementAndGet();
                    if (throwNextProbe.compareAndSet(true, false)) {
                        return new LiveState(false, false, false, false, false);
                    }
                    LiveState snap = new LiveState(true, false, restricted.get(), false, false);
                    Runnable r = onProbe.getAndSet(null);
                    if (r != null) r.run();
                    return snap;
                }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            WriterPermit p = g.acquireStartPermit("s");
            StartToken tok = g.beginStart(p, new ResourceSnap[]{new ResourceSnap(1, 1, 2, 1, 1, 0, 1, 0)},
                null, new LiveState(true, false, false, false, false), "D", false);
            g.completeStart(tok);
            g.releaseWriter(p);
            restricted.set(false);
            g.submitModeChange(new ResourceSnap[]{new ResourceSnap(1, 2, 2, 1, 1, 0, 2, 0)}, null, "user action");
            restricted.set(true);
            g.submitModeChange(new ResourceSnap[]{new ResourceSnap(1, 3, 1, 0, 0, 3, 1, 0)}, null, "mainunit call active");
            g.onDeviceActivated("D");
            check(getGateListSize(g, "activeDeferredBases") == 1, "R11-M2 parked");

            /* (a) Race: probe returns restricted=true, then onLiveStateUpdated flips restricted=false before probe returns. */
            onProbe.set(() -> {
                restricted.set(false);
                g.onLiveStateUpdated();
            });
            g.submitModeChange(new ResourceSnap[]{new ResourceSnap(1, 4, 1, 0, 1, 1, 1, 0)}, null, "mainunit call inactive");
            check(getGateListSize(g, "activeDeferredBases") == 0,
                "R11-M2a racing unrestricted update must be retried and emit: " + ops);
            check(!ops.isEmpty() && ops.get(ops.size() - 1).endsWith(":2"),
                "R11-M2a emitted UNTAKE(2): " + ops);

            /* (b) & (c) Fresh start: park, release while restricted, test unseeded probe & racing restriction. */
            ops.clear();
            WriterPermit p2 = g.acquireStartPermit("s2");
            StartToken tok2 = g.beginStart(p2, new ResourceSnap[]{new ResourceSnap(1, 1, 2, 1, 1, 0, 1, 0)},
                null, new LiveState(true, false, false, false, false), "D", false);
            g.completeStart(tok2);
            g.releaseWriter(p2);
            restricted.set(false);
            g.submitModeChange(new ResourceSnap[]{new ResourceSnap(1, 2, 2, 1, 1, 0, 2, 0)}, null, "user action");
            restricted.set(true);
            g.submitModeChange(new ResourceSnap[]{new ResourceSnap(1, 3, 1, 0, 0, 3, 1, 0)}, null, "mainunit call active");
            g.onDeviceActivated("D");
            g.submitModeChange(new ResourceSnap[]{new ResourceSnap(1, 4, 1, 0, 1, 1, 1, 0)}, null, "mainunit call inactive");
            check(getGateListSize(g, "activeDeferredBases") == 1, "R11-M2bc still parked while restricted");
            /* (c) Unseeded probe during recheck must NOT release parked base! */
            throwNextProbe.set(true);
            g.onLiveStateUpdated();
            check(getGateListSize(g, "activeDeferredBases") == 1,
                "R11-L1 unseeded probe must NOT release known live block: " + ops);
            /* (b) Recheck samples restricted=false, then races with restricted=true + onLiveStateUpdated -> must stay parked! */
            restricted.set(false);
            onProbe.set(() -> {
                restricted.set(true);
                g.onLiveStateUpdated();
            });
            g.onLiveStateUpdated();
            check(getGateListSize(g, "activeDeferredBases") == 1,
                "R11-M2b racing restriction during recheck must NOT release: " + ops);
            /* Clean unrestricted update -> now emits! */
            restricted.set(false);
            g.onLiveStateUpdated();
            check(getGateListSize(g, "activeDeferredBases") == 0,
                "R11-M2b emits once truly unrestricted: " + ops);
            check(!ops.isEmpty() && ops.get(ops.size() - 1).endsWith(":2"),
                "R11-M2b final UNTAKE(2): " + ops);
        }

        /* 7. Codex rev12 M1: starting PAUSED or PAUSED_BY_MUTE under RVC with AUDIO_MEDIA
         *    owner DEVICE uses CarPlayDSIManager's pause-seeded BORROW (NOT CN screen-induced);
         *    resuming during STARTING must emit audio UNBORROW [4] on all 5 variants. */
        for (final ResourceState pauseState : new ResourceState[]{ResourceState.PAUSED, ResourceState.PAUSED_BY_MUTE}) {
            final String resumeReason = (pauseState == ResourceState.PAUSED_BY_MUTE)
                ? "audio play after mute" : "audio play";
            final Harness h = new Harness();
            final StateHandlerImpl realSh = new StateHandlerImpl(h.ctx);
            realSh.init();
            h.overrideStateHandler = realSh;
            h.initController();
            final TMDevice dev = makeDevice("AA:95", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.activeDevice = dev;
            TMState s0 = realSh.getCurrentState();
            s0.restrictAccessTo(Resource.SCREEN);
            s0.setOwnerForResource(Resource.SCREEN, ResourceOwner.MAINUNIT);
            s0.setOwnerForResource(Resource.AUDIO_MEDIA, ResourceOwner.DEVICE);
            s0.setStateForResource(Resource.AUDIO_MEDIA, pauseState);
            realSh.updateState(s0);
            /* Match CarPlayDSIManager.getResources: owner=1, takeType=3 for PAUSED/PAUSED_BY_MUTE. */
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                stockCarPlayRes(1, 1, 5), dsiRes(1, 1, 3, 1, 0, 0, pauseState == ResourceState.PAUSED_BY_MUTE ? 1 : 2)
            });
            TMState s1 = realSh.getCurrentState();
            s1.allowAccessTo(Resource.SCREEN);
            realSh.updateState(s1);
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(2, 1, 4, 1, 0, 1, 1)}, "requestConstraintsChange");
            /* Stock audio play / audio play after mute (owner 2, transfer 4) then NORMAL. */
            h.ctrl.requestModeChange(new IDSIAppState[0],
                new IDSIResource[]{dsiRes(1, 2, 4, 1, 0, 1, 1)}, resumeReason);
            TMState s2 = realSh.getCurrentState();
            s2.setStateForResource(Resource.AUDIO_MEDIA, ResourceState.NORMAL);
            realSh.updateState(s2);
            realSh.setServiceStatus(true);
            setConn(dev, TMDevice.ConnectionState.ACTIVE);
            h.dioState = Harness.DIO_READY;
            h.fireDeviceActivated(dev);
            h.drainTm();
            check(audioTransfers(h.sentModes).equals(Collections.singletonList(Integer.valueOf(4))),
                "R12-M1 (" + pauseState + ", cn=" + h.isCnVariant + ") expected audio [4], got "
                    + audioTransfers(h.sentModes));
            check(getGateListSize(getGate(h), "activeDeferredBases") == 0,
                "R12-M1 zero parked");
            h.deinitController();
        }

        /* 8. Codex rev12 L1: failed initial seed read must NOT weaken later protection once a
         *    subsequent seeded live read confirms an audio restriction. */
        {
            final List<String> ops = Collections.synchronizedList(new ArrayList<String>());
            final AtomicBoolean probeSeeded = new AtomicBoolean(false);
            final AtomicBoolean restricted = new AtomicBoolean(false);
            final CarPlayStartModeGate g = new CarPlayStartModeGate(new Sink() {
                public void sendModeChange(ModeBatch b, boolean d) {
                    ops.add(b.reason + ":" + b.resources[0].transferType);
                }
                public void sendUiZero(long u) {}
                public LiveState probeLiveState() {
                    if (!probeSeeded.get()) {
                        return new LiveState(false, false, false, false, false);
                    }
                    return new LiveState(true, false, restricted.get(), false, false);
                }
                public boolean isActivationStillValid(Object s, Object e) { return true; }
                public void scheduleRebindCheck(long gen, long ep) {}
            });
            /* Failed initial read -> unseeded start seed! */
            WriterPermit p = g.acquireStartPermit("s");
            StartToken tok = g.beginStart(p, new ResourceSnap[]{new ResourceSnap(1, 1, 2, 1, 1, 0, 1, 0)},
                null, new LiveState(false, false, false, false, false), "D", false);
            g.completeStart(tok);
            g.releaseWriter(p);
            g.submitModeChange(new ResourceSnap[]{new ResourceSnap(1, 2, 2, 1, 1, 0, 2, 0)}, null, "user action");
            g.submitModeChange(new ResourceSnap[]{new ResourceSnap(1, 3, 1, 0, 0, 3, 1, 0)}, null, "mainunit call active");
            g.onDeviceActivated("D");
            check(getGateListSize(g, "activeDeferredBases") == 1, "R12-L1 parked");
            /* Seeded live probe confirms audio restriction on call end. */
            probeSeeded.set(true);
            restricted.set(true);
            g.submitModeChange(new ResourceSnap[]{new ResourceSnap(1, 4, 1, 0, 1, 1, 1, 0)}, null, "mainunit call inactive");
            check(getGateListSize(g, "activeDeferredBases") == 1, "R12-L1 held by confirmed restriction");
            /* Next recheck probe fails (unseeded) -> must stay parked! */
            probeSeeded.set(false);
            g.onLiveStateUpdated();
            check(getGateListSize(g, "activeDeferredBases") == 1,
                "R12-L1 failing recheck must NOT release after seeded restriction was observed: " + ops);
            /* Seeded clear -> now emits! */
            probeSeeded.set(true);
            restricted.set(false);
            g.onLiveStateUpdated();
            check(getGateListSize(g, "activeDeferredBases") == 0, "R12-L1 released on seeded clear");
            check(!ops.isEmpty() && ops.get(ops.size() - 1).endsWith(":2"), "R12-L1 emitted UNTAKE(2): " + ops);

            /* Null seed with owner-1 audio BORROW must not throw NPE (direct gate caller). */
            WriterPermit pNull = g.acquireStartPermit("s-null");
            StartToken tokNull = g.beginStart(pNull, new ResourceSnap[]{new ResourceSnap(1, 3, 1, 0, 0, 3, 1, 0)},
                null, null, "D", false);
            check(tokNull != null, "R13-null-seed beginStart succeeded without NPE");
            g.completeStart(tokNull);
            g.releaseWriter(pNull);
        }

        passed++;
    }

    private static void setStartScreen(int v) throws Exception {
        Field f = Class.forName("com.luka.carplay.connectivity.CarPlaySettingsUi")
            .getDeclaredField("currentStartScreen");
        f.setAccessible(true);
        f.setInt(null, v);
    }

    /** The phone reports the main screen owner (1 = MAINUNIT, 2 = DEVICE) and app states. */
    private static void phoneReports(Harness h, int screenOwner, AppState[] apps) {
        h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{
            new org.dsi.ifc.carplay.Resource(2, screenOwner)}, apps, 1);
        h.drainTm();
    }

    /** A connection that hands the screen to CarPlay, as when CarPlay was the last MMI mode. */
    private static Harness startScreenSession(TMDevice dev) throws Exception {
        Harness h = new Harness();
        h.initController();
        h.activeDevice = dev;
        h.tmState.allowAccessTo(Resource.SCREEN);
        h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
        h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 2, 1, 2, 1, 1, 0)});
        return h;
    }

    private static TMDevice startScreenDevice(String id) throws Exception {
        return makeDevice(id, SmartphoneManager.SmartphoneType.CARPLAY, true,
            TMDevice.ConnectionState.ACTIVATING);
    }

    private static void testStartScreen() throws Exception {
        final AppState[] none = new AppState[0];
        final List<String> nowPlaying = Collections.singletonList("nowplaying:");
        try {
            /* 1. iPhone decides: nothing is sent that was not sent before. */
            setStartScreen(0);
            TMDevice dev = startScreenDevice("SS:01");
            Harness h = startScreenSession(dev);
            h.activate(dev);
            phoneReports(h, 2, none);
            check(h.sentUi2.isEmpty() && h.sentUi.isEmpty(), "iPhone decides sends nothing: " + h.logEvents);

            /* 2. Hand-over after activation: once, and not again on a later return to CarPlay. */
            setStartScreen(3);
            dev = startScreenDevice("SS:02");
            h = startScreenSession(dev);
            h.activate(dev);
            check(h.sentUi2.isEmpty(), "own ownership prediction is not a phone report");
            phoneReports(h, 2, none);
            check(h.sentUi2.equals(nowPlaying), "Now Playing requested on first show: " + h.sentUi2);
            phoneReports(h, 1, none);
            phoneReports(h, 2, none);
            check(h.sentUi2.equals(nowPlaying), "start screen is one-shot: " + h.sentUi2);

            /* 3. A reconnect is a new session and asks again. */
            setConn(dev, TMDevice.ConnectionState.ACTIVATING);
            h.serviceStartedProp.accept(Boolean.FALSE);
            h.sentUi2.clear();
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 2, 1, 2, 1, 1, 0)});
            h.activate(dev);
            phoneReports(h, 2, none);
            check(h.sentUi2.equals(nowPlaying), "reconnect requests the start screen again: " + h.sentUi2);

            /* 4. Hand-over while STARTING waits for activation. */
            dev = startScreenDevice("SS:04");
            h = startScreenSession(dev);
            phoneReports(h, 2, none);
            check(h.sentUi2.isEmpty(), "nothing is sent while STARTING");
            h.activate(dev);
            check(h.sentUi2.equals(nowPlaying), "early hand-over requested on activation: " + h.sentUi2);

            /* 5. MMI stays on the radio: no request, no screen take, until CarPlay is shown. */
            dev = startScreenDevice("SS:05");
            h = new Harness();
            h.initController();
            h.activeDevice = dev;
            h.tmState.allowAccessTo(Resource.SCREEN);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{dsiRes(2, 1, 1, 2, 1, 1, 0)});
            h.activate(dev);
            phoneReports(h, 1, none);
            check(h.sentUi2.isEmpty() && h.sentUi.isEmpty(), "start screen never takes the MMI screen");
            phoneReports(h, 2, none);
            check(h.sentUi2.equals(nowPlaying), "requested when CarPlay is first shown: " + h.sentUi2);

            /* 6. A key press or dial before the hand-over wins. */
            dev = startScreenDevice("SS:06");
            h = startScreenSession(dev);
            h.setPendingTelUrl("maps:", System.currentTimeMillis());
            h.activate(dev);
            phoneReports(h, 2, none);
            check(h.sentUi2.equals(Collections.singletonList("maps:")), "parked key target wins: " + h.sentUi2);
            dev = startScreenDevice("SS:07");
            h = startScreenSession(dev);
            ((IEventListener)h.ctrl).callNumber("12345");
            h.activate(dev);
            phoneReports(h, 2, none);
            check(h.sentUi2.equals(Collections.singletonList("tel:12345")), "dial wins: " + h.sentUi2);

            /* 7. Connecting during a call leaves the call screen alone, also after the call. */
            dev = startScreenDevice("SS:08");
            h = startScreenSession(dev);
            h.activate(dev);
            phoneReports(h, 2, new AppState[]{ new AppState(1, 2, 0) });
            check(h.sentUi2.isEmpty(), "no start screen over a call: " + h.sentUi2);
            phoneReports(h, 2, new AppState[]{ new AppState(1, 0, 0) });
            check(h.sentUi2.isEmpty(), "no start screen after that call either: " + h.sentUi2);

            /* 8. Maps, and Home as the HID button (no URL). */
            setStartScreen(2);
            dev = startScreenDevice("SS:09");
            h = startScreenSession(dev);
            h.activate(dev);
            phoneReports(h, 2, none);
            check(h.sentUi2.equals(Collections.singletonList("maps:")), "Maps start screen: " + h.sentUi2);
            setStartScreen(1);
            dev = startScreenDevice("SS:10");
            h = startScreenSession(dev);
            h.activate(dev);
            phoneReports(h, 2, none);
            check(h.sentUi2.isEmpty() && h.logEvents.contains("BUTTON:2:0") && h.logEvents.contains("BUTTON:2:1"),
                "Home start screen is the HID button: " + h.logEvents);

            /* 9. A session that ended before CarPlay was shown leaves nothing behind. */
            setStartScreen(3);
            dev = startScreenDevice("SS:11");
            h = startScreenSession(dev);
            h.activate(dev);
            h.ctrl.stopService();
            phoneReports(h, 2, none);
            check(h.sentUi2.isEmpty(), "ended session requests nothing: " + h.sentUi2);
        } finally {
            setStartScreen(0);
        }
        passed++;
        System.out.println("PASS testStartScreen");
    }

    /** Runs one startService and returns the initial MAIN_AUDIO request the phone would see. */
    private static ResourceRequest startWithFocus(Boolean focus, int owner, int type,
                                                  boolean restricted, boolean paused) throws Exception {
        CarPlayAudioFocusPolicy.resetForTest();
        final Boolean f = focus;
        if (f != null) {
            IAudioManager mgr = (IAudioManager)Proxy.newProxyInstance(
                IAudioManager.class.getClassLoader(), new Class<?>[]{IAudioManager.class},
                (p, m, a) -> "hasAudioFocus".equals(m.getName()) ? f : defaultVal(m.getReturnType()));
            CarPlayAudioFocusPolicy.onAudioManagerInit(null, mgr);
        }
        try {
            Harness h = new Harness();
            h.initController();
            h.activeDevice = makeDevice("AA:BB:CC", SmartphoneManager.SmartphoneType.CARPLAY, true,
                TMDevice.ConnectionState.ACTIVATING);
            h.tmState.allowAccessTo(Resource.SCREEN);
            if (restricted) h.tmState.restrictAccessTo(Resource.AUDIO_MEDIA);
            else h.tmState.allowAccessTo(Resource.AUDIO_MEDIA);
            if (paused) h.tmState.setStateForResource(Resource.AUDIO_MEDIA, ResourceState.PAUSED);
            h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                dsiRes(2, 1, 1, 2, 1, 1, 0), dsiRes(1, owner, type, 2, 1, 1, 0)});
            check(h.startCount.get() == 1, "service started");
            check(h.bufScreen.transferType == 1, "screen request untouched");
            check(h.tmState.isResourceOwnerMainUnit(Resource.AUDIO_MEDIA),
                "TMState owner untouched, media connection edge preserved");
            return h.bufAudio;
        } finally {
            CarPlayAudioFocusPolicy.resetForTest();
        }
    }

    private static void testStartOffersHeldAudio() throws Exception {
        final String ui = "com.luka.carplay.connectivity.CarPlaySettingsUi";
        autoPlayField(ui, "currentAutoPlay", Integer.valueOf(0));
        try {
            startOffersHeldAudio();
        } finally {
            autoPlayField(ui, "currentAutoPlay", Integer.valueOf(1));
        }
        /* Auto-Play Music on: offered whatever the car plays, except in a call or while muted. */
        ResourceRequest lent = startWithFocus(Boolean.FALSE, 1, 1, false, false);
        check(lent.transferType == 3 && lent.transferPriority == 1 && lent.unborrowConstraint == 1,
            "auto-play over a car source: BORROW " + lent);
        check(startWithFocus(Boolean.TRUE, 1, 1, false, false).transferType == 2, "auto-play, focus held: UNTAKE");
        check(startWithFocus(Boolean.FALSE, 1, 3, false, false).transferType == 3, "auto-play: call/speech BORROW kept");
        check(startWithFocus(Boolean.FALSE, 1, 1, true, false).transferType == 1, "auto-play: restricted audio stays TAKE");
        check(startWithFocus(Boolean.FALSE, 1, 1, false, true).transferType == 1, "auto-play: paused audio stays TAKE");
    }

    private static void startOffersHeldAudio() throws Exception {
        ResourceRequest stock = startWithFocus(Boolean.FALSE, 1, 1, false, false);
        check(stock.transferType == 1, "car source playing: still TAKE");
        ResourceRequest held = startWithFocus(Boolean.TRUE, 1, 1, false, false);
        check(held.transferType == 2, "focus held for phone: UNTAKE");
        check(held.transferPriority == stock.transferPriority
            && held.takeConstraint == stock.takeConstraint
            && held.borrowConstraint == stock.borrowConstraint
            && held.unborrowConstraint == stock.unborrowConstraint, "priority and constraints unchanged");
        check(startWithFocus(null, 1, 1, false, false).transferType == 1, "no audio manager: stock TAKE");
        check(startWithFocus(Boolean.TRUE, 1, 3, false, false).transferType == 3, "call/speech BORROW kept");
        check(startWithFocus(Boolean.TRUE, 2, 1, false, false).transferType == 2, "DEVICE owner stays UNTAKE");
        check(startWithFocus(Boolean.TRUE, 1, 1, true, false).transferType == 1, "restricted audio: stock TAKE");
        check(startWithFocus(Boolean.TRUE, 1, 1, false, true).transferType == 1, "paused audio: stock TAKE");
        passed++;
    }

    private static void autoPlayField(String cls, String name, Object v) throws Exception {
        Field f = Class.forName(cls).getDeclaredField(name);
        f.setAccessible(true);
        f.set(null, v);
    }

    /** Option on: a session that stays silent gets one discrete Play press, whatever source
     *  the car had; option off never does. */
    private static void testAutoPlayWiring() throws Exception {
        final String ui = "com.luka.carplay.connectivity.CarPlaySettingsUi";
        final int[][] cases = {{0, 0}, {1, 1}};   /* option, presses */
        try {
            for (int c = 0; c < cases.length; c++) {
                CarPlayAudioFocusPolicy.resetForTest();
                autoPlayField(ui, "currentAutoPlay", Integer.valueOf(cases[c][0]));
                TMDevice dev = startScreenDevice("AP:0" + c);
                Harness h = startScreenSession(dev);
                List<Runnable> delayed = ((QueueDispatcher)h.tmDisp).delayed;
                List<Runnable> polls = new ArrayList<Runnable>();
                h.activate(dev);
                /* The clean-up of an earlier wired session may run this late. */
                Method late = DSICarplayListenerImpl.class.getDeclaredMethod("resetScreenOwnership");
                late.setAccessible(true);
                late.invoke(h.listener);
                for (int n = 0; n < 2; n++) {
                    polls.clear(); polls.addAll(delayed); delayed.clear();
                    for (Runnable r : polls) r.run();
                    if (n == 0 && !delayed.isEmpty()) {
                        /* Age the session past the grace time instead of sleeping. */
                        Field ap = DSICarplayListenerImpl.class.getDeclaredField("autoPlay");
                        ap.setAccessible(true);
                        Field ms = ap.get(h.listener).getClass().getDeclaredField("activeMs");
                        ms.setAccessible(true);
                        ms.setLong(ap.get(h.listener), System.currentTimeMillis() - 5000L);
                    }
                }
                int play = 0;
                for (String b : h.logEvents) if (b.equals("BUTTON:19:0")) play++;
                check(play == cases[c][1], "auto-play case " + c + " presses " + h.logEvents);
                h.deinitController();
            }
        } finally {
            autoPlayField(ui, "currentAutoPlay", Integer.valueOf(1));
            CarPlayAudioFocusPolicy.resetForTest();
        }
        passed++;
    }

    private static Object unborrow(int dsiId, int id) {
        return new de.audi.app.terminalmode.dsi.DSIResource.Builder().setpOwner(1).setpResourceId(id)
            .setDsiResourceId(dsiId).setDsiResourceOwner(1).setDsiTakeType(4).setDsiBorrowConstraint(0)
            .setDsiTakeConstraint(0).setDsiUnborrowConstraint(0).build();
    }

    /** A car source borrows main audio with Auto-Play on, and opening the player gives it back. */
    private static void testMainAudioLoan() throws Exception {
        final String ui = "com.luka.carplay.connectivity.CarPlaySettingsUi";
        TMDevice dev = startScreenDevice("ML:00");
        Harness h = startScreenSession(dev);
        h.activate(dev);
        List<Runnable> delayed = ((QueueDispatcher)h.tmDisp).delayed;
        Method open = h.ctrl.getClass().getDeclaredMethod("returnMusic");
        open.setAccessible(true);
        Method change = null;
        for (Method m : h.ctrl.getClass().getMethods()) if (m.getName().equals("requestModeChange")) change = m;
        change.setAccessible(true);
        org.dsi.ifc.carplay.AppState[] noApps = new org.dsi.ifc.carplay.AppState[0];
        Object noStates = java.lang.reflect.Array.newInstance(change.getParameterTypes()[0].getComponentType(), 0);
        Object car = java.lang.reflect.Array.newInstance(change.getParameterTypes()[1].getComponentType(), 1);
        java.lang.reflect.Array.set(car, 0, new de.audi.app.terminalmode.dsi.carplay.CarPlayResource(3, 1, 0));

        try {
            for (int on = 0; on < 2; on++) {
                autoPlayField(ui, "currentAutoPlay", Integer.valueOf(on));
                h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{ new org.dsi.ifc.carplay.Resource(1, 2) }, noApps, 1);
                h.sentModes.clear();
                change.invoke(h.ctrl, noStates, car, "user action");
                ResourceRequest r = h.sentModes.get(0).res[0];
                check(on == 0 ? r.transferType == 1 && r.takeConstraint == 2
                    : r.transferType == 3 && r.transferPriority == 1 && r.takeConstraint == 0
                        && r.borrowConstraint == 0 && r.unborrowConstraint == 2,
                    "car source, Auto-Play=" + on + ": " + h.sentModes);
            }
            h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{ new org.dsi.ifc.carplay.Resource(1, 1) }, noApps, 1);
            /* A call in the car ends while USB plays on: the screen goes back, main audio does not. */
            Object both = java.lang.reflect.Array.newInstance(change.getParameterTypes()[1].getComponentType(), 2);
            java.lang.reflect.Array.set(both, 0, unborrow(2, 1));
            java.lang.reflect.Array.set(both, 1, unborrow(1, 3));
            h.sentModes.clear();
            change.invoke(h.ctrl, noStates, both, "mainunit call inactive");
            check(h.sentModes.size() == 1 && h.sentModes.get(0).res.length == 1
                && h.sentModes.get(0).res[0].resourceID == 2, "call end, screen only " + h.sentModes);
            delayed.clear();
            h.sentModes.clear();
            open.invoke(h.ctrl);
            runOnePoll(delayed);
            check(h.sentModes.size() == 1, "one release " + h.sentModes);
            ResourceRequest r = h.sentModes.get(0).res[0];
            check(r.resourceID == 1 && r.transferType == 4 && r.transferPriority == 1 && r.takeConstraint == 0
                && r.borrowConstraint == 1 && r.unborrowConstraint == 1, "as stock's audio play: " + r);
        } finally {
            autoPlayField(ui, "currentAutoPlay", Integer.valueOf(1));
        }
        h.deinitController();
        passed++;
    }

    private static int audioRequests(Harness h, int type) {
        int n = 0;
        for (int i = 0; i < h.sentModes.size(); i++) {
            ResourceRequest[] res = h.sentModes.get(i).res;
            for (int k = 0; res != null && k < res.length; k++) {
                if (res[k].resourceID == 1 && res[k].transferType == type) n++;
            }
        }
        return n;
    }

    /** USB or radio was last, Auto-Play on: BORROW at the start, one UNBORROW once ACTIVE. */
    private static void testStartLoan() throws Exception {
        org.dsi.ifc.carplay.AppState[] noApps = new org.dsi.ifc.carplay.AppState[0];
        for (int c = 0; c < 4; c++) {
            final Boolean held = Boolean.valueOf(c == 1);
            CarPlayAudioFocusPolicy.resetForTest();
            CarPlayAudioFocusPolicy.onAudioManagerInit(null, (IAudioManager)Proxy.newProxyInstance(
                IAudioManager.class.getClassLoader(), new Class<?>[]{IAudioManager.class},
                (p, m, a) -> "hasAudioFocus".equals(m.getName()) ? held : defaultVal(m.getReturnType())));
            try {
                TMDevice dev = startScreenDevice("SL:0" + c);
                Harness h = new Harness();
                h.initController();
                h.activeDevice = dev;
                h.tmState.allowAccessTo(Resource.SCREEN);
                h.tmState.allowAccessTo(Resource.AUDIO_MEDIA);
                h.tmState.setOwnerForResource(Resource.SCREEN, ResourceOwner.DEVICE);
                h.ctrl.startService(new IDSIAppState[0], new IDSIResource[]{
                    dsiRes(2, 2, 1, 2, 1, 1, 0), dsiRes(1, 1, 1, 2, 1, 1, 0)});
                List<Runnable> delayed = ((QueueDispatcher)h.tmDisp).delayed;
                check(h.bufAudio.transferType == (c == 1 ? 2 : 3), "start case " + c + ": " + h.bufAudio);
                h.sentModes.clear();
                runOnePoll(delayed);
                check(audioRequests(h, 4) == 0, "nothing before ACTIVE " + h.sentModes);
                h.activate(dev);
                runOnePoll(delayed);
                check(audioRequests(h, 4) == 0, "nothing before the iPhone reports an owner " + h.sentModes);
                /* 2: the iPhone took it by itself.  3: the driver chose a source of the car. */
                h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{
                    new org.dsi.ifc.carplay.Resource(1, c == 2 ? 2 : 1) }, noApps, 1);
                if (c == 3) com.luka.carplay.core.CarPlayAutoPlay.noteCarSourceKey();
                runOnePoll(delayed);
                if (!delayed.isEmpty()) runOnePoll(delayed);
                check(audioRequests(h, 4) == (c == 0 ? 1 : 0), "release case " + c + ": " + h.sentModes);
                if (c == 3) {
                    Method open = h.ctrl.getClass().getDeclaredMethod("returnMusic");
                    open.setAccessible(true);
                    open.invoke(h.ctrl);
                    runOnePoll(delayed);
                    check(audioRequests(h, 4) == 1, "opening the player ends the loan later " + h.sentModes);
                }
                check(audioRequests(h, 1) == 0 && audioRequests(h, 2) == 0, "no TAKE or UNTAKE " + h.sentModes);
                h.deinitController();
            } finally {
                CarPlayAudioFocusPolicy.resetForTest();
            }
        }
        passed++;
    }

    private static void runOnePoll(List<Runnable> delayed) {
        List<Runnable> polls = new ArrayList<Runnable>(delayed);
        delayed.clear();
        check(polls.size() == 1, "one poll pending, got " + polls.size());
        polls.get(0).run();
    }

    /** The CarPlay player opened by a key while the car has main audio: TAKE on open terms, then
     *  Play, UNTAKE if that does nothing; no Play with Auto-Play Music off. */
    private static void testMusicReturnWiring() throws Exception {
        TMDevice dev = startScreenDevice("MR:00");
        Harness h = startScreenSession(dev);
        h.activate(dev);
        List<Runnable> delayed = ((QueueDispatcher)h.tmDisp).delayed;
        Field mr = DSICarplayListenerImpl.class.getDeclaredField("musicReturn");
        mr.setAccessible(true);
        Method open = h.ctrl.getClass().getDeclaredMethod("returnMusic");
        open.setAccessible(true);
        org.dsi.ifc.carplay.AppState[] noApps = new org.dsi.ifc.carplay.AppState[0];

        h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{ new org.dsi.ifc.carplay.Resource(1, 2) }, noApps, 1);
        delayed.clear();
        open.invoke(h.ctrl);
        check(delayed.isEmpty(), "iPhone has the audio: nothing scheduled");

        h.listener.updateMode(new org.dsi.ifc.carplay.Resource[]{ new org.dsi.ifc.carplay.Resource(1, 1) }, noApps, 1);
        delayed.clear();
        h.sentModes.clear();
        h.logEvents.clear();
        open.invoke(h.ctrl);
        Object ret = mr.get(h.listener);
        Field sent = ret.getClass().getDeclaredField("sentMs"), pressed = ret.getClass().getDeclaredField("pressMs");
        sent.setAccessible(true);
        pressed.setAccessible(true);
        for (int n = 0; n < 5; n++) {
            runOnePoll(delayed);
            if (n == 0) {
                ResourceRequest offer = h.sentModes.get(0).res[0];
                check(audioTransfers(h.sentModes).equals(Collections.singletonList(Integer.valueOf(1)))
                    && offer.transferPriority == 1 && offer.takeConstraint == 1 && offer.borrowConstraint == 1,
                    "the iPhone may take the audio any time, sent " + h.sentModes);
                check(!h.logEvents.contains("BUTTON:19:0"), "no Play yet");
            } else {
                check(h.logEvents.contains("BUTTON:19:0"), "then Play " + h.logEvents);
            }
            sent.setLong(ret, System.currentTimeMillis() - 2000L);
            pressed.setLong(ret, System.currentTimeMillis() - 2000L);
        }
        check(audioTransfers(h.sentModes).equals(java.util.Arrays.asList(
            Integer.valueOf(1), Integer.valueOf(2), Integer.valueOf(1))), "TAKE, UNTAKE, TAKE, sent " + h.sentModes);
        ResourceRequest untake = h.sentModes.get(1).res[0];
        check(untake.transferType == 2 && untake.transferPriority == 0 && untake.takeConstraint == 0
            && untake.borrowConstraint == 0 && untake.unborrowConstraint == 0, "UNTAKE has no terms");

        String ui = "com.luka.carplay.connectivity.CarPlaySettingsUi";
        try {
            autoPlayField(ui, "currentAutoPlay", Integer.valueOf(0));
            delayed.clear();
            h.sentModes.clear();
            h.logEvents.clear();
            open.invoke(h.ctrl);
            runOnePoll(delayed);
            runOnePoll(delayed);
            check(h.sentModes.size() == 1 && delayed.isEmpty() && !h.logEvents.contains("BUTTON:19:0"),
                "Auto-Play off: no Play " + h.logEvents);
        } finally {
            autoPlayField(ui, "currentAutoPlay", Integer.valueOf(1));
        }
        h.deinitController();
        passed++;
    }

    /** MMI off and on in a session: Play once the iPhone has the audio, the return of main audio
     *  when it does not, nothing with Auto-Play Music off. */
    private static void testWakeResumeWiring() throws Exception {
        final int[] seen = new int[2];
        com.luka.carplay.core.CarPlayWakeResume.setListener(new com.luka.carplay.core.CarPlayWakeResume.Listener() {
            public void onStandby(boolean standby) { seen[standby ? 1 : 0]++; }
        });
        com.luka.carplay.connectivity.CarPlaySettingsUi.setPowerStandby(true);
        com.luka.carplay.connectivity.CarPlaySettingsUi.setPowerStandby(true);
        com.luka.carplay.connectivity.CarPlaySettingsUi.setPowerStandby(false);
        com.luka.carplay.core.CarPlayWakeResume.setListener(null);
        check(seen[0] == 1 && seen[1] == 1, "power state reaches the listener once each");
        final String ui = "com.luka.carplay.connectivity.CarPlaySettingsUi";
        org.dsi.ifc.carplay.AppState[] noApps = new org.dsi.ifc.carplay.AppState[0];
        try {
            for (int c = 0; c < 3; c++) {       /* 0: off, 1: iPhone has the audio, 2: car keeps it */
                CarPlayAudioFocusPolicy.resetForTest();
                autoPlayField(ui, "currentAutoPlay", Integer.valueOf(c == 0 ? 0 : 1));
                TMDevice dev = startScreenDevice("WR:0" + c);
                Harness h = startScreenSession(dev);
                h.activate(dev);
                List<Runnable> delayed = ((QueueDispatcher)h.tmDisp).delayed;
                DSICarplayListenerImpl l = h.listener;
                Field wf = DSICarplayListenerImpl.class.getDeclaredField("wakeResume");
                wf.setAccessible(true);
                Object wake = wf.get(l);
                Field answer = wake.getClass().getDeclaredField("answerMs");
                answer.setAccessible(true);
                Field af = DSICarplayListenerImpl.class.getDeclaredField("autoPlay");
                af.setAccessible(true);
                Object auto = af.get(l);
                Method cancel = auto.getClass().getMethod("cancel", String.class);
                cancel.invoke(auto, "test");
                delayed.clear();
                Method standby = h.ctrl.getClass().getDeclaredMethod("onStandby", boolean.class);
                standby.setAccessible(true);
                standby.invoke(h.ctrl, Boolean.TRUE);
                standby.invoke(h.ctrl, Boolean.FALSE);
                runOnePoll(delayed);
                if (c == 0) {
                    check(delayed.isEmpty(), "Auto-Play off: nothing after the wake");
                    h.deinitController();
                    continue;
                }
                l.updateMode(new org.dsi.ifc.carplay.Resource[]{
                    new org.dsi.ifc.carplay.Resource(1, c == 1 ? 2 : 1) }, noApps, 1);
                answer.setLong(wake, System.currentTimeMillis() - 1000L);
                runOnePoll(delayed);
                Field open = wake.getClass().getDeclaredField("opened");
                open.setAccessible(true);
                check(open.getBoolean(wake), "CarPlay opened, case " + c);
                answer.setLong(wake, System.currentTimeMillis() - 6000L);
                h.sentModes.clear();
                runOnePoll(delayed);
                Field armed = auto.getClass().getDeclaredField("armed");
                armed.setAccessible(true);
                check(armed.getBoolean(auto) == (c == 1), "auto-play runs again, case " + c);
                runOnePoll(delayed);
                check(h.sentModes.isEmpty() == (c == 1), "main audio asked back, case " + c + " " + h.sentModes);
                h.deinitController();
            }
        } finally {
            autoPlayField(ui, "currentAutoPlay", Integer.valueOf(1));
            CarPlayAudioFocusPolicy.resetForTest();
        }
        passed++;
    }

    public static void main(String[] args) throws Exception {
        testWakeResumeWiring();
        testMusicReturnWiring();
        testMainAudioLoan();
        testStartLoan();
        testStartOffersHeldAudio();
        testAutoPlayWiring();
        /* From here on the stock start: Auto-Play Music offers the car's main audio instead. */
        autoPlayField("com.luka.carplay.connectivity.CarPlaySettingsUi", "currentAutoPlay", Integer.valueOf(0));
        testDump002AndT4Lifecycle();
        testAppOnlyAndCallerMutation();
        testCoalescingMatrix();
        testIndependentHoldsAndOnlinePoi();
        testUiIntentDeferralAndCancellation();
        testResetsAndRebind();
        testConcurrencyAndThrowingFakes();
        testOwnershipTrackingAndStandaloneListener();
        testCodexDiffReviewFindingsD1ToD7();
        testRoundTwoFindingsR1ToR7();
        testRoundThreeInterleavings();
        testFocusLossTakesMainAudio();
        testRoundFiveStockChainAndFindings();
        testRoundSixFindings();
        testRoundSevenFindings();
        testRoundTenFindings();
        testStartScreen();
        System.out.println("PASS: CarPlayStartModeGateTest (" + passed + " groups)");
    }
}
