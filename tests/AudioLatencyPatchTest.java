import de.audi.app.terminalmode.IContext;
import de.audi.app.terminalmode.ITerminalLogger;
import de.audi.app.terminalmode.SmartphoneManager;
import de.audi.app.terminalmode.audio.AudioManager;
import de.audi.app.terminalmode.audio.IAudioManager;
import de.audi.app.terminalmode.audio.TMAudioConnection;
import de.audi.app.terminalmode.device.TMDevice;
import de.audi.app.terminalmode.device.TMDeviceID;
import de.audi.app.terminalmode.statemachine.commands.RequestAudioConnection;
import de.audi.app.terminalmode.statemachine.commands.RequestAudioConnectionWithoutSync;
import de.audi.atip.log.LogChannel;
import de.audi.atip.utils.reactive.properties.Property;
import de.audi.tghu.command.Command;
import de.audi.tghu.command.CommandList;
import de.audi.tghu.command.CommandListManager;
import sun.misc.Unsafe;
import java.lang.reflect.Field;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.List;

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

        /* CarPlay: SPEECH (152) and ANNOUNCEMENT (154) must be non-blocking
         * WithoutSync; SPEECH_INPUT (153) must remain blocking RequestAudioConnection
         * so mic route 26->23 connects before ModeChanged ACK. */
        Command cmdSpeech = mgr.createAudioConnectionRequest(TMAudioConnection.SPEECH, false);
        check(cmdSpeech instanceof RequestAudioConnectionWithoutSync,
            "Expected RequestAudioConnectionWithoutSync for CarPlay SPEECH, got " + cmdSpeech.getClass());

        Command cmdAnnouncement = mgr.createAudioConnectionRequest(TMAudioConnection.ANNOUNCEMENT, false);
        check(cmdAnnouncement instanceof RequestAudioConnectionWithoutSync,
            "Expected RequestAudioConnectionWithoutSync for CarPlay ANNOUNCEMENT");

        Command cmdSpeechIn = mgr.createAudioConnectionRequest(TMAudioConnection.SPEECH_INPUT, false);
        check(cmdSpeechIn instanceof RequestAudioConnection,
            "Expected synced RequestAudioConnection for CarPlay SPEECH_INPUT");
        check(((RequestAudioConnection)cmdSpeechIn).getTimeout() == RequestAudioConnection.CARPLAY_TIMEOUT,
            "Unexpected timeout for CarPlay SPEECH_INPUT");

        Command cmdMedia = mgr.createAudioConnectionRequest(TMAudioConnection.MEDIA, true);
        check(cmdMedia instanceof RequestAudioConnection,
            "Expected synced RequestAudioConnection for CarPlay MEDIA");

        Command cmdPhone = mgr.createAudioConnectionRequest(TMAudioConnection.PHONE, false);
        check(cmdPhone instanceof RequestAudioConnection,
            "Expected synced RequestAudioConnection for CarPlay PHONE");

        /* Executing CarPlay SPEECH RequestAudioConnectionWithoutSync must issue
         * requestAudio(SPEECH, false) AND complete its CommandList step immediately. */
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
        check(requested.size() == 1 && requested.get(0).equals(TMAudioConnection.SPEECH + ":false"),
            "Unexpected requestAudio call: " + requested);
        check(finishedCount[0] == 1,
            "Expected commandFinished immediately for SPEECH WithoutSync, got " + finishedCount[0]);

        /* Android Auto branch must remain completely stock. */
        active[0] = new TMDevice(new TMDeviceID("test-aa", SmartphoneManager.SmartphoneType.ANDROIDAUTO2));
        Command aaSpeech = mgr.createAudioConnectionRequest(TMAudioConnection.SPEECH, false);
        check(!(aaSpeech instanceof RequestAudioConnectionWithoutSync) && !(aaSpeech instanceof RequestAudioConnection),
            "Expected stock AudioManager$14 for AA SPEECH, got " + aaSpeech.getClass());
        Command aaSpeechIn = mgr.createAudioConnectionRequest(TMAudioConnection.SPEECH_INPUT, false);
        check(aaSpeechIn instanceof RequestAudioConnection
            && ((RequestAudioConnection)aaSpeechIn).getTimeout() == RequestAudioConnection.ANDROID_AUTO_TIMEOUT,
            "Unexpected AA SPEECH_INPUT command/timeout");

        System.out.println("AudioLatencyPatchTest: PASS");
    }
}
