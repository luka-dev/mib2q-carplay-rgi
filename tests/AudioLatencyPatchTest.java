import com.luka.carplay.core.CarPlayAudioFocusPolicy;
import com.luka.carplay.core.CarPlayLastSource;
import de.audi.app.terminalmode.IContext;
import de.audi.app.terminalmode.ITerminalLogger;
import de.audi.app.terminalmode.SmartphoneManager;
import de.audi.app.terminalmode.actionproxy.IActionProxyListener;
import de.audi.app.terminalmode.audio.AudioManager;
import de.audi.app.terminalmode.audio.IAudioManager;
import de.audi.app.terminalmode.audio.TMAudioConnection;
import de.audi.app.terminalmode.device.IDeviceManager;
import de.audi.app.terminalmode.device.TMDevice;
import de.audi.app.terminalmode.device.TMDeviceID;
import de.audi.app.terminalmode.diagnosis.IDiagnosisManager;
import de.audi.app.terminalmode.osgi.IServiceManager;
import de.audi.app.terminalmode.osgi.IServiceTracker;
import de.audi.app.terminalmode.statemachine.IRequestor;
import de.audi.app.terminalmode.statemachine.StateHandlerImpl;
import de.audi.app.terminalmode.statemachine.TMState;
import de.audi.app.terminalmode.statemachine.commands.RequestAudioConnection;
import de.audi.app.terminalmode.statemachine.commands.RequestAudioConnectionWithoutSync;
import de.audi.atip.audio.IAudioFocusManager;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.modelaccess.ChoiceModelApp;
import de.audi.atip.log.LogChannel;
import de.audi.atip.start.ILastmodeHandler;
import de.audi.atip.storage.IStorageAccess;
import de.audi.atip.utils.dispatching.IDispatcher;
import de.audi.atip.utils.reactive.properties.Property;
import de.esolutions.fw.util.commons.job.DispatcherBase;
import de.esolutions.fw.util.commons.job.Job;
import de.audi.tghu.command.Command;
import de.audi.tghu.command.CommandList;
import de.audi.tghu.command.CommandListManager;
import de.audi.tghu.storage.FlushValuesDict;
import org.osgi.framework.ServiceReference;
import org.osgi.framework.ServiceRegistration;
import org.osgi.util.tracker.ServiceTrackerCustomizer;
import sun.misc.Unsafe;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/** Exercises the patched stock AudioManager.createAudioConnectionRequest
 * across US/EU/CN stock JARs. */
public final class AudioLatencyPatchTest {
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

    public static void main(String[] args) throws Exception {
        final TMDevice[] active = new TMDevice[]{
            new TMDevice(new TMDeviceID("test-carplay", SmartphoneManager.SmartphoneType.CARPLAY))
        };
        final List<String> requested = new ArrayList<>();
        final IAudioManager stubAudioMgr = proxy(IAudioManager.class, (n, a) -> {
            if (n.equals("requestAudio")) {
                requested.add(a[0].toString() + ":" + a[1]);
                return null;
            }
            return null;
        });
        final ITerminalLogger logger = proxy(ITerminalLogger.class, (n, a) -> LOG);
        final IContext context = proxy(IContext.class, (n, a) -> {
            if (n.equals("getLogger")) return logger;
            if (n.equals("getAudioManager")) return stubAudioMgr;
            return null;
        });
        final Property activeDeviceProp = proxy(Property.class, (n, a) -> {
            if (n.equals("get")) return active[0];
            return null;
        });

        AudioManager mgr = (AudioManager)U.allocateInstance(AudioManager.class);
        put(mgr, "activeDevice", activeDeviceProp);
        put(mgr, "context", context);
        put(mgr, "logger", LOG);

        /* CarPlay: SPEECH (152), PHONE (151), and ANNOUNCEMENT (154) must be non-blocking
         * WithoutSync; SPEECH_INPUT (153) and PHONE_INPUT (163) must remain blocking
         * RequestAudioConnection so mic route 26->23 connects before ModeChanged ACK. */
        Command cmdSpeech = mgr.createAudioConnectionRequest(TMAudioConnection.SPEECH, false);
        check(cmdSpeech instanceof RequestAudioConnectionWithoutSync,
            "Expected RequestAudioConnectionWithoutSync for CarPlay SPEECH, got " + cmdSpeech.getClass());

        Command cmdPhone = mgr.createAudioConnectionRequest(TMAudioConnection.PHONE, false);
        check(cmdPhone instanceof RequestAudioConnectionWithoutSync,
            "Expected RequestAudioConnectionWithoutSync for CarPlay PHONE, got " + cmdPhone.getClass());

        Command cmdAnnouncement = mgr.createAudioConnectionRequest(TMAudioConnection.ANNOUNCEMENT, false);
        check(cmdAnnouncement instanceof RequestAudioConnectionWithoutSync,
            "Expected RequestAudioConnectionWithoutSync for CarPlay ANNOUNCEMENT");

        Command cmdSpeechIn = mgr.createAudioConnectionRequest(TMAudioConnection.SPEECH_INPUT, false);
        check(cmdSpeechIn instanceof RequestAudioConnection,
            "Expected synced RequestAudioConnection for CarPlay SPEECH_INPUT");
        check(((RequestAudioConnection)cmdSpeechIn).getTimeout() == RequestAudioConnection.CARPLAY_TIMEOUT,
            "Unexpected timeout for CarPlay SPEECH_INPUT");

        Command cmdPhoneIn = mgr.createAudioConnectionRequest(TMAudioConnection.PHONE_INPUT, false);
        check(cmdPhoneIn instanceof RequestAudioConnection,
            "Expected synced RequestAudioConnection for CarPlay PHONE_INPUT");
        check(((RequestAudioConnection)cmdPhoneIn).getTimeout() == RequestAudioConnection.CARPLAY_TIMEOUT,
            "Unexpected timeout for CarPlay PHONE_INPUT");

        Command cmdMedia = mgr.createAudioConnectionRequest(TMAudioConnection.MEDIA, true);
        check(cmdMedia instanceof RequestAudioConnection,
            "Expected synced RequestAudioConnection for CarPlay MEDIA");

        /* Executing CarPlay SPEECH/PHONE RequestAudioConnectionWithoutSync must issue
         * requestAudio(*, false) AND complete its CommandList step immediately. */
        final int[] finishedCount = new int[]{0};
        CommandListManager clm = (CommandListManager)U.allocateInstance(CommandListManager.class);
        CommandList list = new CommandList(clm) {
            @Override
            public void commandFinished() {
                finishedCount[0]++;
            }
        };
        cmdSpeech.setCommandList(list);
        cmdSpeech.execute();
        cmdPhone.setCommandList(list);
        cmdPhone.execute();
        check(requested.size() == 2
                && requested.get(0).equals(TMAudioConnection.SPEECH + ":false")
                && requested.get(1).equals(TMAudioConnection.PHONE + ":false"),
            "Unexpected requestAudio call sequence: " + requested);
        check(finishedCount[0] == 2,
            "Expected commandFinished immediately for SPEECH & PHONE WithoutSync, got " + finishedCount[0]);

        /* Patched StateHandlerImpl$4 must dispatch PHONE (WithoutSync) before PHONE_INPUT
         * (synced) so output and mic route 26->23 start concurrently on incoming/outgoing calls. */
        final List<TMAudioConnection> sh4Order = new ArrayList<>();
        final IAudioManager sh4AudioMgr = proxy(IAudioManager.class, (n, a) -> {
            if (n.equals("createAudioConnectionRequest")) {
                TMAudioConnection conn = (TMAudioConnection)a[0];
                sh4Order.add(conn);
                return mgr.createAudioConnectionRequest(conn, ((Boolean)a[1]).booleanValue());
            }
            return null;
        });
        StateHandlerImpl stateHandler = (StateHandlerImpl)U.allocateInstance(StateHandlerImpl.class);
        put(stateHandler, "logger", LOG);
        put(stateHandler, "audioManager", sh4AudioMgr);
        CommandList phoneCmdList = new CommandList(clm);
        Class<?> sh4Class = Class.forName("de.audi.app.terminalmode.statemachine.StateHandlerImpl$4");
        Constructor<?> sh4Ctor = sh4Class.getDeclaredConstructor(StateHandlerImpl.class);
        sh4Ctor.setAccessible(true);
        Object sh4 = sh4Ctor.newInstance(stateHandler);
        Method sh4Exec = sh4Class.getDeclaredMethod(
            "execute", CommandList.class, TMState.class, IRequestor.class, long.class);
        sh4Exec.setAccessible(true);
        sh4Exec.invoke(sh4, phoneCmdList, null, null, 0L);
        List<?> queued = new ArrayList<>(phoneCmdList.getCommands());
        check(sh4Order.size() == 2
                && sh4Order.get(0) == TMAudioConnection.PHONE
                && sh4Order.get(1) == TMAudioConnection.PHONE_INPUT,
            "Expected StateHandlerImpl$4 to request PHONE then PHONE_INPUT, got " + sh4Order);
        check(queued.size() == 2
                && queued.get(0) instanceof RequestAudioConnectionWithoutSync
                && queued.get(1) instanceof RequestAudioConnection,
            "Expected StateHandlerImpl$4 to queue WithoutSync then synced Command, got " + queued);

        /* Android Auto branch must remain completely stock. */
        active[0] = new TMDevice(new TMDeviceID("test-aa", SmartphoneManager.SmartphoneType.ANDROIDAUTO2));
        Command aaSpeech = mgr.createAudioConnectionRequest(TMAudioConnection.SPEECH, false);
        check(!(aaSpeech instanceof RequestAudioConnectionWithoutSync) && !(aaSpeech instanceof RequestAudioConnection),
            "Expected stock AudioManager$14 for AA SPEECH, got " + aaSpeech.getClass());
        Command aaSpeechIn = mgr.createAudioConnectionRequest(TMAudioConnection.SPEECH_INPUT, false);
        check(aaSpeechIn instanceof RequestAudioConnection
            && ((RequestAudioConnection)aaSpeechIn).getTimeout() == RequestAudioConnection.ANDROID_AUTO_TIMEOUT,
            "Unexpected AA SPEECH_INPUT command/timeout");
        Command aaPhone = mgr.createAudioConnectionRequest(TMAudioConnection.PHONE, false);
        check(aaPhone instanceof RequestAudioConnection
            && ((RequestAudioConnection)aaPhone).getTimeout() == RequestAudioConnection.ANDROID_AUTO_TIMEOUT,
            "Unexpected AA PHONE command/timeout");
        Command aaPhoneIn = mgr.createAudioConnectionRequest(TMAudioConnection.PHONE_INPUT, false);
        check(aaPhoneIn instanceof RequestAudioConnection
            && ((RequestAudioConnection)aaPhoneIn).getTimeout() == RequestAudioConnection.ANDROID_AUTO_TIMEOUT,
            "Unexpected AA PHONE_INPUT command/timeout");

        /* Exercise ASM-patched AudioManager.init/deinit, AudioManager$3.addingService, and
         * AudioManager$AudioFocusClient$1.run with CarPlayAudioFocusPolicy. */
        testColdBootAndFocusPersistence();

        System.out.println("AudioLatencyPatchTest: PASS");
    }

    private static void testColdBootAndFocusPersistence() throws Exception {
        CarPlayAudioFocusPolicy.resetForTest();
        final Map<String, Integer> storageMap = new HashMap<>();
        final int[] lastmodeAudio = new int[]{1};
        final int[] triggeredFirst = new int[]{0};
        final List<Integer> focusApps = new ArrayList<>();
        final List<Runnable> delayedTasks = new ArrayList<>();
        final List<Long> delayedMs = new ArrayList<>();

        final IStorageAccess storage = proxy(IStorageAccess.class, (n, a) -> {
            String key = a[0] + ":" + a[1];
            if ("getInt".equals(n)) {
                Integer v = storageMap.get(key);
                return v != null ? v : (Integer)a[2];
            }
            if ("setInt".equals(n)) {
                storageMap.put(key, (Integer)a[2]);
            }
            return null;
        });
        final ILastmodeHandler lastmode = proxy(ILastmodeHandler.class, (n, a) -> {
            if ("getLastmodeAudio".equals(n)) return Integer.valueOf(lastmodeAudio[0]);
            if ("triggerFirstAudio".equals(n)) { triggeredFirst[0]++; return null; }
            if ("setActiveAudioApp".equals(n)) { focusApps.add((Integer)a[1]); return null; }
            return null;
        });
        final IFrameworkAccess framework = proxy(IFrameworkAccess.class, (n, a) -> {
            if ("getStorageMgr".equals(n)) return storage;
            if ("getLastmodeHandler".equals(n)) return lastmode;
            return null;
        });
        final ITerminalLogger termLogger = proxy(ITerminalLogger.class, (n, a) -> LOG);
        final ChoiceModelApp choice = proxy(ChoiceModelApp.class, (n, a) -> Integer.valueOf(0));
        final IDeviceManager devMgr = proxy(IDeviceManager.class, (n, a) -> null);
        final IDiagnosisManager diagMgr = proxy(IDiagnosisManager.class, (n, a) -> null);
        final IDispatcher dispatcher = proxy(IDispatcher.class, (n, a) -> {
            if ("execute".equals(n) && a != null) {
                if (a.length == 1) {
                    ((Runnable)a[0]).run();
                } else if (a.length == 2) {
                    delayedTasks.add((Runnable)a[0]);
                    delayedMs.add((Long)a[1]);
                }
            }
            return null;
        });
        final DispatcherBase ctxDispatcher = new DispatcherBase(null, null, null, null) {
            public Job execute(Object job) {
                ((Runnable)job).run();
                return null;
            }
            public Job execute(Object job, long delay) {
                delayedTasks.add((Runnable)job);
                delayedMs.add(Long.valueOf(delay));
                return null;
            }
        };
        final IContext fullCtx = proxy(IContext.class, (n, a) -> {
            if ("getLogger".equals(n)) return termLogger;
            if ("getFramework".equals(n)) return framework;
            if ("getChoiceModel".equals(n)) return choice;
            if ("getDeviceManager".equals(n)) return devMgr;
            if ("getDiagnosisManager".equals(n)) return diagMgr;
            if ("getTerminalId".equals(n)) return Integer.valueOf(0);
            if ("getDispatcher".equals(n)) return ctxDispatcher;
            return null;
        });

        final ServiceReference dummyRef = proxy(ServiceReference.class, (n, a) -> null);
        final ServiceTrackerCustomizer[] focusCustomizer = new ServiceTrackerCustomizer[1];
        final ServiceRegistration dummyReg = proxy(ServiceRegistration.class, (n, a) -> null);
        final IServiceManager svcMgr = proxy(IServiceManager.class, (n, a) -> {
            if ("createServiceTracker".equals(n)) {
                final Class<?> cls = (Class<?>)a[0];
                final ServiceTrackerCustomizer cust = (ServiceTrackerCustomizer)a[1];
                if (cls == IAudioFocusManager.class) focusCustomizer[0] = cust;
                return proxy(IServiceTracker.class, (tn, ta) -> {
                    if ("open".equals(tn) && cls == IAudioFocusManager.class) {
                        cust.addingService(dummyRef);
                    }
                    return null;
                });
            }
            if ("getService".equals(n)) return lastmode;
            if ("registerService".equals(n)) return dummyReg;
            return null;
        });

        /* Fresh boot without prior CarPlay audio: no boot focus claim, no triggerFirstAudio. */
        AudioManager bootMgr = new AudioManager(fullCtx, dispatcher, svcMgr);
        bootMgr.init();
        check(focusApps.isEmpty(), "fresh boot must not hijack Tuner audio focus");
        check(triggeredFirst[0] == 0, "fresh boot with LastmodeAudio=1 must not trigger CarPlay first audio");
        boolean flushRegistered = false;
        for (int[] pair : FlushValuesDict.values) {
            if (pair[0] == CarPlayAudioFocusPolicy.STORAGE_NAMESPACE
                    && pair[1] == CarPlayAudioFocusPolicy.KEY_LAST_AUDIO_CARPLAY) {
                flushRegistered = true;
            }
        }
        check(flushRegistered, "KEY_LAST_AUDIO_CARPLAY must be registered in FlushValuesDict");

        /* Build AudioFocusClient$1 runner via AudioManager's registered AudioFocusClient. */
        Field afcField = AudioManager.class.getDeclaredField("audioFocusModel");
        Class<?> afcClass = Class.forName("de.audi.app.terminalmode.audio.AudioManager$AudioFocusClient");
        Constructor<?> afcCtor = afcClass.getDeclaredConstructor(AudioManager.class);
        afcCtor.setAccessible(true);
        Object afc = afcCtor.newInstance(bootMgr);
        Method updateFocus = afcClass.getMethod("updateAudioFocus", int.class, int.class);
        updateFocus.setAccessible(true);

        /* Focus 48 activates -> persists 1009/1017 = 1. */
        updateFocus.invoke(afc, Integer.valueOf(0), Integer.valueOf(48));
        String storeKey = CarPlayAudioFocusPolicy.STORAGE_NAMESPACE + ":" + CarPlayAudioFocusPolicy.KEY_LAST_AUDIO_CARPLAY;
        check(Integer.valueOf(1).equals(storageMap.get(storeKey)),
            "focus 48 must persist lastAudioCarPlay=1");
        bootMgr.deinit();

        /* Cold boot when persistent flag == 1 (even if LastmodeAudio restored 1): must claim 48! */
        AudioManager carplayBootMgr = new AudioManager(fullCtx, dispatcher, svcMgr);
        carplayBootMgr.init();
        check(focusApps.size() == 1 && focusApps.get(0).intValue() == 48,
            "cold boot with lastAudioCarPlay=1 must immediately claim focus 48");
        /* Stale LastmodeHandler$2 callback appId=1 while 48 ack is in-flight must NOT wipe flag. */
        Object afc2 = afcCtor.newInstance(carplayBootMgr);
        updateFocus.invoke(afc2, Integer.valueOf(0), Integer.valueOf(1));
        check(Integer.valueOf(1).equals(storageMap.get(storeKey)),
            "stale initial Tuner callback before 48 ack cleared persisted CarPlay flag");
        /* Settlement with 48, followed later by explicit Radio press (appId=1), clears flag to 0. */
        updateFocus.invoke(afc2, Integer.valueOf(0), Integer.valueOf(48));
        updateFocus.invoke(afc2, Integer.valueOf(0), Integer.valueOf(1));
        check(Integer.valueOf(0).equals(storageMap.get(storeKey)),
            "explicit manual switch to Radio must clear lastAudioCarPlay=0");
        carplayBootMgr.deinit();

        /* Cold boot when LastmodeHandler.getLastmodeAudio(0) == 48: must call triggerFirstAudio(0). */
        focusApps.clear();
        triggeredFirst[0] = 0;
        lastmodeAudio[0] = 48;
        AudioManager lm48Mgr = new AudioManager(fullCtx, dispatcher, svcMgr);
        lm48Mgr.init();
        check(triggeredFirst[0] == 1 && focusApps.size() == 1 && focusApps.get(0).intValue() == 48,
            "LastmodeAudio=48 cold boot must call triggerFirstAudio and claim 48");
        lm48Mgr.deinit();
        lastmodeAudio[0] = 1;

        /* Disconnect release vs ignition-off: the MMI's fallback counts after 5 min of listening. */
        AudioManager discMgr = new AudioManager(fullCtx, dispatcher, svcMgr);
        discMgr.init();
        Object afc3 = afcCtor.newInstance(discMgr);
        updateFocus.invoke(afc3, Integer.valueOf(0), Integer.valueOf(48));
        check(Integer.valueOf(1).equals(storageMap.get(storeKey)), "expected flag 1 before disconnect test");
        delayedTasks.clear();
        delayedMs.clear();
        CarPlayAudioFocusPolicy.onDisconnectRelease(fullCtx);
        updateFocus.invoke(afc3, Integer.valueOf(0), Integer.valueOf(1));
        check(Integer.valueOf(1).equals(storageMap.get(storeKey)),
            "disconnect release must not synchronously clear persisted flag ");
        check(delayedTasks.size() == 1 && delayedMs.get(0).longValue() == 5000L,
            "disconnect release must schedule 5000ms delayed clear");
        /* A phone that left the parked car: nothing is cleared for 5 minutes. */
        for (int i = 1; i < 60; i++) delayedTasks.remove(0).run();
        check(Integer.valueOf(1).equals(storageMap.get(storeKey)), "the fallback counted too early");
        check(CarPlayLastSource.audio(1) == 48 && CarPlayLastSource.app(1) == 43, "CarPlay must stay the stored source");
        delayedTasks.remove(0).run();
        check(Integer.valueOf(0).equals(storageMap.get(storeKey)), "a source heard for 5 minutes is the last one");
        check(CarPlayLastSource.audio(1) == 1 && CarPlayLastSource.app(1) == 1, "and is what the MMI stores");
        check(delayedTasks.isEmpty(), "the timer must end");
        /* The driver takes another source after the fallback, or presses its key. */
        for (int way = 0; way < 2; way++) {
            updateFocus.invoke(afc3, Integer.valueOf(0), Integer.valueOf(48));
            CarPlayAudioFocusPolicy.onDisconnectRelease(fullCtx);
            updateFocus.invoke(afc3, Integer.valueOf(0), Integer.valueOf(2));
            updateFocus.invoke(afc3, Integer.valueOf(0), Integer.valueOf(2));
            check(Integer.valueOf(1).equals(storageMap.get(storeKey)), "the fallback is no choice");
            if (way == 0) updateFocus.invoke(afc3, Integer.valueOf(0), Integer.valueOf(1));
            else com.luka.carplay.core.CarPlayAutoPlay.noteCarSourceKey();
            check(Integer.valueOf(0).equals(storageMap.get(storeKey)), "the driver's choice counts at once, way " + way);
            delayedTasks.remove(0).run();
            check(delayedTasks.isEmpty(), "no timer after a choice");
        }
        /* If deinit (shutdown) ran before the timer fires, flag remains 1. */
        updateFocus.invoke(afc3, Integer.valueOf(0), Integer.valueOf(48));
        CarPlayAudioFocusPolicy.onDisconnectRelease(fullCtx);
        discMgr.deinit();
        delayedTasks.remove(0).run();
        check(Integer.valueOf(1).equals(storageMap.get(storeKey)),
            "deinit/shutdown must cancel pending disconnect clear so next boot stays silent");
        CarPlayAudioFocusPolicy.resetForTest();
    }
}
