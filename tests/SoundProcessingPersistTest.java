import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.tone.SoundControlUi;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.HMIService;
import de.audi.atip.hmi.event.EventDispatcher;
import de.audi.atip.hmi.event.RunnableEvent;
import de.audi.atip.hmi.model.AbstractModelBank;
import de.audi.atip.hmi.model.ChoiceListener;
import de.audi.atip.hmi.model.ChoiceModel;
import de.audi.atip.log.LogChannel;
import de.audi.atip.log.LogChannelFactory;
import de.audi.atip.storage.IStorageAccess;
import de.esolutions.hmi.widgets.audi.base.AbstractWidget;
import java.lang.reflect.*;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/** "Sound processing" off must survive a power cycle: the amplifier forgets it and the stock tone app
 * keeps no copy.  The shipping models, a recording stand-in for the stock listener (which sends the
 * command to the amplifier), and a map for the HMI persistence. */
public final class SoundProcessingPersistTest {
    static final List<RunnableEvent> events = new ArrayList<RunnableEvent>();
    static final List<Integer> sent = new ArrayList<Integer>();
    static final Map<Integer, Integer> store = new HashMap<Integer, Integer>();
    static boolean onHmiThread;
    static int checks;
    static final LogChannel LOG = new LogChannel() {
        public void log(int a,String b,Object c,Object d,Object e,Object f,long g,long h,long i,int j,Throwable k) {}
        public void log(int a,int b,Object c,Object d,Object e,Object f,long g,long h,long i,int j,Throwable k) {}
    };
    static void check(boolean b, String message) { checks++; if (!b) throw new AssertionError(message); }
    @SuppressWarnings("unchecked")
    static <T> T proxy(Class<T> c, InvocationHandler h) {
        return (T) Proxy.newProxyInstance(c.getClassLoader(), new Class[]{c}, h);
    }
    static void drain() {
        onHmiThread = true;
        try { while (!events.isEmpty()) events.remove(0).dispatch(); }
        finally { onHmiThread = false; }
    }
    public static void main(String[] args) throws Exception {
        EventDispatcher dispatcher = proxy(EventDispatcher.class, (o, m, a) -> {
            if (m.getName().equals("isDispatchThread")) return onHmiThread;
            if (m.getName().equals("postEvent")) { events.add((RunnableEvent) a[0]); return null; }
            throw new AssertionError(m.getName());
        });
        HMIService hmi = proxy(HMIService.class, (o, m, a) -> {
            if (m.getName().equals("getEventDispatcher")) return dispatcher;
            if (m.getName().equals("getModel")) return null;
            throw new AssertionError(m.getName());
        });
        IStorageAccess storage = proxy(IStorageAccess.class, (o, m, a) -> {
            if (m.getName().equals("getInt")) { Integer v = store.get((Integer) a[1]); return v != null ? v : a[2]; }
            if (m.getName().equals("setInt")) { store.put((Integer) a[1], (Integer) a[2]); return m.getReturnType() == boolean.class ? Boolean.TRUE : null; }
            throw new AssertionError(m.getName());
        });
        IFrameworkAccess framework = proxy(IFrameworkAccess.class, (o, m, a) -> {
            if (m.getName().equals("getLogChannel")) return LOG;
            if (m.getName().equals("getHMIService")) return hmi;
            if (m.getName().equals("getStorageMgr")) return storage;
            if (m.getName().equals("getLanguageMgr")) return proxy(de.audi.atip.i18n.ILanguageManager.class, (x, method, args2) ->
                new de.audi.atip.i18n.Language(-1, "en_US", "en", "English", 0, java.util.Locale.US));
            if (m.getReturnType() == int.class) return 1;
            if (m.getReturnType() == boolean.class) return false;
            return null;
        });
        AbstractWidget.setFrameworkAccess(framework);
        AbstractModelBank.initLogging(proxy(LogChannelFactory.class, (o, m, a) -> LOG));
        Field fw = CarPlaySettingsUi.class.getDeclaredField("fw"); fw.setAccessible(true); fw.set(null, framework);
        SoundControlUi.newFactory(framework);

        final int KEY = 1008;
        store.put(KEY, 0);                                   /* the owner had switched it off before the reboot */
        check(CarPlaySettingsUi.storedSoundProcessing() == 0, "stored value not read");

        Object bank = SoundControlUi.newBank();
        Method create = bank.getClass().getDeclaredMethod("createModel", new Class[]{int.class});
        create.setAccessible(true);
        create.invoke(bank, SoundControlUi.MODEL_SURROUND % 100000);
        Field mf = SoundControlUi.class.getDeclaredField("surroundModel"); mf.setAccessible(true);
        ChoiceModel surround = (ChoiceModel) mf.get(null);
        surround.setChoiceListener(proxy(ChoiceListener.class, (o, m, a) -> {   /* the stock SurroundRange: sends the command */
            if (m.getName().equals("itemSelected")) sent.add((Integer) a[1]);
            return null;
        }));
        drain();
        check(sent.isEmpty() && surround.getValue() == 1, "restored before the amplifier was known");

        SoundControlUi.updateAmplifier(3);                    /* an internal amplifier: nothing to restore */
        drain();
        check(sent.isEmpty(), "restored on an internal amplifier");

        SoundControlUi.updateAmplifier(4);                    /* the external amplifier reports in */
        drain();
        check(sent.size() == 1 && sent.get(0) == 0 && surround.getValue() == 0, "off not restored at startup: " + sent);
        check(store.get(KEY) == 0, "restore changed the stored value");

        surround.setValue(1); drain();                        /* the amplifier was not ready and still says on */
        check(sent.size() == 2 && surround.getValue() == 0, "not sent again after a stale report");
        surround.setValue(1); drain();
        check(sent.size() == 3, "second resend missing");
        surround.setValue(1); drain();
        check(sent.size() == 3 && surround.getValue() == 1, "resent without end");

        surround.itemSelected(0, 0); drain();                 /* the owner's own clicks are stored */
        check(sent.size() == 4 && store.get(KEY) == 0, "off not stored");
        surround.itemSelected(1, 0); drain();
        check(sent.size() == 5 && sent.get(4) == 1 && store.get(KEY) == 1, "on not stored");
        surround.setValue(1); drain();
        check(sent.size() == 5, "sent after the owner switched it on");
        SoundControlUi.updateAmplifier(4); drain();
        check(sent.size() == 5, "restored twice");

        // AudioPilot (1000046) must only default to 1 on Bose AudioPilot amps (17/18/19), never on B&O/Burmester.
        create.invoke(bank, SoundControlUi.MODEL_AUDIOPILOT % 100000);
        Field apf = SoundControlUi.class.getDeclaredField("audioPilotModel"); apf.setAccessible(true);
        ChoiceModel apModel = (ChoiceModel) apf.get(null);
        apModel.setValue(0);
        Field vncRecv = SoundControlUi.class.getDeclaredField("vncValueReceived"); vncRecv.setAccessible(true);
        vncRecv.setBoolean(null, false);
        SoundControlUi.updateAmplifier(21); drain();
        check(apModel.getValue() == 0, "AudioPilot must stay 0 on non-Bose amp 21");
        SoundControlUi.updateAmplifier(17); drain();
        check(apModel.getValue() == 1, "AudioPilot must default to 1 on Bose amp 17");

        // ThreeDMode.updateConnectionStatus(13, 2, 0) must be neutralized when savedThreeDMode > 0.
        check(!SoundControlUi.shouldSuppressThreeDResetOnConnect(13), "no suppression when savedThreeDMode <= 0");
        Field tdSaved = SoundControlUi.class.getDeclaredField("savedThreeDMode"); tdSaved.setAccessible(true);
        tdSaved.setInt(null, 2);
        check(SoundControlUi.shouldSuppressThreeDResetOnConnect(13), "suppress slot-13 reset when savedThreeDMode > 0");
        check(!SoundControlUi.shouldSuppressThreeDResetOnConnect(5), "never suppress non-slot-13");

        System.out.println("SoundProcessingPersistTest: PASS (" + checks + " checks; restore at startup, bounded resend, stored clicks)");
    }
}
