import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.tone.DolbyAtmosIcon;
import com.luka.carplay.tone.EntertainmentDrawerFormatBadge;
import com.luka.carplay.tone.SoundControlUi;
import com.luka.carplay.tone.SoundProcessingProfiles;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.HMIService;
import de.audi.atip.hmi.event.EventDispatcher;
import de.audi.atip.hmi.event.KeyEvent;
import de.audi.atip.hmi.event.RunnableEvent;
import de.audi.atip.hmi.event.WheelButtonEvent;
import de.audi.atip.hmi.model.AbstractModelBank;
import de.audi.atip.hmi.model.ChoiceListener;
import de.audi.atip.hmi.model.ChoiceModel;
import de.audi.atip.hmi.model.RangeListener;
import de.audi.atip.hmi.model.RangeModel;
import de.audi.atip.hmi.view.HMIView;
import de.audi.atip.hmi.view.IDrawerController;
import de.audi.atip.hmi.view.Screen;
import de.audi.atip.hmi.model.HMIResourceLocator;
import de.audi.tghu.terminalmode.hmi.evohigh.TerminalModeScreenFactory;
import de.audi.atip.log.LogChannel;
import de.audi.atip.log.LogChannelFactory;
import de.audi.atip.model.ICoreToneModelBank;
import de.audi.atip.storage.IStorageAccess;
import de.esolutions.hmi.widgets.audi.base.AbstractWidget;
import de.esolutions.hmi.widgets.audi.base.eal.IWrappedFont;
import de.esolutions.hmi.widgets.audi.evo.ScreenWidgetEVO;
import de.esolutions.hmi.widgets.audi.evo.gridlayout.AxisConstraints;
import de.esolutions.hmi.widgets.audi.evo.gridlayout.GridLayout;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.CompositeRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.widgets.CheckboxController;
import de.esolutions.hmi.widgets.audi.evo.widgets.ContainerController;
import de.esolutions.hmi.widgets.audi.evo.widgets.IconController;
import de.esolutions.hmi.widgets.audi.evo.widgets.LabelController;
import de.esolutions.hmi.widgets.audi.evo.widgets.LayoutContainerController;
import de.esolutions.hmi.widgets.audi.evo.widgets.TitleBarWidget;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemColumnsConstraints;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.lang.reflect.*;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * End-to-end verification of per-source Sound Processing profiles and 2-level OEM submenu:
 *   - General, CarPlay 2.0, CarPlay 5.1, CarPlay 5.1.2 (external_512 vs external 5.1)
 *   - Seamless 2.0 <-> 5.1 <-> 5.1.2 transitions with ZERO SurroundOnOff toggles (no ~1 s mute)
 *   - Immediate fallback to General on non-CarPlay audio focus and on CarPlay disconnect
 *   - Mutual exclusion on CarPlay 2.0 (UpMix vs Surround level, ML Height vs 3D effect)
 *   - 2-level submenu navigation + BACK breadcrumb/title restoration + 3-choice Spatial Audio
 */
public final class SoundProcessingProfilesTest {
    static final List<RunnableEvent> events = new ArrayList<RunnableEvent>();
    static final Map<Integer, Integer> store = new HashMap<Integer, Integer>();
    static final List<Integer> sentSurroundOnOff = new ArrayList<Integer>();
    static final List<Integer> sentSurroundDelta = new ArrayList<Integer>();
    static final List<Integer> sentThreeD = new ArrayList<Integer>();
    static final List<Integer> firedSmEvents = new ArrayList<Integer>();
    static boolean onHmiThread;
    static int checks;
    static int ampSurroundLevel = 5;
    static int ampThreeD = 2;

    static IFrameworkAccess framework;
    static Object toneFactory;
    static ChoiceModel surroundModel, threeDModel;
    static RangeModel surroundLevelModel;
    static ChoiceModel cp20UpmixModel, genDspModel;

    static final LogChannel LOG = new LogChannel() {
        public void log(int a, String b, Object c, Object d, Object e, Object f, long g, long h, long i, int j, Throwable k) {}
        public void log(int a, int b, Object c, Object d, Object e, Object f, long g, long h, long i, int j, Throwable k) {}
    };

    static void check(boolean b, String msg) {
        checks++;
        if (!b) throw new AssertionError(msg);
    }

    static Field field(Class<?> c, String name) throws Exception {
        while (c != null) {
            try { Field f = c.getDeclaredField(name); f.setAccessible(true); return f; }
            catch (NoSuchFieldException e) { c = c.getSuperclass(); }
        }
        throw new NoSuchFieldException(name);
    }

    static Object call(Object target, String name, Class<?>[] types, Object... args) throws Exception {
        Class<?> c = (target instanceof Class<?>) ? (Class<?>) target : target.getClass();
        Method m = c.getDeclaredMethod(name, types);
        m.setAccessible(true);
        return m.invoke((target instanceof Class<?>) ? null : target, args);
    }

    @SuppressWarnings("unchecked")
    static <T> T proxy(Class<T> c, InvocationHandler h) {
        return (T) Proxy.newProxyInstance(c.getClassLoader(), new Class[]{ c }, h);
    }

    static void drain() {
        onHmiThread = true;
        try {
            while (!events.isEmpty()) events.remove(0).dispatch();
        } finally {
            onHmiThread = false;
        }
    }

    static String writeTempEnv(String body) throws Exception {
        File f = File.createTempFile("carplay_env", ".env");
        f.deleteOnExit();
        FileOutputStream out = new FileOutputStream(f);
        try { out.write(body.getBytes("ISO-8859-1")); } finally { out.close(); }
        return f.getPath();
    }

    static void setup() throws Exception {
        SoundProcessingProfiles.resetForTest();
        EventDispatcher dispatcher = proxy(EventDispatcher.class, (o, m, a) -> {
            if (m.getName().equals("isDispatchThread")) return onHmiThread;
            if (m.getName().equals("postEvent")) { events.add((RunnableEvent) a[0]); return null; }
            throw new AssertionError(m.getName());
        });
        HMIService hmi = proxy(HMIService.class, (o, m, a) -> {
            if (m.getName().equals("getEventDispatcher")) return dispatcher;
            if (m.getName().equals("getModel")) return null;
            if (m.getName().equals("fireSMEventFromModelId")) {
                firedSmEvents.add((Integer) a[0]);
                return null;
            }
            throw new AssertionError(m.getName());
        });
        IStorageAccess storage = proxy(IStorageAccess.class, (o, m, a) -> {
            if (m.getName().equals("getInt")) {
                Integer v = store.get((Integer) a[1]);
                return v != null ? v : a[2];
            }
            if (m.getName().equals("setInt")) {
                store.put((Integer) a[1], (Integer) a[2]);
                return m.getReturnType() == boolean.class ? Boolean.TRUE : null;
            }
            throw new AssertionError(m.getName());
        });
        framework = proxy(IFrameworkAccess.class, (o, m, a) -> {
            if (m.getName().equals("getLogChannel")) return LOG;
            if (m.getName().equals("getHMIService")) return hmi;
            if (m.getName().equals("getStorageMgr")) return storage;
            if (m.getName().equals("getLanguageMgr")) return proxy(de.audi.atip.i18n.ILanguageManager.class,
                (x, method, args) -> new de.audi.atip.i18n.Language(-1, "en_US", "en", "English", 0, java.util.Locale.US));
            if (m.getReturnType() == int.class) return 1;
            if (m.getReturnType() == boolean.class) return false;
            return null;
        });
        AbstractWidget.setFrameworkAccess(framework);
        AbstractModelBank.initLogging(proxy(LogChannelFactory.class, (o, m, a) -> LOG));

        IWrappedFont[][] connFonts = new IWrappedFont[7][];
        for (int i = 0; i < connFonts.length; i++) connFonts[i] = new IWrappedFont[0];
        field(Class.forName("de.audi.tghu.connectivity.hmi.evohigh.FontFactory"), "fontArrays").set(null, connFonts);
        IWrappedFont[][] toneFonts = new IWrappedFont[7][];
        for (int i = 0; i < toneFonts.length; i++) toneFonts[i] = new IWrappedFont[0];
        field(Class.forName("de.audi.tghu.tone.hmi.evohigh.FontFactory"), "fontArrays").set(null, toneFonts);

        field(CarPlaySettingsUi.class, "fw").set(null, framework);
        field(CarPlaySettingsUi.class, "hookPolicy").set(null, Integer.valueOf(1));
        field(CarPlaySettingsUi.class, "amplifier").set(null, Integer.valueOf(4));

        toneFactory = SoundControlUi.newFactory(framework);
        Object bank = SoundControlUi.newBank();
        call(bank, "createModel", new Class[]{ int.class }, SoundControlUi.MODEL_SURROUND % 100000);
        call(bank, "createModel", new Class[]{ int.class }, SoundControlUi.MODEL_SURROUND_LEVEL % 100000);
        call(bank, "createModel", new Class[]{ int.class }, SoundControlUi.MODEL_THREE_D % 100000);
        call(bank, "createModel", new Class[]{ int.class }, SoundControlUi.MODEL_GEN_SOUND_PROC % 100000);
        call(bank, "createModel", new Class[]{ int.class }, SoundControlUi.MODEL_GEN_SURROUND % 100000);
        call(bank, "createModel", new Class[]{ int.class }, SoundControlUi.MODEL_CP20_UPMIX % 100000);
        call(bank, "createModel", new Class[]{ int.class }, SoundControlUi.MODEL_CP20_SURROUND % 100000);
        call(bank, "createModel", new Class[]{ int.class }, SoundControlUi.MODEL_CP51_SURROUND % 100000);
        call(bank, "createModel", new Class[]{ int.class }, SoundControlUi.MODEL_CP51_CM % 100000);
        call(bank, "createModel", new Class[]{ int.class }, SoundControlUi.MODEL_CP512_CM % 100000);

        surroundModel = (ChoiceModel) field(SoundControlUi.class, "surroundModel").get(null);
        surroundLevelModel = (RangeModel) field(SoundControlUi.class, "surroundLevelModel").get(null);
        threeDModel = (ChoiceModel) field(SoundControlUi.class, "threeDModel").get(null);
        genDspModel = (ChoiceModel) field(SoundControlUi.class, "genSoundProcModel").get(null);
        cp20UpmixModel = (ChoiceModel) field(SoundControlUi.class, "cp20UpmixModel").get(null);

        surroundModel.setChoiceListener(proxy(ChoiceListener.class, (o, m, a) -> {
            if (m.getName().equals("itemSelected")) sentSurroundOnOff.add((Integer) a[1]);
            return null;
        }));
        surroundLevelModel.setRangeListener(proxy(RangeListener.class, (o, m, a) -> {
            if (m.getName().equals("increment")) {
                int steps = ((Integer) a[1]).intValue();
                sentSurroundDelta.add(Integer.valueOf(steps));
                ampSurroundLevel += steps;
                surroundLevelModel.setValue(ampSurroundLevel);
            } else if (m.getName().equals("decrement")) {
                int steps = ((Integer) a[1]).intValue();
                sentSurroundDelta.add(Integer.valueOf(-steps));
                ampSurroundLevel -= steps;
                surroundLevelModel.setValue(ampSurroundLevel);
            }
            return null;
        }));
        threeDModel.setChoiceListener(proxy(ChoiceListener.class, (o, m, a) -> {
            if (m.getName().equals("itemSelected")) {
                int v = ((Integer) a[1]).intValue();
                sentThreeD.add(Integer.valueOf(v));
                ampThreeD = v;
                threeDModel.setValue(v);
            }
            return null;
        }));

        SoundControlUi.updateAmplifier(4);
        drain();
        /* Simulate amp reporting SurroundOnOff=1, 0..9 range, Surround=5, 3D=Med(2) while on Radio (General). */
        surroundModel.setValue(1);
        surroundLevelModel.setLimits(0, 9, 1, 4);
        surroundLevelModel.setValue(5);
        threeDModel.setValue(2);
        drain();
    }

    static void clearSent() {
        sentSurroundOnOff.clear();
        sentSurroundDelta.clear();
        sentThreeD.clear();
    }

    static void testEnvAndSpatialFormatPolicy() throws Exception {
        check(CarPlaySettingsUi.readAmp512Policy(writeTempEnv("export AUDIO_AMP_MODE=external_512\n")), "external_512 detected");
        check(!CarPlaySettingsUi.readAmp512Policy(writeTempEnv("export AUDIO_AMP_MODE=external\n")), "external is not 512");
        check(!CarPlaySettingsUi.readAmp512Policy(writeTempEnv("export AUDIO_AMP_MODE=internal\n")), "internal is not 512");
        check(!CarPlaySettingsUi.readAmp512Policy("/nonexistent/carplay.env"), "missing file is not 512");

        /* On both external_512 and external 5.1, Spatial Audio is a simple On/Off checkbox. */
        CarPlaySettingsUi.setAmp512ForTest(true);
        CarPlaySettingsUi.selectSpatial(CarPlaySettingsUi.SPATIAL_OFF);
        check(!CarPlaySettingsUi.isSpatialEnabled(), "512 spatial off");
        CarPlaySettingsUi.selectSpatial(CarPlaySettingsUi.SPATIAL_ON);
        check(CarPlaySettingsUi.isSpatialEnabled(), "512 spatial on");

        ScreenWidgetEVO cmScreen = new ScreenWidgetEVO(2500140);
        MenuController cmMenu = new MenuController();
        ContainerController cmMain = new ContainerController();
        cmMain.add(cmMenu);
        cmScreen.add(cmMain, 1);
        Object cmFactory = CarPlaySettingsUi.newFactory(framework);
        call(cmFactory, "buildCarPlaySettingsScreen", new Class[]{ Screen.class, int.class }, cmScreen, 0);
        MenuItemController spatial512 = (MenuItemController) cmScreen.findViews(CarPlaySettingsUi.MODEL_SPATIAL)[0];
        check(spatial512.getType() == MenuItemController.TYPE_CHECKBOX, "512 Spatial Audio must be On/Off checkbox");
        check(spatial512.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_SPATIAL_HINT_512,
            "512 Spatial Audio must use 5.1.2 hint");

        CarPlaySettingsUi.setAmp512ForTest(false);
        ScreenWidgetEVO cmScreen51 = new ScreenWidgetEVO(2500140);
        MenuController cmMenu51 = new MenuController();
        ContainerController cmMain51 = new ContainerController();
        cmMain51.add(cmMenu51);
        cmScreen51.add(cmMain51, 1);
        call(cmFactory, "buildCarPlaySettingsScreen", new Class[]{ Screen.class, int.class }, cmScreen51, 0);
        MenuItemController spatial51 = (MenuItemController) cmScreen51.findViews(CarPlaySettingsUi.MODEL_SPATIAL)[0];
        check(spatial51.getType() == MenuItemController.TYPE_CHECKBOX, "5.1 Spatial Audio must remain checkbox");
        check(spatial51.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_SPATIAL_HINT,
            "5.1 Spatial Audio must use stock 5.1 hint");
    }

    static void testZeroDropoutTransitionsAndGeneralFallback() throws Exception {
        CarPlaySettingsUi.setAmp512ForTest(true);
        CarPlaySettingsUi.selectSpatial(CarPlaySettingsUi.SPATIAL_ON);
        CarPlaySettingsUi.select(CarPlaySettingsUi.LEVEL_NORMAL);
        drain();

        /* Initial amp values (Surround=5, 3D=2) were captured into General automatically. */
        check(SoundProcessingProfiles.getActiveProfile() == SoundProcessingProfiles.PROFILE_GENERAL, "starts in General");
        check(SoundProcessingProfiles.getGeneralSurround() == 5, "captured General surround=5");
        check(SoundProcessingProfiles.getGeneralThreeD() == 2, "captured General 3D=2");

        /* Cold-boot silence (focus 48 while CarPlay not connected) must STAY in General! */
        clearSent();
        SoundProcessingProfiles.onAudioFocusSourceChanged(true);
        drain();
        check(SoundProcessingProfiles.getActiveProfile() == SoundProcessingProfiles.PROFILE_GENERAL,
            "focus without connected CarPlay stays General");
        check(sentSurroundOnOff.isEmpty() && sentSurroundDelta.isEmpty() && sentThreeD.isEmpty(),
            "no amp commands during cold-boot hold");

        /* CarPlay connects while Radio has focus -> stays in General. */
        SoundProcessingProfiles.onAudioFocusSourceChanged(false);
        SoundProcessingProfiles.onCarPlayConnected(true);
        drain();
        check(SoundProcessingProfiles.getActiveProfile() == SoundProcessingProfiles.PROFILE_GENERAL,
            "connected CarPlay without audio focus stays General");

        /* CarPlay 5.1.2 amplifier height trim is locked to HEIGHT_LOW (0 dB unity). */
        check(SoundProcessingProfiles.getCp512Height() == SoundProcessingProfiles.HEIGHT_LOW,
            "CarPlay 5.1.2 height must be locked to HEIGHT_LOW, got " + SoundProcessingProfiles.getCp512Height());
        check(SoundProcessingProfiles.getCp512HeightBassMgmt() == 1,
            "default CarPlay 5.1.2 Height bass management must be On(1)");

        check(SoundProcessingProfiles.getCentreManagement(false) == 1 &&
              SoundProcessingProfiles.getCentreManagement(true) == 1, "Centre management defaults on");
        SoundProcessingProfiles.setCentreManagement(false, 0);
        check(store.get(1045) == 1, "5.1 Off stored separately");
        SoundProcessingProfiles.setCentreManagement(true, 1);
        check(store.get(1046) == 2, "5.1.2 On stored separately");
        /* Configure per-profile targets. */
        SoundProcessingProfiles.setCp20Surround(4);
        SoundProcessingProfiles.setCp20Height(SoundProcessingProfiles.HEIGHT_LOW);
        SoundProcessingProfiles.setCp51Surround(2);
        SoundProcessingProfiles.setCp51Height(SoundProcessingProfiles.HEIGHT_MED);
        SoundProcessingProfiles.setCp512Height(SoundProcessingProfiles.HEIGHT_HIGH); /* no-op: stays HEIGHT_LOW */
        SoundProcessingProfiles.setCp20Centre(SoundProcessingProfiles.TRIM_PLUS_3);
        SoundProcessingProfiles.setCp20Rear(SoundProcessingProfiles.TRIM_MINUS_3);
        SoundProcessingProfiles.setCp51Centre(SoundProcessingProfiles.TRIM_MINUS_3);
        SoundProcessingProfiles.setCp51Rear(SoundProcessingProfiles.TRIM_PLUS_3);
        SoundProcessingProfiles.setCp512HeightBassMgmt(0);
        SoundProcessingProfiles.setCp512Centre(SoundProcessingProfiles.TRIM_PLUS_3);
        SoundProcessingProfiles.setCp512Rear(SoundProcessingProfiles.TRIM_MINUS_3);
        drain();
        {
            byte[][] sticky = (byte[][]) field(CarplayBus.class, "stickyOutbound").get(CarplayBus.getInstance());
            byte[] cfg = sticky[CarplayBus.CMD_AUDIO_CFG];
            check(cfg != null && cfg.length == 11, "CMD_AUDIO_CFG must be 11 bytes");
            check(cfg[0] == 1 && cfg[1] == 1 && cfg[2] == 0, "CMD_AUDIO_CFG h20=1 h51=1 hbm512=0");
            check(cfg[3] == 3 && cfg[4] == -3, "CMD_AUDIO_CFG 2.0 trims +3/-3 dB");
            check(cfg[5] == -3 && cfg[6] == 3, "CMD_AUDIO_CFG 5.1 trims -3/+3 dB");
            check(cfg[7] == 3 && cfg[8] == -3, "CMD_AUDIO_CFG 5.1.2 trims +3/-3 dB");
            check(cfg[9] == 0 && cfg[10] == 1, "independent centre feeds in sticky config");
            ChoiceModel cm51 = (ChoiceModel) field(SoundControlUi.class, "cp51CmModel").get(null);
            ChoiceModel cm512 = (ChoiceModel) field(SoundControlUi.class, "cp512CmModel").get(null);
            cm512.itemSelected(0, 0);
            cm51.itemSelected(1, 0);
            drain();
            cfg = sticky[CarplayBus.CMD_AUDIO_CFG];
            check(cfg[9] == 1 && cfg[10] == 0, "both Centre management menu listeners");
            cm51.itemSelected(0, 0);
            cm512.itemSelected(1, 0);
            drain();
            cfg = sticky[CarplayBus.CMD_AUDIO_CFG];
            check(cfg[9] == 0 && cfg[10] == 1, "Centre management switches restore independently");
        }
        clearSent();

        /* Switch audio focus to CarPlay -> enters CarPlay 2.0 (UpMix=Normal -> Surround forced to 0, 3D=Low(1)). */
        SoundProcessingProfiles.onAudioFocusSourceChanged(true);
        SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_2_0);
        drain();
        check(SoundProcessingProfiles.getActiveProfile() == SoundProcessingProfiles.PROFILE_CP_2_0, "active CarPlay 2.0");
        check(sentSurroundOnOff.isEmpty(), "ZERO SurroundOnOff toggle entering CarPlay 2.0 (no 1s mute!)");
        check(ampSurroundLevel == 0, "UpMix Normal must force amp surround to min(0), got " + ampSurroundLevel);
        check(ampThreeD == SoundProcessingProfiles.HEIGHT_LOW, "CarPlay 2.0 ML Height Low(1)");

        /* Turn UpMix Off while on CarPlay 2.0 -> amp Surround restores user's cp20Surround(4), ML Height mutes (0). */
        clearSent();
        CarPlaySettingsUi.select(CarPlaySettingsUi.LEVEL_OFF);
        drain();
        check(sentSurroundOnOff.isEmpty(), "ZERO SurroundOnOff toggle when UpMix -> Off");
        check(ampSurroundLevel == 4, "UpMix Off restores cp20Surround=4, got " + ampSurroundLevel);
        check(ampThreeD == SoundProcessingProfiles.HEIGHT_OFF, "5.1.2 UpMix Off forces ML Height off(0)");
        check(cp20UpmixModel.getValue() == CarPlaySettingsUi.CHOICE_OFF, "two-way sync CarPlay settings -> Tone UpMix");

        /* Re-enable UpMix Normal via Tone profile setter -> Surround drops back to 0, ML Height returns to Low(1). */
        clearSent();
        SoundProcessingProfiles.setCp20Upmix(CarPlaySettingsUi.LEVEL_NORMAL);
        drain();
        check(sentSurroundOnOff.isEmpty(), "ZERO SurroundOnOff toggle when UpMix -> Normal");
        check(ampSurroundLevel == 0, "UpMix Normal forces Surround=0");
        check(ampThreeD == SoundProcessingProfiles.HEIGHT_LOW, "UpMix Normal restores ML Height=1");
        check(CarPlaySettingsUi.currentLevel() == CarPlaySettingsUi.LEVEL_NORMAL, "two-way sync Tone -> CarPlay settings");

        /* Seamless track switch 2.0 -> 5.1 -> 5.1.2 -> 2.0: ZERO SurroundOnOff toggles! */
        clearSent();
        SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_5_1);
        drain();
        check(SoundProcessingProfiles.getActiveProfile() == SoundProcessingProfiles.PROFILE_CP_5_1, "active CarPlay 5.1");
        check(sentSurroundOnOff.isEmpty(), "ZERO SurroundOnOff toggle 2.0 -> 5.1");
        check(ampSurroundLevel == 2 && ampThreeD == SoundProcessingProfiles.HEIGHT_MED, "5.1 settings applied");

        SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_5_1_2);
        drain();
        check(SoundProcessingProfiles.getActiveProfile() == SoundProcessingProfiles.PROFILE_CP_5_1_2, "active CarPlay 5.1.2");
        check(sentSurroundOnOff.isEmpty(), "ZERO SurroundOnOff toggle 5.1 -> 5.1.2");
        check(ampSurroundLevel == 0 && ampThreeD == SoundProcessingProfiles.HEIGHT_LOW, "5.1.2 forces surr=0 & height=Low(0 dB)");

        /* Buffered teardown followed by a voice note has no music format. */
        SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_NONE);
        drain();
        check(SoundProcessingProfiles.getActiveHookFormat() == SoundProcessingProfiles.FMT_NONE &&
                SoundProcessingProfiles.getActiveProfile() == SoundProcessingProfiles.PROFILE_CP_5_1_2,
                "interruption hides format badge and keeps last music profile");

        SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_2_0);
        drain();
        check(SoundProcessingProfiles.getActiveProfile() == SoundProcessingProfiles.PROFILE_CP_2_0, "back to CarPlay 2.0");
        check(sentSurroundOnOff.isEmpty(), "ZERO SurroundOnOff toggle 5.1.2 -> 2.0");
        check(ampSurroundLevel == 0 && ampThreeD == SoundProcessingProfiles.HEIGHT_LOW, "2.0 settings restored");

        /* Switch audio focus to Radio/Media -> IMMEDIATE fallback to General (Surround=5, 3D=2, zero DSP toggle). */
        clearSent();
        SoundProcessingProfiles.onAudioFocusSourceChanged(false);
        drain();
        check(SoundProcessingProfiles.getActiveProfile() == SoundProcessingProfiles.PROFILE_GENERAL, "fallback to General on Radio");
        check(sentSurroundOnOff.isEmpty(), "ZERO SurroundOnOff toggle returning to General=On");
        check(ampSurroundLevel == 5 && ampThreeD == 2, "General Surround=5 & 3D=2 restored");

        /* General Sound processing = Off: entering CarPlay turns DSP On WITHOUT overwriting KEY_SOUND_PROCESSING=0,
         * and CarPlay disconnect IMMEDIATELY restores General DSP=Off! */
        SoundProcessingProfiles.setGeneralSoundProcessing(0);
        drain();
        check(CarPlaySettingsUi.storedSoundProcessing() == 0, "General DSP=0 stored");
        check(surroundModel.getValue() == 0, "amp DSP now Off on General");

        clearSent();
        SoundProcessingProfiles.onAudioFocusSourceChanged(true);
        SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_5_1_2);
        drain();
        check(sentSurroundOnOff.size() == 1 && sentSurroundOnOff.get(0).intValue() == 1,
            "entering CarPlay from General=Off turns DSP On once");
        check(CarPlaySettingsUi.storedSoundProcessing() == 0,
            "entering CarPlay MUST NOT overwrite General's stored DSP=Off!");
        check(ampThreeD == SoundProcessingProfiles.HEIGHT_LOW, "5.1.2 Height locked at Low(0 dB) after DSP On");

        clearSent();
        SoundProcessingProfiles.onCarPlayConnected(false);
        drain();
        check(SoundProcessingProfiles.getActiveProfile() == SoundProcessingProfiles.PROFILE_GENERAL,
            "disconnect immediately falls back to General");
        check(sentSurroundOnOff.size() == 1 && sentSurroundOnOff.get(0).intValue() == 0,
            "disconnect restores General DSP=Off immediately");
        check(surroundModel.getValue() == 0, "amp DSP back to Off");

        /* Restore General DSP=On for menu test. */
        SoundProcessingProfiles.setGeneralSoundProcessing(1);
        drain();
    }

    static void testSubmenuNavigationAndAdaptiveLabels() throws Exception {
        /* Build Sound effects screen with TitleBarWidget (localized title + breadcrumb). */
        ScreenWidgetEVO screen = new ScreenWidgetEVO(1000006);
        TitleBarWidget titleBar = new TitleBarWidget();
        LabelController crumbLbl = new LabelController();
        crumbLbl.setTextIds(new int[]{ 1000501 });
        LabelController titleLbl = new LabelController();
        titleLbl.setTextIds(new int[]{ 1000502 });
        field(TitleBarWidget.class, "breadcrumbWidgets").set(titleBar, Collections.singletonList(crumbLbl));
        field(TitleBarWidget.class, "titleWidgets").set(titleBar, Collections.singletonList(titleLbl));
        screen.add(titleBar);

        MenuController menu = new MenuController();
        ContainerController main = new ContainerController();
        main.add(menu);
        screen.add(main, 1);
        MenuItemController focus = new MenuItemController();
        MenuItemController level = new MenuItemController();
        MenuItemController effect = new MenuItemController();
        effect.setRenderer(new CompositeRendererHigh(effect));
        menu.add(focus); menu.add(level); menu.add(effect);
        screen.setViews(new int[]{ ICoreToneModelBank.DSP_SOURROUND_RANGE, SoundControlUi.MODEL_THREE_D },
            new HMIView[][]{ new HMIView[]{ level }, new HMIView[]{ effect } });

        /* Test on external_512: 4 sections (General, CarPlay 2.0, CarPlay 5.1, CarPlay 5.1.2) + ML Height / Height level. */
        CarPlaySettingsUi.setAmp512ForTest(true);
        CarPlaySettingsUi.selectSpatial(CarPlaySettingsUi.SPATIAL_ON);
        CarPlaySettingsUi.select(CarPlaySettingsUi.LEVEL_NORMAL);
        call(toneFactory, "addSurroundRow", new Class[]{ Screen.class, int.class }, screen, 0);
        MenuItemController entry = (MenuItemController) menu.getChild(1);
        Object nav = field(entry.getClass(), "owner").get(entry);
        check(entry.isVisible() && entry.isEnabled(), "Sound processing entry visible & enabled");
        check(!level.isVisible() && !effect.isVisible(), "stock rows hidden on external amp");

        /* Open PAGE_ROOT */
        call(nav, "openRootPage", new Class[]{ int.class }, Integer.valueOf(-1));
        check(menu.getChildrenSize() == 4, "external_512 root page must have 4 sections, got " + menu.getChildrenSize());
        check(titleLbl.getTextIds()[0] == SoundControlUi.TEXT_SURROUND_LABEL, "root title = Sound processing");
        check(crumbLbl.getTextIds()[0] == 1000502, "root breadcrumb preserves stock localized Sound effects title");

        /* Open CarPlay 2.0 page: Height effect, Centre, Rear enabled when UpMix=Normal, Surround disabled. */
        call(nav, "openProfilePage", new Class[]{ int.class, int.class }, Integer.valueOf(3), Integer.valueOf(1009921));
        check(menu.getChildrenSize() == 5, "CarPlay 2.0 has 5 rows (UpMix, Surround, Height effect, Centre, Rear), got " + menu.getChildrenSize());
        MenuItemController cp20Surr = (MenuItemController) menu.getChild(1);
        MenuItemController cp20Ht = (MenuItemController) menu.getChild(2);
        MenuItemController cp20C = (MenuItemController) menu.getChild(3);
        MenuItemController cp20R = (MenuItemController) menu.getChild(4);
        check(!cp20Surr.isEnabled(), "CarPlay 2.0 Surround disabled while UpMix=Normal");
        check(cp20Ht.isEnabled(), "CarPlay 2.0 Height effect enabled while UpMix=Normal");
        check(cp20C.isEnabled() && cp20R.isEnabled(), "CarPlay 2.0 Centre & Rear enabled while UpMix=Normal");
        check("Height effect".equals(call(toneFactory, "getText", new Class[]{ int.class }, Integer.valueOf(cp20Ht.getLabelId()))),
            "5.1.2 CarPlay 2.0 height label must be Height effect");
        check("0 dB".equals(call(toneFactory, "getText", new Class[]{ int.class }, Integer.valueOf(cp20Ht.getTextIds()[1]))),
            "5.1.2 Height effect choices must use honest dB labels (Off / 0 dB / +3 dB / +6 dB)");

        /* Open CarPlay 5.1 and 5.1.2 pages to verify rows. */
        call(nav, "openProfilePage", new Class[]{ int.class, int.class }, Integer.valueOf(4), Integer.valueOf(1009922));
        check(menu.getChildrenSize() == 5, "5.1 with patched amplifier has five controls");
        MenuItemController cm51 = (MenuItemController) menu.getChild(2);
        check(cm51.getType() == MenuItemController.TYPE_CHECKBOX, "5.1 centre management checkbox");
        check("Centre management".equals(call(toneFactory, "getText", new Class[]{ int.class }, Integer.valueOf(cm51.getLabelId()))),
            "5.1 centre management label");
        call(nav, "openProfilePage", new Class[]{ int.class, int.class }, Integer.valueOf(5), Integer.valueOf(1009923));
        check(menu.getChildrenSize() == 4, "5.1.2 has four controls");
        MenuItemController cm512 = (MenuItemController) menu.getChild(1);
        check(cm512.getType() == MenuItemController.TYPE_CHECKBOX &&
              cm512.getLabelId() == cm51.getLabelId(), "5.1.2 centre management checkbox");
        MenuItemController cp512Hbm = (MenuItemController) menu.getChild(0);
        check(cp512Hbm.getType() == MenuItemController.TYPE_CHECKBOX, "5.1.2 HBM must be checkbox");
        check("Height bass management".equals(call(toneFactory, "getText", new Class[]{ int.class }, Integer.valueOf(cp512Hbm.getLabelId()))),
            "5.1.2 row 0 must be Height bass management");

        /* Return to CarPlay 2.0 and flip UpMix -> Off: Surround enables, Height effect + Centre + Rear disable. */
        call(nav, "openProfilePage", new Class[]{ int.class, int.class }, Integer.valueOf(3), Integer.valueOf(1009921));
        CarPlaySettingsUi.select(CarPlaySettingsUi.LEVEL_OFF);
        drain();
        check(cp20Surr.isEnabled(), "CarPlay 2.0 Surround enabled when UpMix=Off");
        check(cp20Surr.getType() == MenuItemController.TYPE_ROTARY, "CarPlay 2.0 Surround row must be native TYPE_ROTARY");
        check(cp20Surr.getModel() instanceof RangeModel, "CarPlay 2.0 Surround row must bind RangeModel");
        check(!cp20Ht.isEnabled(), "5.1.2 CarPlay 2.0 Height effect disabled when UpMix=Off");
        check(!cp20C.isEnabled() && !cp20R.isEnabled(), "CarPlay 2.0 Centre & Rear disabled when UpMix=Off");

        /* Open native Surround Level rotary dial from CarPlay 2.0, turn wheel +2, then press OK (17) to return. */
        ContainerController rotaryOverlay = (ContainerController) field(nav.getClass(), "rotaryOverlay").get(nav);
        check(rotaryOverlay != null && !rotaryOverlay.isVisible(), "rotary overlay starts hidden");
        int cp20Before = SoundProcessingProfiles.getCp20Surround();
        cp20Surr.keyPressed(new KeyEvent(null, KeyEvent.KEY_PRESSED, 17, 0));
        check(((Integer) call(nav, "getPage", new Class[0])).intValue() == 6, "clicking Surround row opens PAGE_SURROUND_ROTARY");
        check(!menu.isVisible() && rotaryOverlay.isVisible(), "rotary overlay visible and menu hidden");
        check("Surround level".equals(call(toneFactory, "getText", new Class[]{ int.class }, Integer.valueOf(titleLbl.getTextIds()[0]))),
            "rotary page title = Surround level");
        check("CarPlay 2.0".equals(call(toneFactory, "getText", new Class[]{ int.class }, Integer.valueOf(crumbLbl.getTextIds()[0]))),
            "rotary page breadcrumb = CarPlay 2.0");

        /* Simulate turning MMI scroll wheel clockwise (+2 clicks) on the screen. */
        WheelButtonEvent turnUp = new WheelButtonEvent(null, KeyEvent.KEY_TURNED, 0L, 17, WheelButtonEvent.RIGHTTURN, 2, 0, 0);
        screen.keyTurned(turnUp);
        drain();
        check(SoundProcessingProfiles.getCp20Surround() == cp20Before + 2,
            "rotary turn must increment CarPlay 2.0 Surround by 2, got " + SoundProcessingProfiles.getCp20Surround());

        /* Simulate pressing OK (17) on the rotary page -> closes overlay and returns to CarPlay 2.0 page. */
        screen.keyPressed(new KeyEvent(null, KeyEvent.KEY_PRESSED, 17, 0));
        check(((Integer) call(nav, "getPage", new Class[0])).intValue() == 3, "OK on rotary returns to CarPlay 2.0 page");
        check(menu.isVisible() && !rotaryOverlay.isVisible(), "menu restored and rotary overlay hidden");

        /* Check bipolar -9..+9 amp limits propagate to profile RangeModels with medialPosition=0. */
        surroundLevelModel.setLimits(-9, 9, 1, 0);
        drain();
        RangeModel cp20Range = (RangeModel) field(SoundControlUi.class, "cp20SurroundModel").get(null);
        check(cp20Range.getMinimum() == -9 && cp20Range.getMaximum() == 9 && cp20Range.getMedialPosition() == 0,
            "bipolar -9..+9 limits with medial=0 synced to profile RangeModel");

        /* BACK -> PAGE_ROOT -> BACK -> PAGE_EFFECTS restores original localized title & breadcrumb. */
        check(Boolean.TRUE.equals(call(nav, "handleBack", new Class[0])), "BACK to PAGE_ROOT");
        check(menu.getChildrenSize() == 4, "back at PAGE_ROOT (4 sections)");
        check(Boolean.TRUE.equals(call(nav, "handleBack", new Class[0])), "BACK to PAGE_EFFECTS");
        check(menu.getChildrenSize() == 4 && menu.getChild(1) == entry, "original Sound effects items restored");
        check(titleLbl.getTextIds()[0] == 1000502 && crumbLbl.getTextIds()[0] == 1000501,
            "original Sound effects title & breadcrumb restored");

        /* Switch to stock external (5.1): PAGE_ROOT has 3 sections (no 5.1.2), 2.0 uses "3D effect" always enabled. */
        CarPlaySettingsUi.setAmp512ForTest(false);
        call(nav, "openRootPage", new Class[]{ int.class }, Integer.valueOf(-1));
        check(menu.getChildrenSize() == 3, "external 5.1 root page must have 3 sections (no 5.1.2), got " + menu.getChildrenSize());
        call(nav, "openProfilePage", new Class[]{ int.class, int.class }, Integer.valueOf(3), Integer.valueOf(1009921));
        MenuItemController cp20ThreeD = (MenuItemController) menu.getChild(2);
        check("3D effect".equals(call(toneFactory, "getText", new Class[]{ int.class }, Integer.valueOf(cp20ThreeD.getLabelId()))),
            "5.1 CarPlay 2.0 height label must be 3D effect");
        check(cp20ThreeD.isEnabled(), "5.1 CarPlay 2.0 3D effect stays enabled even when UpMix=Off");
        call(nav, "openProfilePage", new Class[]{ int.class, int.class }, Integer.valueOf(4), Integer.valueOf(1009922));
        check(menu.getChildrenSize() == 4, "stock 5.1 already derives centre, no extra checkbox");

        /* Reload at the end, since loadFromStorage also discards unsaved General defaults. */
        field(SoundProcessingProfiles.class, "cp51CentreMgmt").setInt(null, 1);
        SoundProcessingProfiles.loadFromStorage();
        check(SoundProcessingProfiles.getCentreManagement(false) == 0 &&
              SoundProcessingProfiles.getCentreManagement(true) == 1, "Centre management restored");

        /* Reset static amp512 override. */
        CarPlaySettingsUi.resetAmp512ForTest();
        SoundProcessingProfiles.resetForTest();
    }

    private static void testEntertainmentDrawerAudioFormatBadge() throws Exception {
        SoundProcessingProfiles.resetForTest();

        final java.util.Map labelText = new java.util.HashMap();
        final java.util.List titleHistory = new java.util.ArrayList();

        java.lang.reflect.InvocationHandler noop = new java.lang.reflect.InvocationHandler() {
            public Object invoke(Object proxy, Method m, Object[] args) {
                if (m.getReturnType() == boolean.class) return Boolean.FALSE;
                if (m.getReturnType() == int.class) return Integer.valueOf(0);
                return null;
            }
        };

        final de.audi.atip.log.LogChannel logCh = new de.audi.atip.log.LogChannel() {
            public void log(int a, String b, Object c, Object d, Object e, Object f,
                            long g, long h, long i, int j, Throwable k) {}
            public void log(int a, int b, Object c, Object d, Object e, Object f,
                            long g, long h, long i, int j, Throwable k) {}
        };
        final de.audi.app.terminalmode.ITerminalLogger tmLog = (de.audi.app.terminalmode.ITerminalLogger) Proxy.newProxyInstance(
            SoundProcessingProfilesTest.class.getClassLoader(),
            new Class[]{ de.audi.app.terminalmode.ITerminalLogger.class },
            new java.lang.reflect.InvocationHandler() {
                public Object invoke(Object proxy, Method m, Object[] args) {
                    if ("hmi".equals(m.getName())) return logCh;
                    return null;
                }
            });
        final de.audi.app.terminalmode.events.IEventBus bus = (de.audi.app.terminalmode.events.IEventBus) Proxy.newProxyInstance(
            SoundProcessingProfilesTest.class.getClassLoader(),
            new Class[]{ de.audi.app.terminalmode.events.IEventBus.class }, noop);
        final de.audi.atip.hmi.modelaccess.RangeModelApp rangeModel = (de.audi.atip.hmi.modelaccess.RangeModelApp) Proxy.newProxyInstance(
            SoundProcessingProfilesTest.class.getClassLoader(),
            new Class[]{ de.audi.atip.hmi.modelaccess.RangeModelApp.class }, noop);
        final de.audi.atip.hmi.modelaccess.ChoiceModelApp choiceModel = (de.audi.atip.hmi.modelaccess.ChoiceModelApp) Proxy.newProxyInstance(
            SoundProcessingProfilesTest.class.getClassLoader(),
            new Class[]{ de.audi.atip.hmi.modelaccess.ChoiceModelApp.class }, noop);

        final java.util.Map labelModels = new java.util.HashMap();
        int[] labelIds = new int[]{ 3200025, 3200027, 3200029, 3200028, 3200030 };
        for (int i = 0; i < labelIds.length; i++) {
            final int id = labelIds[i];
            labelModels.put(Integer.valueOf(id), Proxy.newProxyInstance(
                SoundProcessingProfilesTest.class.getClassLoader(),
                new Class[]{ de.audi.atip.hmi.modelaccess.LabelModelApp.class },
                new java.lang.reflect.InvocationHandler() {
                    public Object invoke(Object proxy, Method m, Object[] args) {
                        if ("setText".equals(m.getName()) && args != null && args.length == 1) {
                            labelText.put(Integer.valueOf(id), args[0]);
                            if (id == 3200025) titleHistory.add(args[0]);
                            return null;
                        }
                        if (m.getReturnType() == boolean.class) return Boolean.FALSE;
                        if (m.getReturnType() == int.class) return Integer.valueOf(0);
                        return null;
                    }
                }));
        }

        de.audi.app.terminalmode.IContext ctx = (de.audi.app.terminalmode.IContext) Proxy.newProxyInstance(
            SoundProcessingProfilesTest.class.getClassLoader(),
            new Class[]{ de.audi.app.terminalmode.IContext.class },
            new java.lang.reflect.InvocationHandler() {
                public Object invoke(Object proxy, Method m, Object[] args) {
                    String n = m.getName();
                    if ("getLogger".equals(n)) return tmLog;
                    if ("getEventBus".equals(n)) return bus;
                    if ("getLabelModel".equals(n)) return labelModels.get(args[0]);
                    if ("getRangeModel".equals(n)) return rangeModel;
                    if ("getChoiceModel".equals(n)) return choiceModel;
                    return null;
                }
            });
        de.audi.app.terminalmode.statemachine.IStateHandler sh = (de.audi.app.terminalmode.statemachine.IStateHandler) Proxy.newProxyInstance(
            SoundProcessingProfilesTest.class.getClassLoader(),
            new Class[]{ de.audi.app.terminalmode.statemachine.IStateHandler.class }, noop);

        de.audi.app.terminalmode.hmi.CurrentPlayingTrackHandler h =
            new de.audi.app.terminalmode.hmi.CurrentPlayingTrackHandler(ctx, sh);
        h.init();

        /* 1. No active CarPlay format -> plain title (Android Auto / CarLife unaffected). */
        h.updateNowPlayingData(new de.audi.app.terminalmode.events.TrackDataChangedEvent(
            "Midlife Crisis", 260, "Angel Dust", "Faith No More", "", ""));
        check("Midlife Crisis".equals(labelText.get(Integer.valueOf(3200025))),
            "plain title expected when FMT_NONE, got " + labelText.get(Integer.valueOf(3200025)));
        check("Angel Dust".equals(labelText.get(Integer.valueOf(3200027))), "album passed through");
        check("Faith No More".equals(labelText.get(Integer.valueOf(3200029))), "artist passed through");

        /* 2. Hook reports 5.1.2 -> live title immediately prefixed with [5.1.2]. */
        SoundProcessingProfiles.onCarPlayConnected(true);
        SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_5_1_2);
        check("[5.1.2] Midlife Crisis".equals(labelText.get(Integer.valueOf(3200025))),
            "expected [5.1.2] prefix, got " + labelText.get(Integer.valueOf(3200025)));

        /* 3. Track switches to discrete 5.1 -> prefix updates live to [5.1]. */
        SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_5_1);
        check("[5.1] Midlife Crisis".equals(labelText.get(Integer.valueOf(3200025))),
            "expected [5.1] prefix, got " + labelText.get(Integer.valueOf(3200025)));

        /* 4. Track switches to stereo 2.0 -> prefix updates live to [2.0]. */
        SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_2_0);
        check("[2.0] Midlife Crisis".equals(labelText.get(Integer.valueOf(3200025))),
            "expected [2.0] prefix, got " + labelText.get(Integer.valueOf(3200025)));

        /* 5. Empty title must stay empty even when 5.1.2 is active (preserves evalCond3200015). */
        SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_5_1_2);
        h.updateNowPlayingData(new de.audi.app.terminalmode.events.TrackDataChangedEvent(
            "", 0, "", "", "", ""));
        check("".equals(labelText.get(Integer.valueOf(3200025))),
            "empty title must stay empty, got '" + labelText.get(Integer.valueOf(3200025)) + "'");
        SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_5_1);
        check("".equals(labelText.get(Integer.valueOf(3200025))),
            "format change on empty title must keep title empty");

        /* 6. New track with active 5.1.2 immediately renders [5.1.2], disconnect strips badge. */
        SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_5_1_2);
        h.updateNowPlayingData(new de.audi.app.terminalmode.events.TrackDataChangedEvent(
            "Bohemian Rhapsody", 354, "A Night at the Opera", "Queen", "", ""));
        check("[5.1.2] Bohemian Rhapsody".equals(labelText.get(Integer.valueOf(3200025))),
            "new track with active 5.1.2 must have [5.1.2], got " + labelText.get(Integer.valueOf(3200025)));
        SoundProcessingProfiles.onCarPlayConnected(false);
        check("Bohemian Rhapsody".equals(labelText.get(Integer.valueOf(3200025))),
            "disconnect must strip audio badge, got " + labelText.get(Integer.valueOf(3200025)));

        /* 7. Trailing EVT_AUDIO_FORMAT after disconnect must be ignored (no AA/CarLife bleed). */
        SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_5_1_2);
        check(SoundProcessingProfiles.getActiveHookFormat() == SoundProcessingProfiles.FMT_NONE,
            "trailing format after disconnect must stay FMT_NONE");
        check("Bohemian Rhapsody".equals(labelText.get(Integer.valueOf(3200025))),
            "trailing format after disconnect must not re-add badge");

        h.deinit();
        SoundProcessingProfiles.resetForTest();
    }

    private static byte[] readHeader4(String path) throws Exception {
        FileInputStream in = new FileInputStream(path);
        try {
            byte[] b = new byte[4];
            int n = in.read(b);
            check(n == 4, "PNG file must have >=4 bytes: " + path);
            return b;
        } finally {
            in.close();
        }
    }

    private static void testDolbyAtmosBadgesAndLiveDrawer() throws Exception {
        SoundProcessingProfiles.resetForTest();
        EntertainmentDrawerFormatBadge.resetForTest();

        File hmiDir = new File("deploy/hmi").getAbsoluteFile();
        File staticPng20 = new File(hmiDir, "carplay_badge_20.png");
        File staticPng51 = new File(hmiDir, "carplay_badge_51.png");
        File staticPng512 = new File(hmiDir, "carplay_dolby_atmos.png");
        DolbyAtmosIcon.setIconDirForTest(hmiDir.getPath());
        try {
            /* 1. Static PNG presence + PNG magic + widget sizing for 2.0, 5.1, and 5.1.2 (no /tmp extraction). */
            String path20 = DolbyAtmosIcon.getIconPath(SoundProcessingProfiles.FMT_2_0);
            String path51 = DolbyAtmosIcon.getIconPath(SoundProcessingProfiles.FMT_5_1);
            String iconPath = DolbyAtmosIcon.getIconPath();
            check(path20 != null && path20.equals(staticPng20.getPath()) && new File(path20).isFile(),
                "static carplay_badge_20.png resolved directly");
            check(path51 != null && path51.equals(staticPng51.getPath()) && new File(path51).isFile(),
                "static carplay_badge_51.png resolved directly");
            check(iconPath != null && iconPath.equals(staticPng512.getPath()) && new File(iconPath).isFile(),
                "static carplay_dolby_atmos.png resolved directly");
            String[] allPaths = new String[]{ path20, path51, iconPath };
            for (int pi = 0; pi < allPaths.length; pi++) {
                byte[] hdr = readHeader4(allPaths[pi]);
                check((hdr[0] & 0xFF) == 0x89 && hdr[1] == 'P' && hdr[2] == 'N' && hdr[3] == 'G',
                    "PNG magic valid: " + allPaths[pi]);
            }

            IconController menuIc = DolbyAtmosIcon.createBadgeIcon(true);
            check(menuIc != null && menuIc.getPreferredWidth() == 30 && menuIc.getPreferredHeight() == 22,
                "menu dolby icon dimensions 30x22");
            check(menuIc.getProcessStateChange() == 2, "menu badge uses Kanzi state color modulation");
            check(menuIc.getModel() instanceof HMIResourceLocator
                && iconPath.equals(((HMIResourceLocator) menuIc.getModel()).getResourceURI()),
                "badge HMIResourceLocator path");

            IconController barIc20 = DolbyAtmosIcon.createBarIcon(SoundProcessingProfiles.FMT_2_0);
            check(barIc20 != null && barIc20.getPreferredWidth() == 38 && barIc20.getPreferredHeight() == 22,
                "bar 2.0 badge dimensions 38x22");
            check(barIc20.getProcessStateChange() == 0, "bar icon uses direct white rendering");

            IconController barIc51 = DolbyAtmosIcon.createBarIcon(SoundProcessingProfiles.FMT_5_1);
            check(barIc51 != null && barIc51.getPreferredWidth() == 38 && barIc51.getPreferredHeight() == 22,
                "bar 5.1 badge dimensions 38x22");

            IconController barIc = DolbyAtmosIcon.createBarIcon();
            check(barIc != null && barIc.getPreferredWidth() == 30 && barIc.getPreferredHeight() == 22,
                "bar dolby icon dimensions 30x22");

            /* 2. Menu attachments: left-side submenu badges (2.0 / 5.1 / 5.1.2) + checkbox right badge (Spatial Audio). */
            int[] fmts = new int[]{
                SoundProcessingProfiles.FMT_2_0,
                SoundProcessingProfiles.FMT_5_1,
                SoundProcessingProfiles.FMT_5_1_2
            };
            for (int fi = 0; fi < fmts.length; fi++) {
                MenuItemController subItem = new MenuItemController();
                LabelController subLbl = new LabelController();
                subItem.add(subLbl);
                GridLayout prevSubGl = new GridLayout();
                MenuItemColumnsConstraints prevCols = new MenuItemColumnsConstraints(3);
                prevCols.rightOptionsIconSpace = 34;
                prevSubGl.setColumnConstraints(prevCols);
                subItem.setLayoutManager(prevSubGl);
                check(DolbyAtmosIcon.attachSubmenuLeftBadge(subItem, fmts[fi]),
                    "attachSubmenuLeftBadge succeeds for fmt=" + fmts[fi]);
                check(subItem.getChildrenSize() == 2 && subItem.getChild(1) instanceof IconController,
                    "submenu item carries format IconController");
                IconController attachedIc = (IconController) subItem.getChild(1);
                check(attachedIc.getPreferredWidth() == DolbyAtmosIcon.MENU_LEFT_SLOT_W,
                    "left submenu badge uses uniform 38px slot width for vertical label alignment");
                GridLayout newSubGl = (GridLayout) subItem.getLayoutManager();
                MenuItemColumnsConstraints newCols = (MenuItemColumnsConstraints) newSubGl.getColumnConstraints();
                check(newCols.rightOptionsIconSpace == 34,
                    "submenu rightOptionsIconSpace preserved for '>' chevron");
                check(newCols.gaps != null && newCols.gaps[1] >= 10,
                    "submenu left badge-to-label gap set cleanly");
            }

            MenuItemController cbItem = new MenuItemController();
            cbItem.add(new LabelController());
            cbItem.add(new CheckboxController());
            check(DolbyAtmosIcon.attachCheckboxRightBadge(cbItem), "attachCheckboxRightBadge succeeds");
            check(cbItem.getChildrenSize() == 3 && cbItem.getChild(2) instanceof IconController,
                "checkbox item carries label + checkbox + Dolby IconController");
            GridLayout cbGl = (GridLayout) cbItem.getLayoutManager();
            MenuItemColumnsConstraints cbCols = (MenuItemColumnsConstraints) cbGl.getColumnConstraints();
            check(cbCols.getLength() == 4, "checkbox badge layout has 4 columns");

            /* Verify Spatial Audio row uses DolbyCheckboxMenuItem ONLY on external_512. */
            Object cmFactory = CarPlaySettingsUi.newFactory(framework);
            CarPlaySettingsUi.setAmp512ForTest(true);
            ScreenWidgetEVO cm512 = new ScreenWidgetEVO(2500140);
            ContainerController cm512Main = new ContainerController();
            cm512Main.add(new MenuController());
            cm512.add(cm512Main, 1);
            call(cmFactory, "buildCarPlaySettingsScreen", new Class[]{ Screen.class, int.class }, cm512, 0);
            Object sp512 = cm512.findViews(CarPlaySettingsUi.MODEL_SPATIAL)[0];
            check(sp512.getClass().getName().endsWith("$DolbyCheckboxMenuItem"),
                "512 Spatial Audio row must carry Dolby badge item class, got " + sp512.getClass().getName());

            /* M3: Small Stage getAltText / getAltTextStatus must serve custom & dynamic IDs. */
            String altHint = (String) call(cmFactory, "getAltText", new Class[]{ int.class },
                Integer.valueOf(CarPlaySettingsUi.TEXT_SPATIAL_HINT_512));
            int altSt = ((Integer) call(cmFactory, "getAltTextStatus", new Class[]{ int.class },
                Integer.valueOf(CarPlaySettingsUi.TEXT_SPATIAL_HINT_512))).intValue();
            check(altHint != null && altHint.indexOf("Dolby Atmos") >= 0 && altSt == 8,
                "CarPlaySettingsUi.Factory.getAltText serves 5.1.2 hint in Small Stage");

            CarPlaySettingsUi.setAmp512ForTest(false);
            ScreenWidgetEVO cm51 = new ScreenWidgetEVO(2500140);
            ContainerController cm51Main = new ContainerController();
            cm51Main.add(new MenuController());
            cm51.add(cm51Main, 1);
            call(cmFactory, "buildCarPlaySettingsScreen", new Class[]{ Screen.class, int.class }, cm51, 0);
            Object sp51 = cm51.findViews(CarPlaySettingsUi.MODEL_SPATIAL)[0];
            check(sp51.getClass() == MenuItemController.class,
                "stock 5.1 Spatial Audio row must NOT carry Dolby Atmos badge");

            /* 3. Real stock TerminalModeScreenBag1.tERMINALAUDIO live drawer instrumentation! */
            IWrappedFont[][] tmFonts = new IWrappedFont[12][];
            for (int i = 0; i < tmFonts.length; i++) tmFonts[i] = new IWrappedFont[0];
            field(Class.forName("de.audi.tghu.terminalmode.hmi.evohigh.FontFactory"), "fontArrays").set(null, tmFonts);

            TerminalModeScreenFactory tmFactory = EntertainmentDrawerFormatBadge.newFactory(framework);
            IDrawerController[] drawers = tmFactory.getEntertainmentDrawerContents(0);
            check(drawers != null && drawers.length == 2, "TerminalMode factory returned 2 drawers");
            check(SoundProcessingProfiles.isDrawerDolbyLogoActive(),
                "instrumentDrawers activated live drawer format badge");

            List slots = (List) field(EntertainmentDrawerFormatBadge.class, "SLOTS").get(null);
            check(slots.size() == 1, "exactly 1 instrumented tERMINALAUDIO slot, got " + slots.size());
            Object slot = slots.get(0);
            LayoutContainerController hdrCont = (LayoutContainerController) field(slot.getClass(), "headerContainer").get(slot);
            AxisConstraints hdrCols = (AxisConstraints) field(slot.getClass(), "headerCols").get(slot);
            IconController hdrIcon = (IconController) field(slot.getClass(), "headerIcon").get(slot);
            LayoutContainerController barCont = (LayoutContainerController) field(slot.getClass(), "barContainer").get(slot);
            AxisConstraints barCols = (AxisConstraints) field(slot.getClass(), "barCols").get(slot);
            IconController barIcon = (IconController) field(slot.getClass(), "barIcon").get(slot);
            IconController barCpIcon = (IconController) field(slot.getClass(), "barCpIcon").get(slot);

            check(hdrCont != null && hdrIcon != null && hdrCols != null, "expanded header instrumented");
            check(barCont != null && barIcon != null && barCols != null && barCpIcon != null,
                "collapsed bottom bar instrumented with cpIcon ref");
            check(!hdrIcon.isVisible() && !barIcon.isVisible(), "both format icons start hidden when FMT_NONE");
            check(hdrCols.gaps[4] == 0 && barCols.gaps[3] == 0 && barCols.gaps[4] == 15,
                "stock gaps preserved while hidden");

            /* Switch to 5.1.2 -> both drawer icons show Dolby DD (30x22) AND text formatAudioBadge omits [5.1.2]! */
            SoundProcessingProfiles.onCarPlayConnected(true);
            SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_5_1_2);
            drain();
            check(hdrIcon.isVisible() && barIcon.isVisible(), "both Dolby Atmos icons visible on FMT_5_1_2");
            check(hdrIcon.getPreferredWidth() == 30 && barIcon.getPreferredWidth() == 30,
                "5.1.2 icons use 30px Dolby Double-D width");
            check(iconPath.equals(((HMIResourceLocator) barIcon.getModel()).getResourceURI()),
                "5.1.2 bar icon bound to carplay_dolby_atmos.png");
            check(hdrCols.gaps[4] == 14 && barCols.gaps[3] == 12 && barCols.gaps[4] == 14,
                "active gaps set for 5.1.2 Dolby Atmos badges");
            check("".equals(SoundProcessingProfiles.formatAudioBadge()),
                "text badge suppressed on 5.1.2 when graphical badge is active");

            /* M1: Mute hides CarPlay source icon -> barIcon must hide in lockstep, then restore on unmute. */
            barCpIcon.setVisible(false);
            EntertainmentDrawerFormatBadge.syncVisibilityFromCurrentState();
            check(!barIcon.isVisible() && barCols.gaps[3] == 0 && barCols.gaps[4] == 15,
                "muted bar hides format icon and restores stock gaps");
            barCpIcon.setVisible(true);
            EntertainmentDrawerFormatBadge.syncVisibilityFromCurrentState();
            check(barIcon.isVisible() && barCols.gaps[3] == 12 && barCols.gaps[4] == 14,
                "unmuted bar restores format icon and active gaps");

            /* Switch to 5.1 -> icons swap to carplay_badge_51.png (38x22) and suppress text [5.1]! */
            SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_5_1);
            drain();
            check(hdrIcon.isVisible() && barIcon.isVisible(), "5.1 graphical badges visible on FMT_5_1");
            check(hdrIcon.getPreferredWidth() == 38 && barIcon.getPreferredWidth() == 38,
                "5.1 badges use 38px pill width");
            check(path51.equals(((HMIResourceLocator) hdrIcon.getModel()).getResourceURI())
                && path51.equals(((HMIResourceLocator) barIcon.getModel()).getResourceURI()),
                "5.1 icons swapped to carplay_badge_51.png");
            check(hdrCols.gaps[4] == 14 && barCols.gaps[3] == 12 && barCols.gaps[4] == 14,
                "active gaps preserved for 5.1 badges");
            check("".equals(SoundProcessingProfiles.formatAudioBadge()),
                "text badge suppressed on 5.1 when graphical badge is active");

            /* Switch to 2.0 -> icons swap to carplay_badge_20.png (38x22) and suppress text [2.0]! */
            SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_2_0);
            drain();
            check(hdrIcon.isVisible() && barIcon.isVisible(), "2.0 graphical badges visible on FMT_2_0");
            check(hdrIcon.getPreferredWidth() == 38 && barIcon.getPreferredWidth() == 38,
                "2.0 badges use 38px pill width");
            check(path20.equals(((HMIResourceLocator) hdrIcon.getModel()).getResourceURI())
                && path20.equals(((HMIResourceLocator) barIcon.getModel()).getResourceURI()),
                "2.0 icons swapped to carplay_badge_20.png");
            check("".equals(SoundProcessingProfiles.formatAudioBadge()),
                "text badge suppressed on 2.0 when graphical badge is active");

            /* Missing PNG fallback: if 2.0 PNG is absent, drawer hides badge cleanly and text falls back to [2.0]! */
            DolbyAtmosIcon.setIconPathForTest(SoundProcessingProfiles.FMT_2_0, "/nonexistent/carplay_badge_20.png");
            EntertainmentDrawerFormatBadge.syncVisibilityFromCurrentState();
            check(!hdrIcon.isVisible() && !barIcon.isVisible(),
                "missing 2.0 PNG hides graphical drawer badges");
            check(hdrCols.gaps[4] == 0 && barCols.gaps[3] == 0 && barCols.gaps[4] == 15,
                "exact stock gaps restored when format PNG missing");
            check("[2.0] ".equals(SoundProcessingProfiles.formatAudioBadge()),
                "ASCII [2.0] fallback returned when 2.0 PNG missing");
            DolbyAtmosIcon.setIconPathForTest(SoundProcessingProfiles.FMT_2_0, staticPng20.getPath());

            /* Back to 5.1.2 then CarPlay disconnect -> icons swap back to 30px DD, then immediately hide! */
            SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_5_1_2);
            drain();
            check(hdrIcon.isVisible() && barIcon.isVisible() && barIcon.getPreferredWidth() == 30,
                "Dolby Atmos 30px icons re-appear on FMT_5_1_2");
            SoundProcessingProfiles.onCarPlayConnected(false);
            drain();
            check(!hdrIcon.isVisible() && !barIcon.isVisible(), "format icons hidden on disconnect");
            check(hdrCols.gaps[4] == 0 && barCols.gaps[3] == 0 && barCols.gaps[4] == 15,
                "exact stock gaps restored on disconnect");
        } finally {
            DolbyAtmosIcon.setIconPathForTest(null);
            EntertainmentDrawerFormatBadge.resetForTest();
            CarPlaySettingsUi.resetAmp512ForTest();
            SoundProcessingProfiles.resetForTest();
        }
    }

    private static void testReviewRegressionGuards() throws Exception {
        /* H7: Cold boot reads General Sound processing=0 directly from Tone storage even before CarPlaySettingsUi.boot(). */
        SoundProcessingProfiles.resetForTest();
        store.clear();
        store.put(Integer.valueOf(1008), Integer.valueOf(0));
        Object prevCmFw = field(CarPlaySettingsUi.class, "fw").get(null);
        field(CarPlaySettingsUi.class, "fw").set(null, null);
        try {
            SoundProcessingProfiles.setFramework(framework);
            check(SoundProcessingProfiles.getGeneralSoundProcessing() == 0,
                "H7: cold boot must read persisted General Sound processing=0 when CarPlaySettingsUi.fw is null");
        } finally {
            field(CarPlaySettingsUi.class, "fw").set(null, prevCmFw);
        }

        /* Re-arm test environment cleanly for H5/H8/H11/M2/M3/M4/L19. */
        store.clear();
        setup();
        CarPlaySettingsUi.setAmp512ForTest(true);
        CarPlaySettingsUi.selectSpatial(CarPlaySettingsUi.SPATIAL_ON);
        CarPlaySettingsUi.select(CarPlaySettingsUi.LEVEL_OFF);
        drain();

        /* H5: Transient disconnect -> reconnect while audio focus stays held must return to CarPlay profile. */
        SoundProcessingProfiles.onCarPlayConnected(true);
        SoundProcessingProfiles.onAudioFocusSourceChanged(true);
        SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_5_1_2);
        drain();
        check(SoundProcessingProfiles.getActiveProfile() == SoundProcessingProfiles.PROFILE_CP_5_1_2,
            "H5 setup: active profile is CarPlay 5.1.2");
        SoundProcessingProfiles.onCarPlayConnected(false);
        drain();
        check(SoundProcessingProfiles.getActiveProfile() == SoundProcessingProfiles.PROFILE_GENERAL,
            "H5: disconnect drops to General");
        SoundProcessingProfiles.onCarPlayConnected(true);
        drain();
        check(SoundProcessingProfiles.getActiveProfile() == SoundProcessingProfiles.PROFILE_CP_2_0,
            "H5: reconnect with focus still held immediately re-enters CarPlay profile (not stranded in General)");

        /* H11: Disabling Spatial Audio while paused on 5.1.2 immediately switches active profile to CarPlay 2.0. */
        SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_5_1_2);
        drain();
        check(SoundProcessingProfiles.getActiveProfile() == SoundProcessingProfiles.PROFILE_CP_5_1_2,
            "H11 setup: active profile 5.1.2");
        CarPlaySettingsUi.selectSpatial(CarPlaySettingsUi.SPATIAL_OFF);
        drain();
        check(SoundProcessingProfiles.getActiveProfile() == SoundProcessingProfiles.PROFILE_CP_2_0,
            "H11: disabling Spatial Audio while paused switches active profile to CarPlay 2.0");
        CarPlaySettingsUi.selectSpatial(CarPlaySettingsUi.SPATIAL_ON);
        drain();

        /* H8: Rapid Surround rotary turns with delayed MOST reply must not overshoot;
         *     and 350ms reconcile must re-send dropped commands. */
        SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_2_0);
        drain();
        final List<Integer> delayedDeltas = new ArrayList<Integer>();
        RangeListener prevRangeListener = null;
        surroundLevelModel.setRangeListener(proxy(RangeListener.class, (o, m, a) -> {
            if (m.getName().equals("increment")) delayedDeltas.add((Integer) a[1]);
            else if (m.getName().equals("decrement")) delayedDeltas.add(Integer.valueOf(-((Integer) a[1]).intValue()));
            return null; /* simulate delayed MOST: do NOT echo setValue immediately! */
        }));
        SoundProcessingProfiles.setCp20Surround(1);
        drain();
        SoundProcessingProfiles.setCp20Surround(2);
        drain();
        SoundProcessingProfiles.setCp20Surround(3);
        drain();
        check(delayedDeltas.size() == 3 && delayedDeltas.get(0).intValue() == 1
                && delayedDeltas.get(1).intValue() == 1 && delayedDeltas.get(2).intValue() == 1,
            "H8: 3 rapid rotary clicks send [+1, +1, +1] relative to in-flight target, got " + delayedDeltas);
        /* Delayed reply for click #1 arrives (value=1) while target=3 is still in-flight: must NOT overshoot! */
        surroundLevelModel.setValue(1);
        drain();
        check(delayedDeltas.size() == 3,
            "H8: delayed MOST reply during in-flight window must not stack extra deltas, got " + delayedDeltas);
        /* When follow-up reconcile fires (amp still stuck at 1), it sends exact missing +2! */
        call(SoundProcessingProfiles.class, "applyDesiredOnHmiThread", new Class[]{ boolean.class }, Boolean.TRUE);
        check(delayedDeltas.size() == 4 && delayedDeltas.get(3).intValue() == 2,
            "H8: reconcile after dropped commands sends exact missing +2, got " + delayedDeltas);

        /* M4: Bipolar -9..+9 surround value captured before real limits arrive must not clamp to 0. */
        SoundProcessingProfiles.resetForTest();
        SoundProcessingProfiles.setFramework(framework);
        SoundControlUi.updateAmplifier(4);
        surroundLevelModel.setValue(-5);
        check(SoundProcessingProfiles.getGeneralSurround() == 0,
            "M4 pre-limits: clamped by default 0..9 getter while raw -5 is retained internally");
        surroundLevelModel.setLimits(-9, 9, 1, 0);
        drain();
        check(SoundProcessingProfiles.getSurroundMin() == -9 && SoundProcessingProfiles.getGeneralSurround() == -5,
            "M4 post-limits: raw -5 preserved once real -9..+9 limits arrive, got " + SoundProcessingProfiles.getGeneralSurround());

        /* M2: Multi-breadcrumb TitleBarWidget (2-slot ChoiceModel + secondary crumb) preserved & restored. */
        ScreenWidgetEVO tbScreen = new ScreenWidgetEVO(1000017);
        TitleBarWidget tb = new TitleBarWidget();
        LabelController titleLbl = new LabelController();
        titleLbl.setTextIds(new int[]{ 50001 });
        LabelController crumb0 = new LabelController();
        crumb0.setTextIds(new int[]{ 60001, 60002 });
        LabelController crumb1 = new LabelController();
        crumb1.setTextIds(new int[]{ 60003 });
        field(TitleBarWidget.class, "titleWidgets").set(tb, Collections.singletonList(titleLbl));
        field(TitleBarWidget.class, "breadcrumbWidgets").set(tb, java.util.Arrays.asList(crumb0, crumb1));
        tbScreen.add(tb);
        int[][] savedCrumbs = CarPlaySettingsUi.getScreenBreadcrumbTextIds(tbScreen);
        CarPlaySettingsUi.updateScreenTitleAndBreadcrumb(tbScreen, 70001, 70002);
        check(crumb0.getTextIds().length == 2 && crumb0.getTextIds()[0] == 70002 && crumb0.getTextIds()[1] == 70002,
            "M2: 2-slot breadcrumb filled across both ChoiceModel slots");
        check(crumb1.getTextIds().length == 1 && crumb1.getTextIds()[0] == 70002,
            "M2: secondary Media/Radio breadcrumb updated");
        CarPlaySettingsUi.restoreScreenTitleAndBreadcrumbs(tbScreen, 50001, savedCrumbs);
        check(crumb0.getTextIds().length == 2 && crumb0.getTextIds()[0] == 60001 && crumb0.getTextIds()[1] == 60002
                && crumb1.getTextIds()[0] == 60003 && titleLbl.getTextIds()[0] == 50001,
            "M2: multi-breadcrumb TitleBarWidget restored bit-for-bit");

        /* M3: ToneScreenFactory & CarPlaySettingsUi.Factory serve localized strings from
         * lang_data.zip (AbstractScreenFactory.stringResources) whenever present, and fall back
         * to English when absent. */
        String toneAlt = (String) call(toneFactory, "getAltText", new Class[]{ int.class },
            Integer.valueOf(SoundControlUi.TEXT_SURROUND_LABEL));
        int toneAltSt = ((Integer) call(toneFactory, "getAltTextStatus", new Class[]{ int.class },
            Integer.valueOf(SoundControlUi.TEXT_SURROUND_LABEL))).intValue();
        check("Sound processing".equals(toneAlt) && toneAltSt == 8,
            "M3: SoundControlUi.Factory.getAltText serves Sound processing in Small Stage");
        String spGenFb = (String) call(toneFactory, "getText", new Class[]{ int.class },
            Integer.valueOf(1001010));
        int spGenSt = ((Integer) call(toneFactory, "getTextStatus", new Class[]{ int.class },
            Integer.valueOf(1001010))).intValue();
        check("General".equals(spGenFb) && spGenSt == 8,
            "M3: SoundControlUi.Factory falls back to English when lang_data.zip has no slot 1010");

        java.lang.reflect.Field srField = field(
            Class.forName("de.audi.atip.hmi.view.AbstractScreenFactory"), "stringResources");
        Object oldToneSr = srField.get(toneFactory);
        try {
            String[] ukTone = new String[1041];
            byte[] ukToneFl = new byte[1041];
            for (int i = 0; i < ukTone.length; i++) ukTone[i] = "";
            ukTone[1010] = "\u0417\u0430\u0433\u0430\u043b\u044c\u043d\u0438\u0439";
            ukToneFl[1010] = 8;
            ukTone[1025] = "\u0415\u0444\u0435\u043a\u0442 \u0432\u0438\u0441\u043e\u0442\u0438";
            ukToneFl[1025] = 8;
            srField.set(toneFactory, new de.esolutions.fw.util.commons.ByteArrayData(ukTone, null, ukToneFl));
            String locGen = (String) call(toneFactory, "getText", new Class[]{ int.class }, Integer.valueOf(1001010));
            String locHeight = (String) call(toneFactory, "getAltText", new Class[]{ int.class }, Integer.valueOf(1001025));
            check("\u0417\u0430\u0433\u0430\u043b\u044c\u043d\u0438\u0439".equals(locGen),
                "Localized lang_data.zip text must win over English fallback for 1001010, got: " + locGen);
            check("\u0415\u0444\u0435\u043a\u0442 \u0432\u0438\u0441\u043e\u0442\u0438".equals(locHeight),
                "Localized lang_data.zip text must win in getAltText for 1001025, got: " + locHeight);
        } finally {
            srField.set(toneFactory, oldToneSr);
        }

        Object cmLocFactory = CarPlaySettingsUi.newFactory(framework);
        Object oldCmSr = srField.get(cmLocFactory);
        try {
            String[] ukCm = new String[1579];
            byte[] ukCmFl = new byte[1579];
            for (int i = 0; i < ukCm.length; i++) ukCm[i] = "";
            ukCm[1567] = "\u0412\u0456\u0434\u0442\u0432\u043e\u0440\u044e\u0432\u0430\u0442\u0438 Dolby Atmos 5.1.2";
            ukCmFl[1567] = 8;
            ukCm[1569] = "\u041e\u043d\u043e\u0432\u0438\u0442\u0438 \u0441\u043f\u0438\u0441\u043e\u043a \u0434\u043e\u0434\u0430\u0442\u043a\u0456\u0432";
            ukCmFl[1569] = 8;
            srField.set(cmLocFactory, new de.esolutions.fw.util.commons.ByteArrayData(ukCm, null, ukCmFl));
            String loc512 = (String) call(cmLocFactory, "getText", new Class[]{ int.class },
                Integer.valueOf(CarPlaySettingsUi.TEXT_SPATIAL_HINT_512));
            String locRef = (String) call(cmLocFactory, "getAltText", new Class[]{ int.class },
                Integer.valueOf(CarPlaySettingsUi.TEXT_FAV_REFRESH));
            check(ukCm[1567].equals(loc512),
                "Localized 5.1.2 Spatial hint must win over English fallback, got: " + loc512);
            check(ukCm[1569].equals(locRef),
                "Localized Assign App Refresh label must win over English fallback, got: " + locRef);
        } finally {
            srField.set(cmLocFactory, oldCmSr);
        }

        /* L19: Bose (amp=17) enabling General DSP with generalThreeD=0 sends ThreeD=1 instead of flat bypass. */
        SoundProcessingProfiles.resetForTest();
        SoundProcessingProfiles.setFramework(framework);
        sentThreeD.clear();
        SoundControlUi.updateAmplifier(17);
        SoundProcessingProfiles.setGeneralThreeD(SoundProcessingProfiles.HEIGHT_OFF);
        sentThreeD.clear();
        SoundProcessingProfiles.setGeneralSoundProcessing(1);
        drain();
        check(!sentThreeD.isEmpty() && sentThreeD.get(sentThreeD.size() - 1).intValue() == SoundProcessingProfiles.HEIGHT_LOW,
            "L19: Bose enabling General DSP with ThreeD=0 must activate ThreeD=1, got " + sentThreeD);

        /* Sound -> CarPlay settings -> Back skips cMMAIN via HK_RETURN (1741) once; normal CM entry does not. */
        {
            Object cmFactory = CarPlaySettingsUi.newFactory(framework);
            ScreenWidgetEVO aboutScreen = new ScreenWidgetEVO(2500140);
            ContainerController aboutMain = new ContainerController();
            aboutMain.add(new MenuController());
            aboutScreen.add(aboutMain, 1);
            call(cmFactory, "installAboutToneReturnSentinel", new Class[]{ Screen.class }, aboutScreen);
            AbstractWidget aboutSentinel = aboutMain.getChild(aboutMain.getChildrenSize() - 1);

            ScreenWidgetEVO cmMainScreen = new ScreenWidgetEVO(2500005);
            ContainerController cmMainArea = new ContainerController();
            cmMainScreen.add(cmMainArea, 1);
            call(cmFactory, "installCmMainToneReturnSentinel", new Class[]{ Screen.class, int.class }, cmMainScreen, 0);
            AbstractWidget cmSentinel = cmMainArea.getChild(cmMainArea.getChildrenSize() - 1);

            firedSmEvents.clear();
            CarPlaySettingsUi.markEnteredFromTone();
            aboutSentinel.connected(null);
            aboutSentinel.disconnecting();
            cmSentinel.connected(null);
            drain();
            check(firedSmEvents.size() == 1 && firedSmEvents.get(0).intValue() == 1741,
                "Back from Sound->CarPlay settings must fire HK_RETURN (1741) once to skip cMMAIN, got " + firedSmEvents);

            /* Second entry from Connection Manager (without markEnteredFromTone) must NOT fire HK_RETURN. */
            firedSmEvents.clear();
            aboutSentinel.connected(null);
            aboutSentinel.disconnecting();
            cmSentinel.connected(null);
            drain();
            check(firedSmEvents.isEmpty(),
                "Normal CM->CarPlay settings->Back must stay on cMMAIN, got " + firedSmEvents);
        }

        /* Cancelled reconcileTimer must be replaced cleanly on next follow-up reconcile. */
        {
            java.lang.reflect.Field fLock = SoundProcessingProfiles.class.getDeclaredField("LOCK");
            fLock.setAccessible(true);
            java.lang.reflect.Field fTimer = SoundProcessingProfiles.class.getDeclaredField("reconcileTimer");
            fTimer.setAccessible(true);
            java.lang.reflect.Field fTask = SoundProcessingProfiles.class.getDeclaredField("pendingReconcileTask");
            fTask.setAccessible(true);
            java.lang.reflect.Method mSched = SoundProcessingProfiles.class.getDeclaredMethod("scheduleFollowUpReconcileLocked");
            mSched.setAccessible(true);
            java.util.Timer dead = new java.util.Timer(true);
            dead.cancel();
            try {
                synchronized (fLock.get(null)) {
                    java.util.Timer prev = (java.util.Timer) fTimer.get(null);
                    if (prev != null) prev.cancel();
                    fTimer.set(null, dead);
                    mSched.invoke(null);
                    check(fTimer.get(null) != dead && fTimer.get(null) != null,
                        "cancelled reconcileTimer must be replaced");
                    check(fTask.get(null) != null,
                        "scheduleFollowUpReconcileLocked must recover after cancelled timer");
                }
            } finally {
                synchronized (fLock.get(null)) {
                    java.util.Timer live = (java.util.Timer) fTimer.get(null);
                    if (live != null) live.cancel();
                    fTimer.set(null, null);
                    fTask.set(null, null);
                }
            }
        }

        /* CarPlay-before-General telemetry must NOT poison unset General 3D/Surround on return to Radio/Media. */
        {
            SoundProcessingProfiles.resetForTest();
            store.clear();
            SoundProcessingProfiles.setFramework(framework);
            SoundControlUi.updateAmplifier(4);
            CarPlaySettingsUi.setAmp512ForTest(false);
            CarPlaySettingsUi.selectSpatial(CarPlaySettingsUi.SPATIAL_ON);
            drain();
            clearSent();

            /* CarPlay connects & takes focus BEFORE any General amp telemetry arrives:
             * stock 5.1 CarPlay 2.0 forces Surround=min(0) and 3D=Off(0). */
            SoundProcessingProfiles.onCarPlayConnected(true);
            SoundProcessingProfiles.onAudioFocusSourceChanged(true);
            SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_2_0);
            drain();
            check(ampThreeD == SoundProcessingProfiles.HEIGHT_OFF,
                "poison setup: stock 5.1 CarPlay 2.0 set amp 3D=0");

            /* Return to Radio (General): must NOT re-send 3D=0 or capture CarPlay's 0 into generalThreeD. */
            clearSent();
            SoundProcessingProfiles.onAudioFocusSourceChanged(false);
            drain();
            check(sentThreeD.isEmpty(),
                "returning to General with unset generalThreeD must not actively force CarPlay's 3D=0, got " + sentThreeD);
            int rawGen3d = ((Integer) field(SoundProcessingProfiles.class, "generalThreeD").get(null)).intValue();
            int unset = ((Integer) field(SoundProcessingProfiles.class, "UNSET").get(null)).intValue();
            check(rawGen3d == unset,
                "CarPlay's 3D=0 must not be captured into generalThreeD, got " + rawGen3d);
            /* Delayed echo of 0 arriving on General must also not capture generalThreeD. */
            threeDModel.setValue(0);
            drain();
            rawGen3d = ((Integer) field(SoundProcessingProfiles.class, "generalThreeD").get(null)).intValue();
            check(rawGen3d == unset,
                "delayed 3D=0 echo after CarPlay must not poison generalThreeD, got " + rawGen3d);
        }

        /* Late threeDModel creation: if 5.1.2 profile activates before ThreeDMode creates MODEL_THREE_D,
         * creating the model + attaching its ChoiceListener must still deliver 3D=HEIGHT_LOW asynchronously. */
        {
            SoundProcessingProfiles.resetForTest();
            store.clear();
            SoundProcessingProfiles.setFramework(framework);
            SoundControlUi.updateAmplifier(4);
            CarPlaySettingsUi.setAmp512ForTest(true);
            CarPlaySettingsUi.selectSpatial(CarPlaySettingsUi.SPATIAL_ON);
            ChoiceModel savedTd = threeDModel;
            field(SoundControlUi.class, "threeDModel").set(null, null);
            try {
                clearSent();
                SoundProcessingProfiles.onCarPlayConnected(true);
                SoundProcessingProfiles.onAudioFocusSourceChanged(true);
                SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_5_1_2);
                drain();
                check(sentThreeD.isEmpty(), "late threeDModel setup: skipped while threeDModel is null");

                /* Stock ThreeDMode constructor creates MODEL_THREE_D, then calls setChoiceListener before drain(). */
                Object lateBank = SoundControlUi.newBank();
                call(lateBank, "createModel", new Class[]{ int.class }, SoundControlUi.MODEL_THREE_D % 100000);
                ChoiceModel lateTd = (ChoiceModel) field(SoundControlUi.class, "threeDModel").get(null);
                lateTd.setChoiceListener(proxy(ChoiceListener.class, (o, m, a) -> {
                    if (m.getName().equals("itemSelected")) {
                        int v = ((Integer) a[1]).intValue();
                        sentThreeD.add(Integer.valueOf(v));
                        ampThreeD = v;
                        lateTd.setValue(v);
                    }
                    return null;
                }));
                drain();
                check(sentThreeD.size() == 1 && sentThreeD.get(0).intValue() == SoundProcessingProfiles.HEIGHT_LOW,
                    "late threeDModel creation must deliver 5.1.2 HEIGHT_LOW(1) asynchronously, got " + sentThreeD);
            } finally {
                field(SoundControlUi.class, "threeDModel").set(null, savedTd);
            }
        }

        /* Unknown ampSurroundOn (#312): synthetic model init (1) must NOT mark ampSurroundOnKnown,
         * enabling General 3D sends SurroundOnOff=1 once even with no echo, does not spam on
         * subsequent switches, and a later amp report of 0 reconciles back to 1. */
        {
            SoundProcessingProfiles.resetForTest();
            store.clear();
            SoundProcessingProfiles.setFramework(framework);
            Object freshBank = SoundControlUi.newBank();
            field(SoundControlUi.class, "surroundModel").set(null, null);
            call(freshBank, "createModel", new Class[]{ int.class }, SoundControlUi.MODEL_SURROUND % 100000);
            ChoiceModel freshSm = (ChoiceModel) field(SoundControlUi.class, "surroundModel").get(null);
            freshSm.setChoiceListener(proxy(ChoiceListener.class, (o, m, a) -> {
                if (m.getName().equals("itemSelected")) sentSurroundOnOff.add((Integer) a[1]);
                return null;
            }));
            surroundModel = freshSm;
            boolean knownAfterInit = ((Boolean) field(SoundProcessingProfiles.class, "ampSurroundOnKnown").get(null)).booleanValue();
            check(!knownAfterInit, "synthetic surroundModel.setValue(1) must not mark ampSurroundOnKnown");

            SoundControlUi.updateAmplifier(4);
            drain();
            clearSent();
            SoundProcessingProfiles.setGeneralThreeD(SoundProcessingProfiles.HEIGHT_HIGH);
            drain();
            check(sentSurroundOnOff.size() == 1 && sentSurroundOnOff.get(0).intValue() == 1,
                "unknown ampSurroundOn must send SurroundOnOff=1 once for General 3D=High, got " + sentSurroundOnOff);

            /* Second apply with no echo must NOT spam SurroundOnOff=1 again. */
            clearSent();
            SoundProcessingProfiles.onCarPlayConnected(true);
            SoundProcessingProfiles.onAudioFocusSourceChanged(true);
            SoundProcessingProfiles.onHookAudioFormat(SoundProcessingProfiles.FMT_2_0);
            drain();
            check(sentSurroundOnOff.isEmpty(),
                "unknown ampSurroundOn must not re-spam SurroundOnOff=1 after probe send, got " + sentSurroundOnOff);

            /* If the amp then reports 0 (stuck in Row 0), reconcile must send 1. */
            clearSent();
            field(SoundProcessingProfiles.class, "surroundOnCmdSentAtMs").setLong(null, 0L);
            freshSm.setValue(0);
            drain();
            check(sentSurroundOnOff.size() == 1 && sentSurroundOnOff.get(0).intValue() == 1,
                "amp reporting SurroundOnOff=0 while desired=on must reconcile to 1, got " + sentSurroundOnOff);
        }

        CarPlaySettingsUi.resetAmp512ForTest();
        SoundProcessingProfiles.resetForTest();
    }

    public static void main(String[] args) throws Exception {
        setup();
        testEnvAndSpatialFormatPolicy();
        testZeroDropoutTransitionsAndGeneralFallback();
        testSubmenuNavigationAndAdaptiveLabels();
        testEntertainmentDrawerAudioFormatBadge();
        testDolbyAtmosBadgesAndLiveDrawer();
        testReviewRegressionGuards();
        System.out.println("SoundProcessingProfilesTest: PASS (" + checks
            + " checks; 4 profiles, zero-dropout transitions, General fallback, mutual exclusion, 2-level OEM submenu, drawer format badge, Dolby Atmos logos & review regression guards)");
    }
}
