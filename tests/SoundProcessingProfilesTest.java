import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.connectivity.CarPlaySettingsUi;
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
import de.audi.atip.hmi.view.Screen;
import de.audi.atip.log.LogChannel;
import de.audi.atip.log.LogChannelFactory;
import de.audi.atip.model.ICoreToneModelBank;
import de.audi.atip.storage.IStorageAccess;
import de.esolutions.hmi.widgets.audi.base.AbstractWidget;
import de.esolutions.hmi.widgets.audi.base.eal.IWrappedFont;
import de.esolutions.hmi.widgets.audi.evo.ScreenWidgetEVO;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.CompositeRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.widgets.ContainerController;
import de.esolutions.hmi.widgets.audi.evo.widgets.LabelController;
import de.esolutions.hmi.widgets.audi.evo.widgets.TitleBarWidget;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController;
import java.io.File;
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
        /* Simulate amp reporting 0..9 range, Surround=5, 3D=Med(2) while on Radio (General). */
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

        /* On external_512, CarPlay settings renders Spatial Audio as 3-choice combo with wire mapping 0/2/1. */
        CarPlaySettingsUi.setAmp512ForTest(true);
        check(CarPlaySettingsUi.audioFormatToWire(CarPlaySettingsUi.AUDIO_FORMAT_STEREO) == 0, "512 stereo wire=0");
        check(CarPlaySettingsUi.audioFormatToWire(CarPlaySettingsUi.AUDIO_FORMAT_5_1) == 2, "512 5.1-cap wire=2");
        check(CarPlaySettingsUi.audioFormatToWire(CarPlaySettingsUi.AUDIO_FORMAT_5_1_2) == 1, "512 atmos wire=1");

        ScreenWidgetEVO cmScreen = new ScreenWidgetEVO(2500140);
        MenuController cmMenu = new MenuController();
        ContainerController cmMain = new ContainerController();
        cmMain.add(cmMenu);
        cmScreen.add(cmMain, 1);
        Object cmFactory = CarPlaySettingsUi.newFactory(framework);
        call(cmFactory, "buildCarPlaySettingsScreen", new Class[]{ Screen.class, int.class }, cmScreen, 0);
        MenuItemController spatial512 = (MenuItemController) cmScreen.findViews(CarPlaySettingsUi.MODEL_SPATIAL)[0];
        check(spatial512.getType() == MenuItemController.TYPE_COMBO_BOX, "512 Spatial Audio must be 3-choice combo");
        check(spatial512.getTextIds() != null && spatial512.getTextIds().length == 3, "512 Spatial Audio must have 3 choices");

        /* On external 5.1, wire mapping is 0/1 and Spatial Audio stays checkbox. */
        CarPlaySettingsUi.setAmp512ForTest(false);
        check(CarPlaySettingsUi.audioFormatToWire(CarPlaySettingsUi.AUDIO_FORMAT_STEREO) == 0, "51 stereo wire=0");
        check(CarPlaySettingsUi.audioFormatToWire(CarPlaySettingsUi.AUDIO_FORMAT_5_1) == 1, "51 on wire=1");
        ScreenWidgetEVO cmScreen51 = new ScreenWidgetEVO(2500140);
        MenuController cmMenu51 = new MenuController();
        ContainerController cmMain51 = new ContainerController();
        cmMain51.add(cmMenu51);
        cmScreen51.add(cmMain51, 1);
        call(cmFactory, "buildCarPlaySettingsScreen", new Class[]{ Screen.class, int.class }, cmScreen51, 0);
        MenuItemController spatial51 = (MenuItemController) cmScreen51.findViews(CarPlaySettingsUi.MODEL_SPATIAL)[0];
        check(spatial51.getType() == MenuItemController.TYPE_CHECKBOX, "5.1 Spatial Audio must remain checkbox");
    }

    static void testZeroDropoutTransitionsAndGeneralFallback() throws Exception {
        CarPlaySettingsUi.setAmp512ForTest(true);
        CarPlaySettingsUi.selectAudioFormat(CarPlaySettingsUi.AUDIO_FORMAT_5_1_2);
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

        /* Configure per-profile targets. */
        SoundProcessingProfiles.setCp20Surround(4);
        SoundProcessingProfiles.setCp20Height(SoundProcessingProfiles.HEIGHT_LOW);
        SoundProcessingProfiles.setCp51Surround(2);
        SoundProcessingProfiles.setCp51Height(SoundProcessingProfiles.HEIGHT_MED);
        SoundProcessingProfiles.setCp512Height(SoundProcessingProfiles.HEIGHT_HIGH);
        drain();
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
        check(ampSurroundLevel == 0 && ampThreeD == SoundProcessingProfiles.HEIGHT_HIGH, "5.1.2 forces surr=0 & height=High");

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
        check(ampThreeD == SoundProcessingProfiles.HEIGHT_HIGH, "5.1.2 Height applied after DSP On");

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
        CarPlaySettingsUi.selectAudioFormat(CarPlaySettingsUi.AUDIO_FORMAT_5_1_2);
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

        /* Open CarPlay 2.0 page: ML Height enabled when UpMix=Normal, Surround disabled. */
        call(nav, "openProfilePage", new Class[]{ int.class, int.class }, Integer.valueOf(3), Integer.valueOf(1009921));
        check(menu.getChildrenSize() == 3, "CarPlay 2.0 has 3 rows (UpMix, Surround, ML Height)");
        MenuItemController cp20Surr = (MenuItemController) menu.getChild(1);
        MenuItemController cp20Ht = (MenuItemController) menu.getChild(2);
        check(!cp20Surr.isEnabled(), "CarPlay 2.0 Surround disabled while UpMix=Normal");
        check(cp20Ht.isEnabled(), "CarPlay 2.0 ML Height enabled while UpMix=Normal");
        check("ML Height".equals(call(toneFactory, "getText", new Class[]{ int.class }, Integer.valueOf(cp20Ht.getLabelId()))),
            "5.1.2 CarPlay 2.0 height label must be ML Height");

        /* Flip UpMix -> Off: Surround enables, ML Height disables on external_512. */
        CarPlaySettingsUi.select(CarPlaySettingsUi.LEVEL_OFF);
        drain();
        check(cp20Surr.isEnabled(), "CarPlay 2.0 Surround enabled when UpMix=Off");
        check(cp20Surr.getType() == MenuItemController.TYPE_ROTARY, "CarPlay 2.0 Surround row must be native TYPE_ROTARY");
        check(cp20Surr.getModel() instanceof RangeModel, "CarPlay 2.0 Surround row must bind RangeModel");
        check(!cp20Ht.isEnabled(), "5.1.2 CarPlay 2.0 ML Height disabled when UpMix=Off");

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

        h.deinit();
        SoundProcessingProfiles.resetForTest();
    }

    public static void main(String[] args) throws Exception {
        setup();
        testEnvAndSpatialFormatPolicy();
        testZeroDropoutTransitionsAndGeneralFallback();
        testSubmenuNavigationAndAdaptiveLabels();
        testEntertainmentDrawerAudioFormatBadge();
        System.out.println("SoundProcessingProfilesTest: PASS (" + checks
            + " checks; 4 profiles, zero-dropout transitions, General fallback, mutual exclusion, 2-level OEM submenu, drawer format badge)");
    }
}
