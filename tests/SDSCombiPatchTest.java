import com.luka.carplay.core.CarPlayApp;
import de.audi.app.sdsmanager.AppSDSManager;
import de.audi.app.sdsmanager.SDSHMIListener;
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
import de.audi.atip.interapp.ISDSKeyInterceptor;
import de.audi.atip.interapp.combi.bap.audio.CombiBAPServiceSDS;
import de.audi.atip.interapp.terminalmode.TerminalModeAppState;
import de.audi.atip.interapp.terminalmode.TerminalModeDevice;
import de.audi.atip.log.LogChannel;
import de.audi.atip.start.IStartupManager;
import de.audi.atip.timer.Timer;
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
        Field field = obj.getClass().getDeclaredField(name);
        field.setAccessible(true);
        field.set(obj, value);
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

    public static void main(String[] args) throws Exception {
        testTerminalModePolicy();
        testPatchedSdsHmiListenerAndAdapter();
        testCarPlayShortPressTapTiming();
        System.out.println("SDSCombiPatchTest: PASS");
    }
}
