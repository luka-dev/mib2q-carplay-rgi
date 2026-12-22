import com.luka.carplay.core.CarPlayApp;
import de.audi.app.combi.bap.app.audio.CombiModuleAudio;
import de.audi.app.combi.bap.app.audio.sds.AppConnectorSDS;
import de.audi.app.sdsmanager.AppSDSManager;
import de.audi.app.sdsmanager.SDSAudioHandler;
import de.audi.app.sdsmanager.SDSHMIListener;
import de.audi.app.sdsmanager.SDSModelAccess;
import de.audi.app.sdsmanager.apps.SDSAdapter;
import de.audi.app.sdsmanager.apps.terminalmode.ITerminalModeSDSHandler;
import de.audi.app.sdsmanager.apps.terminalmode.TerminalModeSDSHandler;
import de.audi.app.terminalmode.CommandListHelper;
import de.audi.app.terminalmode.ConvenientCommandList;
import de.audi.app.terminalmode.IContext;
import de.audi.app.terminalmode.SDSAppHandler;
import de.audi.app.terminalmode.dsi.carplay.ICarplayDSIController;
import de.audi.app.terminalmode.dsi.carplay.SiriAction;
import de.audi.app.terminalmode.osgi.IServiceManager;
import de.audi.app.terminalmode.smartphone.carplay.CarPlaySpeechRequestHandler;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.HMIService;
import de.audi.atip.hmi.IHMIServiceApp;
import de.audi.atip.hmi.modelaccess.ChoiceModelApp;
import de.audi.atip.interapp.ISDSKeyInterceptor;
import de.audi.atip.interapp.combi.bap.audio.CombiBAPServiceSDS;
import de.audi.atip.interapp.terminalmode.TerminalModeAppState;
import de.audi.atip.interapp.terminalmode.TerminalModeDevice;
import de.audi.atip.log.LogChannel;
import de.audi.atip.msg.MsgDistributor;
import de.audi.atip.power.IPowerManager;
import de.audi.atip.start.IStartupManager;
import de.audi.atip.timer.Timer;
import de.audi.atip.timer.TimerListener;
import de.audi.kbd.hmi.AbstractKeyEventDistributor;
import de.audi.kbd.hmi.VirtualGUIManager;
import org.osgi.framework.ServiceReference;
import sun.misc.Unsafe;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;

/** Exercises the static SDSCombiPatch bytecode edits on SDSHMIListener and SDSAdapter,
 *  TerminalModeSDSHandler policy guards, and CarPlaySpeechRequestHandler short-press
 *  Siri tap ordering across US, EU, CN MU1003, and CN MU1404 stock JARs. */
public final class SDSCombiPatchTest {
    private static final Unsafe U;
    static {
        try {
            Field f = Unsafe.class.getDeclaredField("theUnsafe");
            f.setAccessible(true);
            U = (Unsafe)f.get(null);
        } catch (Exception e) {
            throw new AssertionError(e);
        }
    }

    private static final LogChannel LOG = new LogChannel() {
        public void log(int a, String b, Object c, Object d, Object e, Object f,
                        long g, long h, long i, int j, Throwable k) { }
        public void log(int a, int b, Object c, Object d, Object e, Object f,
                        long g, long h, long i, int j, Throwable k) { }
    };

    interface Call { Object run(String method, Object[] args) throws Exception; }

    private static <T> T proxy(Class<T> type, Call call) {
        return type.cast(Proxy.newProxyInstance(type.getClassLoader(), new Class<?>[]{type}, (p, m, a) -> {
            if (m.getName().equals("toString")) return type.getName();
            if (m.getName().equals("hashCode")) return System.identityHashCode(p);
            if (m.getName().equals("equals")) return p == a[0];
            return call.run(m.getName(), a);
        }));
    }

    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    private static void put(Object obj, String name, Object value) throws Exception {
        Class<?> cls = obj.getClass();
        while (cls != null) {
            try {
                Field field = cls.getDeclaredField(name);
                field.setAccessible(true);
                field.set(obj, value);
                return;
            } catch (NoSuchFieldException ignored) {
                cls = cls.getSuperclass();
            }
        }
        throw new NoSuchFieldException(name + " on " + obj.getClass().getName());
    }

    private static Object get(Object obj, String name) throws Exception {
        Field field = obj.getClass().getDeclaredField(name);
        field.setAccessible(true);
        return field.get(obj);
    }

    private static TerminalModeDevice device(final boolean active, final int method) throws Exception {
        TerminalModeDevice d = (TerminalModeDevice)U.allocateInstance(TerminalModeDevice.class);
        put(d, "deviceName", "iPhone");
        put(d, "connectionMethod", Integer.valueOf(method));
        put(d, "active", Boolean.valueOf(active));
        put(d, "isTerminalModeEnabled", Boolean.TRUE);
        put(d, "isAttached", Boolean.TRUE);
        return d;
    }

    private static TerminalModeAppState appState(final int appId, final boolean running) {
        return new TerminalModeAppState(appId, running);
    }

    private static void testTerminalModePolicy() throws Exception {
        TerminalModeSDSHandler handler = (TerminalModeSDSHandler)U.allocateInstance(TerminalModeSDSHandler.class);
        put(handler, "lc", LOG);
        put(handler, "combiSdsNotifyLock", new Object());

        /* Inactive device -> never suppress checkCombiState(). */
        handler.updateActiveDeviceState(device(false, TerminalModeDevice.CONN_METHOD_CARPLAY));
        check(!TerminalModeSDSHandler.shouldSuppressCombiCheck(true, (byte)0, handler),
            "inactive CarPlay must not suppress combi check");
        check(!TerminalModeSDSHandler.shouldSuppressCombiReset(),
            "inactive CarPlay must not suppress combi reset");

        /* Active Android Auto -> never suppress checkCombiState(). */
        handler.updateActiveDeviceState(device(true, TerminalModeDevice.CONN_METHOD_CARPLAY + 1));
        check(!TerminalModeSDSHandler.shouldSuppressCombiCheck(true, (byte)0, handler),
            "non-CarPlay device must not suppress combi check");

        /* Active CarPlay -> suppress for steering-wheel PTT unless external SDS is blocked (5). */
        handler.updateActiveDeviceState(device(true, TerminalModeDevice.CONN_METHOD_CARPLAY));
        check(handler.isCarPlayActive(), "carPlayActive must track active CarPlay");
        check(handler.isTerminalModeSpeechActive(), "short PTT must route to Siri while CarPlay active");
        check(TerminalModeSDSHandler.shouldSuppressCombiCheck(true, (byte)0, handler),
            "CarPlay PTT with SDS_NO_LANGUAGE (pttBlocked=0) must suppress VC popup");
        check(TerminalModeSDSHandler.shouldSuppressCombiCheck(true, (byte)2, handler),
            "CarPlay PTT with RVC disabler (2) must suppress VC popup");
        check(TerminalModeSDSHandler.shouldSuppressCombiCheck(true, (byte)9, handler),
            "CarPlay PTT with OPS disabler (9) must suppress VC popup");
        check(TerminalModeSDSHandler.shouldSuppressCombiCheck(true, (byte)10, handler),
            "CarPlay PTT with CarPlay audio disabler (10) must suppress VC popup");
        check(!TerminalModeSDSHandler.shouldSuppressCombiCheck(true, (byte)5, handler),
            "external-SDS-blocked (5) must preserve stock VC notification");
        check(!TerminalModeSDSHandler.shouldSuppressCombiCheck(false, (byte)0, handler),
            "MMI screen native SDS buttons (pttIgnore=false) must preserve stock VC notification");
        check(!TerminalModeSDSHandler.shouldSuppressCombiCheck(true, (byte)0, null),
            "null handler must not suppress");

        /* Active Siri speech (appId=3) locks BAP state 14 against late tempCombiTimer resets. */
        handler.updateAppStates(new TerminalModeAppState[]{ appState(3, true) });
        check(TerminalModeSDSHandler.isCombiSdsActive(), "active Siri must set combiSdsActive");
        check(TerminalModeSDSHandler.shouldSuppressCombiReset(),
            "active Siri must block resetTempCombiState from overwriting BAP state 14");

        handler.updateAppStates(new TerminalModeAppState[]{ appState(3, false) });
        check(!TerminalModeSDSHandler.isCombiSdsActive(), "stopped Siri must clear combiSdsActive");
        check(!TerminalModeSDSHandler.shouldSuppressCombiReset(),
            "stopped Siri must allow normal combi reset");

        handler.updateActiveDeviceState(device(false, TerminalModeDevice.CONN_METHOD_CARPLAY));
        check(!TerminalModeSDSHandler.shouldSuppressSdsStatusOverlay(),
            "inactive CarPlay must not suppress center-MMI SDS status overlay");
        check(!TerminalModeSDSHandler.enterPttStatusSuppress(1400001, (byte)0, handler),
            "inactive CarPlay must not enter PTT status suppression");

        /* Active CarPlay -> steering-wheel PTT keys 1400001..1400004 enter suppression,
         * while unknown key IDs and pttBlocked=5 do not. */
        handler.updateActiveDeviceState(device(true, TerminalModeDevice.CONN_METHOD_CARPLAY));
        check(TerminalModeSDSHandler.shouldSuppressSdsStatusOverlay(),
            "active CarPlay must suppress center-MMI SDS status overlay");
        check(!TerminalModeSDSHandler.enterPttStatusSuppress(1400000, (byte)0, handler),
            "unknown key ID below PTT range must not enter PTT status suppression");
        check(!TerminalModeSDSHandler.enterPttStatusSuppress(1400005, (byte)0, handler),
            "unknown key ID above PTT range must not enter PTT status suppression");
        check(!TerminalModeSDSHandler.enterPttStatusSuppress(1400001, (byte)5, handler),
            "pttBlocked=5 must not enter PTT status suppression");
        boolean e1 = TerminalModeSDSHandler.enterPttStatusSuppress(1400001, (byte)0, handler);
        boolean e2 = TerminalModeSDSHandler.enterPttStatusSuppress(1400002, (byte)2, handler);
        boolean e3 = TerminalModeSDSHandler.enterPttStatusSuppress(1400003, (byte)0, handler);
        boolean e4 = TerminalModeSDSHandler.enterPttStatusSuppress(1400004, (byte)0, handler);
        check(e1 && e2 && e3 && e4 && TerminalModeSDSHandler.isPttStatusSuppressed(),
            "nested PTT/PTT_LONG/PTT_DOUBLE/PTT_OFF suppression must be active");
        /* Separate thread must NOT see this thread's suppression state. */
        final boolean[] otherThreadSaw = new boolean[1];
        Thread t = new Thread(() -> {
            otherThreadSaw[0] = TerminalModeSDSHandler.isPttStatusSuppressed();
            boolean oe = TerminalModeSDSHandler.enterPttStatusSuppress(1400001, (byte)0, handler);
            if (!oe || !TerminalModeSDSHandler.isPttStatusSuppressed()) {
                otherThreadSaw[0] = true;
            }
            TerminalModeSDSHandler.exitPttStatusSuppress(oe);
            if (TerminalModeSDSHandler.isPttStatusSuppressed()) {
                otherThreadSaw[0] = true;
            }
        });
        t.start();
        t.join();
        check(!otherThreadSaw[0], "ThreadLocal PTT suppression must be isolated per thread");
        TerminalModeSDSHandler.exitPttStatusSuppress(e4);
        TerminalModeSDSHandler.exitPttStatusSuppress(e3);
        TerminalModeSDSHandler.exitPttStatusSuppress(e2);
        check(TerminalModeSDSHandler.isPttStatusSuppressed(),
            "outer PTT suppression must stay active after inner exits");
        TerminalModeSDSHandler.exitPttStatusSuppress(e1);
        check(!TerminalModeSDSHandler.isPttStatusSuppressed(),
            "PTT suppression must clear after outer exit");
        handler.updateActiveDeviceState(device(false, TerminalModeDevice.CONN_METHOD_CARPLAY));

        /* Regional EU/ER external-SDS recognizer guard (J-M1) defaults off and reads carplay.env. */
        java.io.File envTmp = java.io.File.createTempFile("carplay_env_", ".env");
        try {
            java.nio.file.Files.write(envTmp.toPath(),
                "export AUDIO_AMP_MODE=external\nexport SDS_EXT_RECOGNIZER=1\n".getBytes("ISO-8859-1"));
            check("1".equals(com.luka.carplay.connectivity.CarPlaySettingsUi.readEnvValue(
                envTmp.getPath(), "SDS_EXT_RECOGNIZER")),
                "readEnvValue must read SDS_EXT_RECOGNIZER=1");
            check(com.luka.carplay.connectivity.CarPlaySettingsUi.readEnvValue(
                envTmp.getPath(), "MISSING_KEY") == null,
                "readEnvValue must return null for absent key");
            TerminalModeSDSHandler.setExternalRecognizerForTest(true);
            check(TerminalModeSDSHandler.shouldUpdateExternalRecognizer(),
                "setExternalRecognizerForTest(true) must enable guard");
            TerminalModeSDSHandler.setExternalRecognizerForTest(false);
            check(!TerminalModeSDSHandler.shouldUpdateExternalRecognizer(),
                "setExternalRecognizerForTest(false) must disable guard");
        } finally {
            TerminalModeSDSHandler.resetExternalRecognizerForTest();
            envTmp.delete();
        }
    }

    private static void testPatchedSdsHmiListenerAndAdapter() throws Exception {
        final List<Integer> combiStates = new ArrayList<Integer>();
        final int[] timerRestarts = new int[1];
        final int[] timerCancels = new int[1];
        final boolean[] timerRunning = new boolean[1];

        de.audi.atip.timer.TimerListener timerListener = proxy(
            de.audi.atip.timer.TimerListener.class, (m, a) -> null);
        Timer timer = new Timer("testTempCombi", 3000L, true, timerListener) {
            public boolean isRunning() { return timerRunning[0]; }
            public synchronized void restart() { timerRestarts[0]++; timerRunning[0] = true; }
            public boolean cancel() { timerCancels[0]++; timerRunning[0] = false; return true; }
        };
        CombiBAPServiceSDS combi = proxy(CombiBAPServiceSDS.class, (m, a) -> {
            if ("updateSDSState".equals(m)) { combiStates.add((Integer)a[0]); }
            return null;
        });
        IStartupManager startupMgr = proxy(IStartupManager.class, (m, a) -> null);
        IFrameworkAccess fw = proxy(IFrameworkAccess.class, (m, a) -> {
            if ("getStartupMgr".equals(m)) return startupMgr;
            return null;
        });

        AppSDSManager mgr = (AppSDSManager)U.allocateInstance(AppSDSManager.class);
        put(mgr, "lc", LOG);
        put(mgr, "pttBlocked", Byte.valueOf((byte)0));

        TerminalModeSDSHandler tmHandler = (TerminalModeSDSHandler)U.allocateInstance(TerminalModeSDSHandler.class);
        put(tmHandler, "lc", LOG);
        put(tmHandler, "combiSdsNotifyLock", new Object());

        de.audi.app.sdsmanager.SDSManagerBaseActivator.setMapping(
            proxy(de.audi.app.sdsmanager.common.ISDSMapping.class, (m, a) -> Integer.valueOf(0)));

        SDSHMIListener listener = (SDSHMIListener)U.allocateInstance(SDSHMIListener.class);
        put(listener, "lc", LOG);
        put(listener, "framework", fw);
        put(listener, "sdsManager", mgr);
        put(listener, "terminalModeSDSHandler", tmHandler);
        put(listener, "tempCombiTimer", timer);
        put(listener, "combiService", combi);
        put(listener, "combiState", Integer.valueOf(6));
        put(listener, "tempCombiState", Integer.valueOf(12));

        Method handleIgnore = SDSHMIListener.class.getDeclaredMethod(
            "handleIgnoreDialogStartTrigger", new Class<?>[]{ int.class, boolean.class });
        handleIgnore.setAccessible(true);
        Method resetTemp = SDSHMIListener.class.getDeclaredMethod(
            "resetTempCombiState", new Class<?>[]{ boolean.class });
        resetTemp.setAccessible(true);

        /* 1. CarPlay active + Ukrainian UI (status=7, pttIgnore=true):
         *    NO VC popup (12), NO 3s tempCombiTimer, pttIgnoreActive MUST still become true. */
        tmHandler.updateActiveDeviceState(device(true, TerminalModeDevice.CONN_METHOD_CARPLAY));
        handleIgnore.invoke(listener, new Object[]{ Integer.valueOf(7), Boolean.TRUE });
        check(combiStates.isEmpty(), "CarPlay PTT must not emit stale VC combiState: " + combiStates);
        check(timerRestarts[0] == 0, "CarPlay PTT must not start 3s tempCombiTimer");
        check(Boolean.TRUE.equals(get(listener, "pttIgnoreActive")),
            "pttIgnoreActive must remain true so keyReleased routes to CarPlay Siri");

        /* 2. External SDS blocked (pttBlocked=5) -> stock checkCombiState() MUST still run. */
        put(mgr, "pttBlocked", Byte.valueOf((byte)5));
        handleIgnore.invoke(listener, new Object[]{ Integer.valueOf(12), Boolean.TRUE });
        check(combiStates.size() == 1 && combiStates.get(0).intValue() == 12,
            "blocked external SDS must emit stock combiState=12, got " + combiStates);
        check(timerRestarts[0] == 1, "blocked external SDS must start tempCombiTimer");

        /* 3. While CarPlay Siri owns BAP SDS_State=14, tempCombiTimer expiry (resetTempCombiState)
         *    must cancel the timer, restore internal combiState=prevTemp (6) and tempCombiState=12
         *    so SDSHMIListener does not stay latched at 12, WITHOUT sending 6 to VC over BAP. */
        tmHandler.updateAppStates(new TerminalModeAppState[]{ appState(3, true) });
        combiStates.clear();
        resetTemp.invoke(listener, new Object[]{ Boolean.FALSE });
        check(timerCancels[0] == 1 && !timerRunning[0], "resetTempCombiState must still cancel timer");
        check(combiStates.isEmpty(),
            "resetTempCombiState must not overwrite BAP state 14 while Siri is active: " + combiStates);
        check(((Integer)get(listener, "combiState")).intValue() == 6,
            "resetTempCombiState(false) while Siri active must still restore internal combiState=6, got "
                + get(listener, "combiState"));
        check(((Integer)get(listener, "tempCombiState")).intValue() == 12,
            "resetTempCombiState(false) must restore tempCombiState=12, got "
                + get(listener, "tempCombiState"));

        /* 3b. Similarly, resetTempCombiState(true) (disabler cleared mid-Siri) must reset both
         *     internal tempCombiState and combiState to 6 while leaving BAP SDS_State=14 alone. */
        put(listener, "combiState", Integer.valueOf(12));
        put(listener, "tempCombiState", Integer.valueOf(12));
        resetTemp.invoke(listener, new Object[]{ Boolean.TRUE });
        check(combiStates.isEmpty(),
            "resetTempCombiState(true) must not overwrite BAP state 14 while Siri is active: " + combiStates);
        check(((Integer)get(listener, "combiState")).intValue() == 6,
            "resetTempCombiState(true) while Siri active must set internal combiState=6, got "
                + get(listener, "combiState"));

        /* 4. Once Siri ends, resetTempCombiState(true) restores BAP state 6 normally. */
        tmHandler.updateAppStates(new TerminalModeAppState[]{ appState(3, false) });
        resetTemp.invoke(listener, new Object[]{ Boolean.TRUE });
        check(combiStates.size() == 1 && combiStates.get(0).intValue() == 6,
            "resetTempCombiState(true) after Siri ends must restore state 6, got " + combiStates);

        /* 5. CarPlay inactive + status=7 -> stock checkCombiState() runs normally. */
        tmHandler.updateActiveDeviceState(device(false, TerminalModeDevice.CONN_METHOD_CARPLAY));
        put(mgr, "pttBlocked", Byte.valueOf((byte)0));
        put(listener, "tempCombiState", Integer.valueOf(9));
        combiStates.clear();
        handleIgnore.invoke(listener, new Object[]{ Integer.valueOf(7), Boolean.TRUE });
        check(combiStates.size() == 1 && combiStates.get(0).intValue() == 9,
            "non-CarPlay UI must still display language-unavailable state 9, got " + combiStates);

        /* 6. SDSAdapter.disablePTT RVC-latch regression (EU_MU1329 / US_MU1316 stock bug):
         *    enabling disabler=2 (RVC) sets tempCombiState=12; clearing disabler=2 MUST call
         *    updateSDSCombiState(true, 0) -> resetTempCombiState(true) instead of returning early! */
        SDSAdapter adapter = (SDSAdapter)U.allocateInstance(SDSAdapter.class);
        put(adapter, "lc", LOG);
        put(adapter, "pttDisablers", new HashSet<Object>());
        put(adapter, "appSDSManager", mgr);
        put(adapter, "sdsHMIListener", listener);
        put(adapter, "numberDialingActive", Boolean.TRUE);
        put(listener, "combiState", Integer.valueOf(6));
        put(listener, "tempCombiState", Integer.valueOf(6));
        combiStates.clear();

        adapter.disablePTT(true, false, (byte)2);
        check(((Integer)get(listener, "tempCombiState")).intValue() == 12,
            "RVC enable must set tempCombiState=12");

        adapter.disablePTT(false, false, (byte)2);
        check(((Integer)get(listener, "tempCombiState")).intValue() == 6,
            "RVC disable must clear latched tempCombiState=12 back to 6 (not return early!)");
        check(combiStates.size() == 1 && combiStates.get(0).intValue() == 6,
            "RVC disable must invoke resetTempCombiState(true) -> combiState=6, got " + combiStates);
    }

    private static void testCarPlayShortPressTapTiming() throws Exception {
        final List<String> events = new ArrayList<String>();
        final CarPlaySpeechRequestHandler[] holder = new CarPlaySpeechRequestHandler[1];

        ICarplayDSIController dsi = proxy(ICarplayDSIController.class, (m, a) -> {
            if ("requestSIRIAction".equals(m)) {
                SiriAction act = (SiriAction)a[0];
                if (act == SiriAction.SIRIACTION_PREWARM) events.add("PREWARM");
                else if (act == SiriAction.SIRIACTION_START) events.add("START");
                else if (act == SiriAction.SIRIACTION_STOP) events.add("STOP");
            }
            return null;
        });

        /* Mock stock SDSAppHandler class name check via a small proxy wrapper?
         * CarPlaySpeechRequestHandler checks TM_SDS_HANDLER.equals(s.getClass().getName()),
         * so allocate a real stock SDSAppHandler? No — even simpler: test both direct
         * arming via reflection/state machine AND real long-press vs short-press fallback! */
        IContext ctx = proxy(IContext.class, (m, a) -> {
            if ("getServiceManager".equals(m)) {
                return proxy(IServiceManager.class, (sm, sa) -> null);
            }
            return null;
        });

        CarPlaySpeechRequestHandler speech = new CarPlaySpeechRequestHandler(ctx, dsi);
        holder[0] = speech;

        /* 1. Fallback path when SDSAppHandler not found: immediate START + STOP. */
        speech.cancelPrewarm();
        check(events.size() == 2 && "START".equals(events.get(0)) && "STOP".equals(events.get(1)),
            "cancelPrewarm fallback must emit START then STOP: " + events);

        /* 2. Armed tap-stop (what tapThroughStockLongPress sets before tm.pttLongDetected()):
         *    startSpeechSession() MUST emit START immediately followed by STOP (without waiting
         *    500-700 ms for SPEECH_INPUT postSequence + a queued pttReleasedAfterLongPress). */
        events.clear();
        Method arm = CarPlaySpeechRequestHandler.class.getDeclaredMethod("armTapStop", new Class<?>[0]);
        arm.setAccessible(true);
        arm.invoke(speech, new Object[0]);
        speech.startSpeechSession();
        check(events.size() == 2 && "START".equals(events.get(0)) && "STOP".equals(events.get(1)),
            "armed startSpeechSession must emit immediate START+STOP tap: " + events);

        /* 3. Subsequent real long press: prewarm -> startSpeechSession -> pttReleasedAfterLongPress
         *    must NOT emit STOP during startSpeechSession! */
        events.clear();
        arm.invoke(speech, new Object[0]); /* simulate stale arm from a skipped PTTLongDetected */
        speech.prewarm();
        speech.startSpeechSession();
        check(events.size() == 2 && "PREWARM".equals(events.get(0)) && "START".equals(events.get(1)),
            "prewarm must disarm stale tap-stop so real long press only sends START: " + events);
        speech.pttReleasedAfterLongPress();
        check(events.size() == 3 && "STOP".equals(events.get(2)),
            "long-press release must send STOP: " + events);

        /* 4. Real tapThroughStockLongPress() via stock SDSAppHandler: must enqueue ONLY
         *    PTTLongDetected (never a delayed PTTReleasedAfterLongPress behind DEVA sync). */
        final List<String> queuedCmds = new ArrayList<String>();
        SDSAppHandler sdsApp = (SDSAppHandler)U.allocateInstance(SDSAppHandler.class);
        put(sdsApp, "logger", LOG);
        final de.audi.tghu.command.CommandListManager dummyMgr =
            (de.audi.tghu.command.CommandListManager)U.allocateInstance(
                de.audi.tghu.command.CommandListManager.class);
        put(dummyMgr, "log", LOG);
        final CommandListHelper fakeHelper = new CommandListHelper(dummyMgr) {
            public ConvenientCommandList create() {
                return new ConvenientCommandList(dummyMgr) {
                    public ConvenientCommandList addSingle(de.audi.tghu.command.Command cmd) {
                        queuedCmds.add(cmd.getClass().getName());
                        return this;
                    }
                    public void execute(String name) {
                        queuedCmds.add("EXEC:" + name);
                    }
                };
            }
        };
        IContext sdsAppCtx = proxy(IContext.class, (m, a) -> {
            if ("getCommandListHelper".equals(m)) return fakeHelper;
            if ("getLogger".equals(m)) {
                return proxy(de.audi.app.terminalmode.ITerminalLogger.class, (lm, la) -> LOG);
            }
            if ("getSmartphoneDSIManager".equals(m)) {
                return proxy(de.audi.app.terminalmode.smartphone.IDSISmartphoneManager.class, (dm, da) -> null);
            }
            return null;
        });
        put(sdsApp, "context", sdsAppCtx);

        final ServiceReference fakeRef = proxy(ServiceReference.class, (m, a) -> null);
        IServiceManager sm = proxy(IServiceManager.class, (m, a) -> {
            if ("getServiceReferences".equals(m)) return new ServiceReference[]{ fakeRef };
            if ("getService".equals(m)) return sdsApp;
            return null;
        });
        IContext activeCtx = proxy(IContext.class, (m, a) -> {
            if ("getServiceManager".equals(m)) return sm;
            return null;
        });
        CarPlaySpeechRequestHandler activeSpeech = new CarPlaySpeechRequestHandler(activeCtx, dsi);
        Field activeField = CarPlayApp.class.getDeclaredField("active");
        activeField.setAccessible(true);
        boolean prevActive = activeField.getBoolean(null);
        activeField.setBoolean(null, true);
        try {
            events.clear();
            activeSpeech.cancelPrewarm();
            check(queuedCmds.size() == 2
                    && queuedCmds.get(0).endsWith("SDSAppHandler$PTTLongDetected")
                    && queuedCmds.get(1).contains("PTTLongDetected"),
                "short-press tapThroughStockLongPress must queue ONLY PTTLongDetected (no delayed PTTReleasedAfterLongPress): " + queuedCmds);
            /* When PTTLongDetected runs startSpeechSession(), it immediately emits START+STOP. */
            activeSpeech.startSpeechSession();
            check(events.size() == 2 && "START".equals(events.get(0)) && "STOP".equals(events.get(1)),
                "PTTLongDetected->startSpeechSession must emit immediate START+STOP tap: " + events);
        } finally {
            activeField.setBoolean(null, prevActive);
        }
    }

    private static void testPatchedSdsHmiListenerStatusOverlay() throws Exception {
        final List<Integer> statusValues = new ArrayList<Integer>();
        final int[] swapDisabled = new int[]{ 1 };
        final int[] langDisabled = new int[]{ 0 };
        final int[] sdsReady = new int[]{ 1 };
        final boolean[] throwOn4088 = new boolean[]{ false };
        final int[] timerStarts = new int[1];
        final boolean[] timerRunning = new boolean[1];

        ChoiceModelApp statusChoice = proxy(ChoiceModelApp.class, (m, a) -> {
            if ("setValue".equals(m)) { statusValues.add((Integer)a[0]); }
            return Integer.valueOf(0);
        });
        ChoiceModelApp swapChoice = proxy(ChoiceModelApp.class, (m, a) -> {
            if ("getValue".equals(m)) {
                if (throwOn4088[0]) throw new RuntimeException("boom");
                return Integer.valueOf(swapDisabled[0]);
            }
            return Integer.valueOf(0);
        });
        ChoiceModelApp langChoice = proxy(ChoiceModelApp.class, (m, a) ->
            "getValue".equals(m) ? Integer.valueOf(langDisabled[0]) : Integer.valueOf(0));
        ChoiceModelApp readyChoice = proxy(ChoiceModelApp.class, (m, a) ->
            "getValue".equals(m) ? Integer.valueOf(sdsReady[0]) : Integer.valueOf(0));
        ChoiceModelApp zeroChoice = proxy(ChoiceModelApp.class, (m, a) -> Integer.valueOf(0));
        IHMIServiceApp hmiApp = proxy(IHMIServiceApp.class, (m, a) -> {
            if ("getChoiceModel".equals(m)) {
                int id = ((Integer)a[0]).intValue();
                if (id == 335) return statusChoice;
                if (id == 4088) return swapChoice;
                if (id == 241) return langChoice;
                if (id == 323) return readyChoice;
                return zeroChoice;
            }
            return null;
        });

        Field hmiField = SDSModelAccess.class.getDeclaredField("hmi");
        hmiField.setAccessible(true);
        Object prevHmi = hmiField.get(null);
        hmiField.set(null, hmiApp);

        Field maLcField = SDSModelAccess.class.getDeclaredField("lc");
        maLcField.setAccessible(true);
        Object prevMaLc = maLcField.get(null);
        maLcField.set(null, LOG);

        Field cmdMgrField = de.audi.app.sdsmanager.SDSManagerBaseActivator.class.getDeclaredField(
            "sysCallCmdListManager");
        cmdMgrField.setAccessible(true);
        Object prevCmdMgr = cmdMgrField.get(null);
        de.audi.tghu.command.CommandListManager dummyCmdMgr =
            (de.audi.tghu.command.CommandListManager)U.allocateInstance(
                de.audi.tghu.command.CommandListManager.class);
        put(dummyCmdMgr, "log", LOG);
        cmdMgrField.set(null, dummyCmdMgr);

        de.audi.atip.timer.TimerListener tl = proxy(de.audi.atip.timer.TimerListener.class, (m, a) -> null);
        Timer statusBarTimer = new Timer("testStatusBar", 3000L, true, tl) {
            public boolean isRunning() { return timerRunning[0]; }
            public synchronized void start() { timerStarts[0]++; timerRunning[0] = true; }
            public boolean cancel() { timerRunning[0] = false; return true; }
        };
        Timer tempCombiTimer = new Timer("testTempCombi2", 3000L, true, tl) {
            public boolean isRunning() { return false; }
            public synchronized void restart() { }
            public boolean cancel() { return true; }
        };

        SDSAudioHandler audioHandler = (SDSAudioHandler)U.allocateInstance(SDSAudioHandler.class);
        put(audioHandler, "downlinkStatus", Byte.valueOf((byte)0));

        AppSDSManager mgr = (AppSDSManager)U.allocateInstance(AppSDSManager.class);
        put(mgr, "lc", LOG);
        put(mgr, "pttBlocked", Byte.valueOf((byte)0));
        put(mgr, "sdsKeyListenersMutex", new Object());
        put(mgr, "sdsKeyListeners", new ArrayList<Object>());
        de.audi.app.sdsmanager.dsi.MobileSpeechRecognitionHandler mobileSR =
            (de.audi.app.sdsmanager.dsi.MobileSpeechRecognitionHandler)U.allocateInstance(
                de.audi.app.sdsmanager.dsi.MobileSpeechRecognitionHandler.class);
        put(mobileSR, "mobileSpeechMutex", new Object());
        put(mgr, "mobileSRHandler", mobileSR);

        SDSAdapter adapter = (SDSAdapter)U.allocateInstance(SDSAdapter.class);
        put(adapter, "lc", LOG);
        put(adapter, "pttRunningMutex", new Object());
        put(adapter, "appSDSManager", mgr);
        put(mgr, "sdsAdapter", adapter);

        TerminalModeSDSHandler tmHandler = (TerminalModeSDSHandler)U.allocateInstance(TerminalModeSDSHandler.class);
        put(tmHandler, "lc", LOG);
        put(tmHandler, "combiSdsNotifyLock", new Object());

        IStartupManager startupMgr = proxy(IStartupManager.class, (m, a) -> null);
        IFrameworkAccess fw = proxy(IFrameworkAccess.class, (m, a) -> {
            if ("getStartupMgr".equals(m)) return startupMgr;
            return null;
        });
        CombiBAPServiceSDS combi = proxy(CombiBAPServiceSDS.class, (m, a) -> null);

        SDSHMIListener listener = (SDSHMIListener)U.allocateInstance(SDSHMIListener.class);
        put(listener, "lc", LOG);
        put(listener, "framework", fw);
        put(listener, "sdsManager", mgr);
        put(listener, "sdsAdapter", adapter);
        put(listener, "audioHandler", audioHandler);
        put(listener, "terminalModeSDSHandler", tmHandler);
        put(listener, "statusBarTimer", statusBarTimer);
        put(listener, "tempCombiTimer", tempCombiTimer);
        put(listener, "combiService", combi);
        put(listener, "combiState", Integer.valueOf(6));
        put(listener, "tempCombiState", Integer.valueOf(6));

        Method keyTypedStart = SDSHMIListener.class.getDeclaredMethod(
            "keyTypedSDSStartingButton", new Class<?>[]{ int.class, int.class });
        keyTypedStart.setAccessible(true);
        Method keyTypedPost = SDSHMIListener.class.getDeclaredMethod(
            "keyTypedSDSPostTrainingButton", new Class<?>[0]);
        keyTypedPost.setAccessible(true);

        try {
            /* 1. CarPlay active + SWaP SDS disabled (4088=1) + steering-wheel PTT (1400001),
             *    PTT_LONG (1400002), PTT_DOUBLE (1400003), and PTT_OFF (1400004):
             *    ChoiceModel 335=5 and statusBarTimer MUST be suppressed, while
             *    pttIgnoreActive still becomes true for CarPlay Siri routing. */
            tmHandler.updateActiveDeviceState(device(true, TerminalModeDevice.CONN_METHOD_CARPLAY));
            listener.keyPressed(1400001, 0, 0);
            check(statusValues.isEmpty(), "CarPlay short PTT must suppress ChoiceModel 335=5: " + statusValues);
            check(timerStarts[0] == 0, "CarPlay short PTT must not start statusBarTimer");
            check(Boolean.TRUE.equals(get(listener, "pttIgnoreActive")),
                "CarPlay short PTT with SWaP disabled must still set pttIgnoreActive");
            check(!TerminalModeSDSHandler.isPttStatusSuppressed(),
                "PTT status suppression must unwind after keyPressed");

            put(listener, "pttIgnoreActive", Boolean.FALSE);
            listener.keyPressed(1400002, 0, 0);
            check(statusValues.isEmpty(), "CarPlay long PTT must suppress ChoiceModel 335=5: " + statusValues);
            check(timerStarts[0] == 0, "CarPlay long PTT must not start statusBarTimer");
            check(!TerminalModeSDSHandler.isPttStatusSuppressed(),
                "PTT status suppression must unwind after PTT_LONG");

            put(listener, "pttIgnoreActive", Boolean.FALSE);
            listener.keyPressed(1400003, 0, 0);
            listener.keyPressed(1400004, 0, 0);
            check(statusValues.isEmpty(), "CarPlay PTT_DOUBLE/PTT_OFF must suppress ChoiceModel 335=5: " + statusValues);
            check(timerStarts[0] == 0, "CarPlay PTT_DOUBLE/PTT_OFF must not start statusBarTimer");

            /* 2. CarPlay active vs inactive for APS/OPS (pttBlocked=2, 9 -> 335=6),
             *    Audi drive select (pttBlocked=8 -> 335=10), and waiting for language (335=1). */
            swapDisabled[0] = 0;
            for (byte blocker : new byte[]{ 2, 9, 8 }) {
                put(listener, "pttIgnoreActive", Boolean.FALSE);
                put(mgr, "pttBlocked", Byte.valueOf(blocker));
                listener.keyPressed(1400001, 0, 0);
            }
            put(mgr, "pttBlocked", Byte.valueOf((byte)0));
            put(adapter, "waitingforLanguage", Boolean.TRUE);
            put(listener, "pttIgnoreActive", Boolean.FALSE);
            listener.keyPressed(1400001, 0, 0);
            check(statusValues.isEmpty(),
                "CarPlay PTT with APS/OPS/ADS/waiting-for-language must suppress ChoiceModel 335: " + statusValues);
            check(timerStarts[0] == 0,
                "CarPlay PTT with APS/OPS/ADS/waiting-for-language must not start statusBarTimer");

            /* Inactive CarPlay control proves the same fixture emits 6, 6, 10, 1 when unsuppressed. */
            tmHandler.updateActiveDeviceState(device(false, TerminalModeDevice.CONN_METHOD_CARPLAY));
            put(adapter, "waitingforLanguage", Boolean.FALSE);
            for (byte blocker : new byte[]{ 2, 9, 8 }) {
                timerRunning[0] = false;
                put(listener, "pttIgnoreActive", Boolean.FALSE);
                put(mgr, "pttBlocked", Byte.valueOf(blocker));
                listener.keyPressed(1400001, 0, 0);
            }
            timerRunning[0] = false;
            put(mgr, "pttBlocked", Byte.valueOf((byte)0));
            put(adapter, "waitingforLanguage", Boolean.TRUE);
            put(listener, "pttIgnoreActive", Boolean.FALSE);
            listener.keyPressed(1400001, 0, 0);
            check(statusValues.size() == 4
                    && statusValues.get(0).intValue() == 6
                    && statusValues.get(1).intValue() == 6
                    && statusValues.get(2).intValue() == 10
                    && statusValues.get(3).intValue() == 1,
                "inactive CarPlay control must emit 6, 6, 10, 1, got " + statusValues);
            put(adapter, "waitingforLanguage", Boolean.FALSE);
            statusValues.clear();
            timerStarts[0] = 0;
            timerRunning[0] = false;
            tmHandler.updateActiveDeviceState(device(true, TerminalModeDevice.CONN_METHOD_CARPLAY));

            /* 2b. Android Auto active and unknown key IDs must NOT suppress ChoiceModel 335=5. */
            swapDisabled[0] = 1;
            put(mgr, "pttBlocked", Byte.valueOf((byte)0));
            put(listener, "pttIgnoreActive", Boolean.FALSE);
            listener.keyPressed(1400099, 0, 0);
            check(statusValues.size() == 1 && statusValues.get(0).intValue() == 5,
                "unknown key ID must keep stock ChoiceModel 335=5: " + statusValues);
            statusValues.clear();
            timerRunning[0] = false;
            tmHandler.updateActiveDeviceState(device(true, TerminalModeDevice.CONN_METHOD_CARPLAY + 1));
            put(listener, "pttIgnoreActive", Boolean.FALSE);
            listener.keyPressed(1400001, 0, 0);
            check(statusValues.size() == 1 && statusValues.get(0).intValue() == 5,
                "Android Auto must keep stock ChoiceModel 335=5: " + statusValues);
            statusValues.clear();
            timerStarts[0] = 0;
            timerRunning[0] = false;
            tmHandler.updateActiveDeviceState(device(true, TerminalModeDevice.CONN_METHOD_CARPLAY));

            /* 2c. keyReleased(1400001) with pttIgnoreActive=true and language unavailable (241=1)
             *     or !isSDSAndTTSReady() (323=0): CarPlay suppresses 7/1; inactive CarPlay emits 7/1. */
            swapDisabled[0] = 0;
            langDisabled[0] = 1;
            put(listener, "pttIgnoreActive", Boolean.TRUE);
            put(listener, "pttLongpushActive", Boolean.FALSE);
            listener.keyReleased(1400001, 0, 0);
            langDisabled[0] = 0;
            sdsReady[0] = 0;
            put(listener, "pttIgnoreActive", Boolean.TRUE);
            listener.keyReleased(1400001, 0, 0);
            check(statusValues.isEmpty(),
                "CarPlay keyReleased must suppress language/not-ready ChoiceModel 335 (7/1): " + statusValues);
            tmHandler.updateActiveDeviceState(device(false, TerminalModeDevice.CONN_METHOD_CARPLAY));
            langDisabled[0] = 1;
            put(listener, "pttIgnoreActive", Boolean.TRUE);
            listener.keyReleased(1400001, 0, 0);
            langDisabled[0] = 0;
            sdsReady[0] = 0;
            timerRunning[0] = false;
            put(listener, "pttIgnoreActive", Boolean.TRUE);
            listener.keyReleased(1400001, 0, 0);
            check(statusValues.size() == 2 && statusValues.get(0).intValue() == 7
                    && statusValues.get(1).intValue() == 1,
                "inactive CarPlay keyReleased must emit 7 and 1, got " + statusValues);
            sdsReady[0] = 1;
            statusValues.clear();
            timerStarts[0] = 0;
            timerRunning[0] = false;
            tmHandler.updateActiveDeviceState(device(true, TerminalModeDevice.CONN_METHOD_CARPLAY));

            /* 3. CarPlay active + SWaP disabled + native MMI screen SDS buttons:
             *    stock overlay (335=5) and statusBarTimer MUST still fire. */
            swapDisabled[0] = 1;
            put(mgr, "pttBlocked", Byte.valueOf((byte)0));
            keyTypedStart.invoke(listener, new Object[]{ Integer.valueOf(0), Integer.valueOf(0) });
            check(statusValues.size() == 1 && statusValues.get(0).intValue() == 5,
                "native MMI SDS button must keep ChoiceModel 335=5: " + statusValues);
            check(timerStarts[0] == 1, "native MMI SDS button must start statusBarTimer");

            statusValues.clear();
            timerRunning[0] = false;
            keyTypedPost.invoke(listener, new Object[0]);
            check(statusValues.size() == 1 && statusValues.get(0).intValue() == 5,
                "native MMI post-training button must keep ChoiceModel 335=5: " + statusValues);
            check(timerStarts[0] == 2, "native MMI post-training button must start statusBarTimer");

            /* 4. CarPlay active + external SDS blocked (pttBlocked=5) + steering-wheel PTT:
             *    stock overlay (335=5) MUST still fire. */
            statusValues.clear();
            timerRunning[0] = false;
            put(mgr, "pttBlocked", Byte.valueOf((byte)5));
            listener.keyPressed(1400001, 0, 0);
            check(statusValues.size() == 1 && statusValues.get(0).intValue() == 5,
                "pttBlocked=5 must keep stock ChoiceModel 335=5: " + statusValues);
            check(timerStarts[0] == 3, "pttBlocked=5 must start statusBarTimer");

            /* 5. CarPlay inactive + SWaP disabled + steering-wheel PTT:
             *    stock overlay (335=5) MUST still fire. */
            tmHandler.updateActiveDeviceState(device(false, TerminalModeDevice.CONN_METHOD_CARPLAY));
            statusValues.clear();
            timerRunning[0] = false;
            put(mgr, "pttBlocked", Byte.valueOf((byte)0));
            listener.keyPressed(1400001, 0, 0);
            check(statusValues.size() == 1 && statusValues.get(0).intValue() == 5,
                "inactive CarPlay must keep stock ChoiceModel 335=5: " + statusValues);
            check(timerStarts[0] == 4, "inactive CarPlay must start statusBarTimer");

            /* 6. Exception inside checkPTTConditions() MUST unwind suppression via try/finally. */
            tmHandler.updateActiveDeviceState(device(true, TerminalModeDevice.CONN_METHOD_CARPLAY));
            throwOn4088[0] = true;
            boolean caught = false;
            try {
                listener.keyPressed(1400001, 0, 0);
            } catch (RuntimeException expected) {
                caught = "boom".equals(expected.getMessage());
            }
            check(caught, "expected RuntimeException from checkPTTConditions");
            check(!TerminalModeSDSHandler.isPttStatusSuppressed(),
                "try/finally must clear PTT status suppression on exception");
        } finally {
            throwOn4088[0] = false;
            tmHandler.updateActiveDeviceState(device(false, TerminalModeDevice.CONN_METHOD_CARPLAY));
            hmiField.set(null, prevHmi);
            maLcField.set(null, prevMaLc);
            cmdMgrField.set(null, prevCmdMgr);
        }
    }

    private static void testPatchedVirtualGuiManagerStatusChoice() throws Exception {
        final List<Integer> statusValues = new ArrayList<Integer>();
        final int[] timerRestarts = new int[1];
        final int[] sysConst460 = new int[]{ 0 };

        ChoiceModelApp statusChoice = proxy(ChoiceModelApp.class, (m, a) -> {
            if ("setValue".equals(m)) { statusValues.add((Integer)a[0]); }
            return Integer.valueOf(0);
        });
        ChoiceModelApp initChoice = proxy(ChoiceModelApp.class, (m, a) -> Integer.valueOf(0));
        HMIService hmiSvc = proxy(HMIService.class, (m, a) -> {
            if ("getChoiceModel".equals(m)) {
                int id = ((Integer)a[0]).intValue();
                return id == 335 ? statusChoice : initChoice;
            }
            return null;
        });
        IFrameworkAccess fw = proxy(IFrameworkAccess.class, (m, a) -> {
            if ("getHMIService".equals(m)) return hmiSvc;
            if ("getSysConst".equals(m)) {
                int id = ((Integer)a[0]).intValue();
                if (id == 460) return Integer.valueOf(sysConst460[0]);
                return Integer.valueOf(1); /* TerminalMode coded sysConsts -> true */
            }
            return Boolean.FALSE;
        });

        de.audi.atip.timer.TimerListener tl = proxy(de.audi.atip.timer.TimerListener.class, (m, a) -> null);
        Timer pttTimer = new Timer("testPttTimer", 3000L, true, tl) {
            public synchronized void restart() { timerRestarts[0]++; }
        };

        VirtualGUIManager vgui = (VirtualGUIManager)U.allocateInstance(VirtualGUIManager.class);
        put(vgui, "framework", fw);
        put(vgui, "logGUIManager", LOG);
        put(vgui, "pttTimer", pttTimer);

        TerminalModeSDSHandler tmHandler = (TerminalModeSDSHandler)U.allocateInstance(TerminalModeSDSHandler.class);
        put(tmHandler, "lc", LOG);
        put(tmHandler, "combiSdsNotifyLock", new Object());

        Method usEuMethod = null;
        Method cnMethod = null;
        try {
            usEuMethod = VirtualGUIManager.class.getDeclaredMethod(
                "setSDSStatusChoice", new Class<?>[]{ boolean.class, int.class });
            usEuMethod.setAccessible(true);
        } catch (NoSuchMethodException ignored) {
            cnMethod = VirtualGUIManager.class.getDeclaredMethod(
                "setSDSStatusChoice", new Class<?>[0]);
            cnMethod.setAccessible(true);
        }

        Field activeField = CarPlayApp.class.getDeclaredField("active");
        activeField.setAccessible(true);
        boolean prevActive = activeField.getBoolean(null);
        try {
            /* 1. CarPlay active via CarPlayApp.isActive() (even with TerminalModeSDSHandler
             *    never instantiated, e.g. sysConst(460)==0): short-press PTT release (18)
             *    must NOT set ChoiceModel 335=5 or 335=1 or restart pttTimer. */
            activeField.setBoolean(null, true);
            for (int sc : new int[]{ 0, 1 }) {
                sysConst460[0] = sc;
                if (usEuMethod != null) {
                    put(vgui, "sdsStatusChoiceLongPress", Boolean.TRUE);
                    usEuMethod.invoke(vgui, new Object[]{ Boolean.TRUE, Integer.valueOf(18) });
                    check(Boolean.FALSE.equals(get(vgui, "sdsStatusChoiceLongPress")),
                        "US/EU suppressed release(18) must clear sdsStatusChoiceLongPress");
                    /* Press(23) preserves stock sdsStatusChoiceLongPress=true so a mid-hold
                     * CarPlay disconnect still suppresses the overlay on release(18). */
                    usEuMethod.invoke(vgui, new Object[]{ Boolean.FALSE, Integer.valueOf(23) });
                    check(Boolean.TRUE.equals(get(vgui, "sdsStatusChoiceLongPress")),
                        "US/EU press(23) must preserve sdsStatusChoiceLongPress=true");
                    usEuMethod.invoke(vgui, new Object[]{ Boolean.TRUE, Integer.valueOf(18) });
                    check(Boolean.FALSE.equals(get(vgui, "sdsStatusChoiceLongPress")),
                        "US/EU suppressed release(18) after press(23) must clear flag");
                } else {
                    cnMethod.invoke(vgui, new Object[0]);
                }
            }
            check(statusValues.isEmpty(),
                "active CarPlay must suppress VirtualGUIManager ChoiceModel 335 (5 and 1): " + statusValues);
            check(timerRestarts[0] == 0,
                "active CarPlay must not restart VirtualGUIManager pttTimer");

            /* 1b. US/EU mid-long-press disconnect: press(23) while CarPlay active -> CarPlay
             *     disconnects -> release(18) must still suppress via stock isTerminalModeCoded()
             *     && sdsStatusChoiceLongPress. */
            if (usEuMethod != null) {
                sysConst460[0] = 0;
                activeField.setBoolean(null, true);
                usEuMethod.invoke(vgui, new Object[]{ Boolean.FALSE, Integer.valueOf(23) });
                activeField.setBoolean(null, false);
                usEuMethod.invoke(vgui, new Object[]{ Boolean.TRUE, Integer.valueOf(18) });
                check(statusValues.isEmpty(),
                    "US/EU mid-long-press disconnect must still suppress ChoiceModel 335: " + statusValues);
                check(Boolean.FALSE.equals(get(vgui, "sdsStatusChoiceLongPress")),
                    "US/EU release(18) after mid-hold disconnect must clear sdsStatusChoiceLongPress");
            }

            /* 2. CarPlay active via TerminalModeSDSHandler only (CarPlayApp.active=false)
             *    must still suppress; Android Auto must NOT suppress. */
            activeField.setBoolean(null, false);
            sysConst460[0] = 0;
            tmHandler.updateActiveDeviceState(device(true, TerminalModeDevice.CONN_METHOD_CARPLAY));
            if (usEuMethod != null) {
                usEuMethod.invoke(vgui, new Object[]{ Boolean.TRUE, Integer.valueOf(18) });
            } else {
                cnMethod.invoke(vgui, new Object[0]);
            }
            check(statusValues.isEmpty(),
                "activeCarPlayDevice must suppress VirtualGUIManager ChoiceModel 335: " + statusValues);

            tmHandler.updateActiveDeviceState(device(true, TerminalModeDevice.CONN_METHOD_CARPLAY + 1));
            if (usEuMethod != null) {
                usEuMethod.invoke(vgui, new Object[]{ Boolean.TRUE, Integer.valueOf(18) });
            } else {
                cnMethod.invoke(vgui, new Object[0]);
            }
            check(statusValues.size() == 1 && statusValues.get(0).intValue() == 5,
                "Android Auto must keep stock VirtualGUIManager ChoiceModel 335=5: " + statusValues);
            check(timerRestarts[0] == 1,
                "Android Auto must restart VirtualGUIManager pttTimer");
            tmHandler.updateActiveDeviceState(device(false, TerminalModeDevice.CONN_METHOD_CARPLAY));

            /* 3. CarPlay inactive -> stock behavior preserved (both 335=5 and 335=1). */
            statusValues.clear();
            sysConst460[0] = 0;
            if (usEuMethod != null) {
                usEuMethod.invoke(vgui, new Object[]{ Boolean.TRUE, Integer.valueOf(18) });
            } else {
                cnMethod.invoke(vgui, new Object[0]);
            }
            sysConst460[0] = 1;
            if (usEuMethod != null) {
                usEuMethod.invoke(vgui, new Object[]{ Boolean.TRUE, Integer.valueOf(18) });
            } else {
                cnMethod.invoke(vgui, new Object[0]);
            }
            check(statusValues.size() == 2 && statusValues.get(0).intValue() == 5
                    && statusValues.get(1).intValue() == 1,
                "inactive CarPlay must keep stock VirtualGUIManager ChoiceModel 335=5 and 1: " + statusValues);
            check(timerRestarts[0] == 3,
                "inactive CarPlay must restart VirtualGUIManager pttTimer for both 5 and 1");
        } finally {
            tmHandler.updateActiveDeviceState(device(false, TerminalModeDevice.CONN_METHOD_CARPLAY));
            activeField.setBoolean(null, prevActive);
        }
    }

    private static void testPatchedKeyEventDistributorAndCombiAudioTimer() throws Exception {
        final int[] pttPowerCalls = new int[1];
        final List<Integer> sentMsgs = new ArrayList<Integer>();

        IPowerManager powerMgr = proxy(IPowerManager.class, (m, a) -> {
            if ("keyPTTPressed".equals(m)) pttPowerCalls[0]++;
            return null;
        });
        MsgDistributor msgDist = proxy(MsgDistributor.class, (m, a) -> {
            if ("sendMessage".equals(m)) sentMsgs.add((Integer)a[0]);
            return null;
        });
        IFrameworkAccess fw = proxy(IFrameworkAccess.class, (m, a) -> {
            if ("getPowerMgr".equals(m)) return powerMgr;
            if ("getMsgDistrib".equals(m)) return msgDist;
            return null;
        });

        AbstractKeyEventDistributor dist =
            (AbstractKeyEventDistributor)U.allocateInstance(
                de.audi.kbd.hmi.evo.KeyEventDistributorEvo.class);
        put(dist, "fw", fw);
        Method sendOnPress = AbstractKeyEventDistributor.class.getDeclaredMethod(
            "sendMessagesOnKeyPress", new Class<?>[]{ int.class });
        sendOnPress.setAccessible(true);

        TerminalModeSDSHandler tmHandler = (TerminalModeSDSHandler)U.allocateInstance(TerminalModeSDSHandler.class);
        put(tmHandler, "lc", LOG);
        put(tmHandler, "combiSdsNotifyLock", new Object());

        Field activeField = CarPlayApp.class.getDeclaredField("active");
        activeField.setAccessible(true);
        boolean prevActive = activeField.getBoolean(null);
        try {
            /* 1. CarPlay active (CarPlayApp.isActive()=true): keyCode 18 MUST call
             *    powerMgr.keyPTTPressed() while suppressing msg 58 (MFLKeyHandler +
             *    CombiModuleAudio); keyCode 49 MUST still send msg 59. */
            activeField.setBoolean(null, true);
            sendOnPress.invoke(dist, new Object[]{ Integer.valueOf(18) });
            check(pttPowerCalls[0] == 1, "CarPlay PTT must still wake power manager");
            check(sentMsgs.isEmpty(), "CarPlay PTT must suppress msg 58: " + sentMsgs);
            sendOnPress.invoke(dist, new Object[]{ Integer.valueOf(49) });
            check(sentMsgs.size() == 1 && sentMsgs.get(0).intValue() == 59,
                "keyCode 49 must still send msg 59: " + sentMsgs);

            /* 2. CarPlay inactive and Android Auto active: keyCode 18 MUST send msg 58. */
            sentMsgs.clear();
            activeField.setBoolean(null, false);
            sendOnPress.invoke(dist, new Object[]{ Integer.valueOf(18) });
            check(pttPowerCalls[0] == 2, "inactive CarPlay PTT must call keyPTTPressed");
            check(sentMsgs.size() == 1 && sentMsgs.get(0).intValue() == 58,
                "inactive CarPlay PTT must send msg 58: " + sentMsgs);

            sentMsgs.clear();
            tmHandler.updateActiveDeviceState(device(true, TerminalModeDevice.CONN_METHOD_CARPLAY + 1));
            sendOnPress.invoke(dist, new Object[]{ Integer.valueOf(18) });
            check(sentMsgs.size() == 1 && sentMsgs.get(0).intValue() == 58,
                "Android Auto PTT must send msg 58: " + sentMsgs);
            tmHandler.updateActiveDeviceState(device(false, TerminalModeDevice.CONN_METHOD_CARPLAY));

            /* 3. CombiModuleAudio$1.fireTimer: skip restoring tempSDSStateOldState while
             *    CarPlay Siri owns BAP SDS_State=14, restore normally once Siri ends. */
            final List<Integer> restoredStates = new ArrayList<Integer>();
            CombiModuleAudio audioMod = (CombiModuleAudio)U.allocateInstance(CombiModuleAudio.class);
            TimerListener tl = (TimerListener)U.allocateInstance(
                Class.forName("de.audi.app.combi.bap.app.audio.CombiModuleAudio$1"));
            put(tl, "this$0", audioMod);
            Timer tempTimer = new Timer("tempSDS", 3000L, true, tl);
            AppConnectorSDS fakeConnector = new AppConnectorSDS(audioMod) {
                public void updateSDSState(int state) {
                    restoredStates.add(Integer.valueOf(state));
                }
            };
            put(audioMod, "tempSDSStateTimer", tempTimer);
            put(audioMod, "tempSDSStateOldState", Integer.valueOf(1));
            put(audioMod, "appConnectorSDS", fakeConnector);
            put(audioMod, "logChannel", LOG);

            tmHandler.updateActiveDeviceState(device(true, TerminalModeDevice.CONN_METHOD_CARPLAY));
            tmHandler.updateAppStates(new TerminalModeAppState[]{ appState(3, true) });
            tl.fireTimer(tempTimer);
            check(restoredStates.isEmpty(),
                "CombiModuleAudio$1.fireTimer must not overwrite BAP SDS_State=14 while Siri is active: "
                    + restoredStates);

            tmHandler.updateAppStates(new TerminalModeAppState[]{ appState(3, false) });
            tl.fireTimer(tempTimer);
            check(restoredStates.size() == 1 && restoredStates.get(0).intValue() == 1,
                "CombiModuleAudio$1.fireTimer must restore old SDS state=1 once Siri ends: "
                    + restoredStates);
        } finally {
            tmHandler.updateAppStates(new TerminalModeAppState[]{ appState(3, false) });
            tmHandler.updateActiveDeviceState(device(false, TerminalModeDevice.CONN_METHOD_CARPLAY));
            activeField.setBoolean(null, prevActive);
        }
    }

    public static void main(String[] args) throws Exception {
        testTerminalModePolicy();
        testPatchedSdsHmiListenerAndAdapter();
        testPatchedSdsHmiListenerStatusOverlay();
        testPatchedVirtualGuiManagerStatusChoice();
        testPatchedKeyEventDistributorAndCombiAudioTimer();
        testCarPlayShortPressTapTiming();
        System.out.println("SDSCombiPatchTest: PASS");
    }
}
