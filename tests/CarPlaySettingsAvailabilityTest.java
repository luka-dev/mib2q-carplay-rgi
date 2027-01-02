import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.core.CarPlayApp;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.HMIService;
import de.audi.atip.hmi.event.EventDispatcher;
import de.audi.atip.hmi.event.RunnableEvent;
import de.audi.atip.hmi.model.AbstractModelBank;
import de.audi.atip.hmi.model.ChoiceModel;
import de.audi.atip.hmi.view.HMIView;
import de.audi.atip.hmi.view.Screen;
import de.audi.atip.log.LogChannel;
import de.audi.atip.log.LogChannelFactory;
import de.esolutions.hmi.widgets.audi.base.AbstractWidget;
import de.esolutions.hmi.widgets.audi.base.eal.IWrappedFont;
import de.esolutions.hmi.widgets.audi.evo.ScreenWidgetEVO;
import de.esolutions.hmi.widgets.audi.evo.widgets.ContainerController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemIndex;
import java.lang.reflect.*;
import java.util.ArrayList;
import java.util.List;

/** Real shipping screen builder/models and stock CN/US/EU widgets, without native graphics.
 * The framework event queue and fonts are substituted; no installed settings are written. */
public final class CarPlaySettingsAvailabilityTest {
    static final Class<?> UI = CarPlaySettingsUi.class;
    static final LogChannel LOG = new LogChannel() {
        public void log(int a,String b,Object c,Object d,Object e,Object f,long g,long h,long i,int j,Throwable k) {}
        public void log(int a,int b,Object c,Object d,Object e,Object f,long g,long h,long i,int j,Throwable k) {}
    };
    static final List<RunnableEvent> events = new ArrayList<RunnableEvent>();
    static boolean onHmiThread;
    static IFrameworkAccess framework;
    static ChoiceModel spatial, upmix;
    static void check(boolean b, String message) { if (!b) throw new AssertionError(message); }
    static Field field(Class<?> c, String name) throws Exception {
        while (c != null) {
            try { Field f=c.getDeclaredField(name); f.setAccessible(true); return f; }
            catch (NoSuchFieldException e) { c=c.getSuperclass(); }
        }
        throw new NoSuchFieldException(name);
    }
    static void put(Class<?> c,Object target,String name,Object value) throws Exception { field(c,name).set(target,value); }
    static Object invoke(Object target, String name, Class<?>[] types, Object... args) throws Exception {
        Method m=(target == null ? UI : target.getClass()).getDeclaredMethod(name,types);
        m.setAccessible(true); return m.invoke(target,args);
    }
    @SuppressWarnings("unchecked")
    static <T> T proxy(Class<T> c, InvocationHandler h) {
        return (T)Proxy.newProxyInstance(c.getClassLoader(),new Class[]{c},h);
    }
    static void setup() throws Exception {
        EventDispatcher dispatcher=proxy(EventDispatcher.class,(o,m,a)-> {
            if (m.getName().equals("isDispatchThread")) return onHmiThread;
            if (m.getName().equals("postEvent")) { events.add((RunnableEvent)a[0]); return null; }
            throw new AssertionError(m.getName());
        });
        HMIService hmi=proxy(HMIService.class,(o,m,a)-> {
            if (m.getName().equals("getEventDispatcher")) return dispatcher;
            if (m.getName().equals("getModel") && ((Integer)a[0]).intValue()==CarPlaySettingsUi.MODEL_WIRED_REMINDER_ONLY) {
                return field(UI,"wiredReminderOnlyModel").get(null);
            }
            throw new AssertionError(m.getName());
        });
        framework=proxy(IFrameworkAccess.class,(o,m,a)-> {
            if (m.getName().equals("getLogChannel")) return LOG;
            if (m.getName().equals("getHMIService")) return hmi;
            if (m.getName().equals("getLanguageMgr")) return proxy(de.audi.atip.i18n.ILanguageManager.class,(x,method,args)->
                new de.audi.atip.i18n.Language(-1,"en_US","en","English",0,java.util.Locale.US));
            if (m.getReturnType()==int.class) return 1;
            if (m.getReturnType()==boolean.class) return false;
            throw new AssertionError(m.getName());
        });
        AbstractWidget.setFrameworkAccess(framework);
        AbstractModelBank.initLogging(proxy(LogChannelFactory.class,(o,m,a)->LOG));
        // Rendering is outside this host test; the actual screen builder still runs.
        IWrappedFont[][] fonts=new IWrappedFont[7][];
        for(int i=0;i<fonts.length;i++) fonts[i]=new IWrappedFont[0];
        put(Class.forName("de.audi.tghu.connectivity.hmi.evohigh.FontFactory"),null,"fontArrays",fonts);
        put(UI,null,"fw",framework);
        put(UI,null,"pendingSpatial",1);
        put(UI,null,"pendingUpmixChoice",2);
        Object bank=CarPlaySettingsUi.newBank();
        invoke(bank,"createModel",new Class[]{int.class},500);
        invoke(bank,"createModel",new Class[]{int.class},501);
        invoke(bank,"createModel",new Class[]{int.class},525);
        invoke(bank,"createModel",new Class[]{int.class},526);
        invoke(bank,"createModel",new Class[]{int.class},527);
        invoke(bank,"createModel",new Class[]{int.class},535);
        invoke(bank,"createModel",new Class[]{int.class},536);
        ChoiceModel wiredRem=(ChoiceModel)field(UI,"wiredReminderOnlyModel").get(null);
        check(wiredRem!=null && wiredRem.getValue()==1,"wiredReminderOnlyModel must default ON");
        wiredRem.itemSelected(0,0);
        check(!CarPlaySettingsUi.isWiredReminderOnly() && wiredRem.getValue()==0,"itemSelected(0) must disable wired reminder filter");
        wiredRem.itemSelected(1,0);
        check(CarPlaySettingsUi.isWiredReminderOnly() && wiredRem.getValue()==1,"itemSelected(1) must re-enable wired reminder filter");
        spatial=(ChoiceModel)field(UI,"spatialModel").get(null);
        upmix=(ChoiceModel)field(UI,"upmixModel").get(null);
        ChoiceModel mapView=(ChoiceModel)field(UI,"altMapViewModel").get(null);
        check(mapView!=null && mapView.getValue()==CarPlaySettingsUi.ALT_MAP_VIEW_COMPLEMENTARY,"altMapViewModel must default to Complementary");
        CarPlaySettingsUi.showAltMapView(CarPlaySettingsUi.ALT_MAP_VIEW_SYNCHRONIZED);
        check(mapView.getValue()==CarPlaySettingsUi.ALT_MAP_VIEW_SYNCHRONIZED,"showAltMapView(1) must mirror to model");
        CarPlaySettingsUi.showAltMapView(99);
        check(mapView.getValue()==CarPlaySettingsUi.ALT_MAP_VIEW_COMPLEMENTARY,"invalid showAltMapView must clamp to Complementary");
        mapView.itemSelected(CarPlaySettingsUi.ALT_MAP_VIEW_SYNCHRONIZED,0);
        check(CarPlaySettingsUi.getAltMapView()==CarPlaySettingsUi.ALT_MAP_VIEW_SYNCHRONIZED,"itemSelected(1) must set Synchronized");
        check(mapView.getValue()==CarPlaySettingsUi.ALT_MAP_VIEW_SYNCHRONIZED,"model value must reflect Synchronized");
        mapView.itemSelected(99,0);
        check(CarPlaySettingsUi.getAltMapView()==CarPlaySettingsUi.ALT_MAP_VIEW_COMPLEMENTARY,"invalid itemSelected must clamp to Complementary");
        check(mapView.getValue()==CarPlaySettingsUi.ALT_MAP_VIEW_COMPLEMENTARY,"model value must clamp to Complementary");

        ChoiceModel altScale=(ChoiceModel)field(UI,"altScaleModel").get(null);
        check(altScale!=null && altScale.getValue()==CarPlaySettingsUi.ALT_SCALE_STANDARD,"altScaleModel must default to Standard");
        CarPlaySettingsUi.showAltScale(CarPlaySettingsUi.ALT_SCALE_BALANCED);
        check(altScale.getValue()==CarPlaySettingsUi.ALT_SCALE_BALANCED,"showAltScale(1) must mirror to model");
        CarPlaySettingsUi.showAltScale(99);
        check(altScale.getValue()==CarPlaySettingsUi.ALT_SCALE_STANDARD,"invalid showAltScale must clamp to Standard");
        altScale.itemSelected(CarPlaySettingsUi.ALT_SCALE_COMPACT,0);
        check(CarPlaySettingsUi.getAltScale()==CarPlaySettingsUi.ALT_SCALE_COMPACT,"itemSelected(2) must set Compact");
        check(altScale.getValue()==CarPlaySettingsUi.ALT_SCALE_COMPACT,"model value must reflect Compact");
        altScale.itemSelected(99,0);
        check(CarPlaySettingsUi.getAltScale()==CarPlaySettingsUi.ALT_SCALE_STANDARD,"invalid itemSelected must clamp to Standard");
        check(altScale.getValue()==CarPlaySettingsUi.ALT_SCALE_STANDARD,"model value must clamp to Standard");

        /* #196 Speed Limit Sign: Off (default) | On | Follow iPhone, sent as CMD_ALT_CFG byte 5. */
        ChoiceModel speedLimit=(ChoiceModel)field(UI,"altSpeedLimitModel").get(null);
        check(speedLimit!=null && speedLimit.getValue()==CarPlaySettingsUi.ALT_SPEED_LIMIT_OFF,"altSpeedLimitModel must default to Off");
        CarPlaySettingsUi.showAltSpeedLimit(CarPlaySettingsUi.ALT_SPEED_LIMIT_USER);
        check(speedLimit.getValue()==CarPlaySettingsUi.ALT_SPEED_LIMIT_USER,"showAltSpeedLimit(2) must mirror to model");
        CarPlaySettingsUi.showAltSpeedLimit(99);
        check(speedLimit.getValue()==CarPlaySettingsUi.ALT_SPEED_LIMIT_OFF,"invalid showAltSpeedLimit must clamp to Off");
        speedLimit.itemSelected(CarPlaySettingsUi.ALT_SPEED_LIMIT_ON,0);
        check(CarPlaySettingsUi.getAltSpeedLimit()==CarPlaySettingsUi.ALT_SPEED_LIMIT_ON,"itemSelected(1) must set On");
        check(speedLimit.getValue()==CarPlaySettingsUi.ALT_SPEED_LIMIT_ON,"model value must reflect On");
        speedLimit.itemSelected(-1,0);
        check(CarPlaySettingsUi.getAltSpeedLimit()==CarPlaySettingsUi.ALT_SPEED_LIMIT_OFF,"invalid itemSelected must clamp to Off");
        check(speedLimit.getValue()==CarPlaySettingsUi.ALT_SPEED_LIMIT_OFF,"model value must clamp to Off");
        /* The JAR puts the choice in byte 5 of the sticky CMD_ALT_CFG the hook replays. */
        CarPlaySettingsUi.selectAltSpeedLimit(CarPlaySettingsUi.ALT_SPEED_LIMIT_USER);
        byte[] altCfg=((byte[][])field(com.luka.carplay.bus.CarplayBus.class,"stickyOutbound")
            .get(com.luka.carplay.bus.CarplayBus.getInstance()))[com.luka.carplay.bus.CarplayBus.CMD_ALT_CFG];
        check(altCfg!=null && altCfg.length==7 && altCfg[5]==CarPlaySettingsUi.ALT_SPEED_LIMIT_USER,
            "CMD_ALT_CFG must carry Speed Limit Sign in byte 5");
        CarPlaySettingsUi.selectAltSpeedLimit(CarPlaySettingsUi.ALT_SPEED_LIMIT_OFF);

        /* #218 Traffic (experimental): Off (default) | On, sent as CMD_ALT_CFG byte 6. */
        ChoiceModel traffic=(ChoiceModel)field(UI,"altTrafficModel").get(null);
        check(traffic!=null && traffic.getValue()==CarPlaySettingsUi.ALT_TRAFFIC_OFF,"altTrafficModel must default to Off");
        CarPlaySettingsUi.showAltTraffic(CarPlaySettingsUi.ALT_TRAFFIC_ON);
        check(traffic.getValue()==CarPlaySettingsUi.ALT_TRAFFIC_ON,"showAltTraffic(1) must mirror to model");
        CarPlaySettingsUi.showAltTraffic(7);
        check(traffic.getValue()==CarPlaySettingsUi.ALT_TRAFFIC_OFF,"invalid showAltTraffic must clamp to Off");
        traffic.itemSelected(CarPlaySettingsUi.ALT_TRAFFIC_ON,0);
        check(CarPlaySettingsUi.getAltTraffic()==CarPlaySettingsUi.ALT_TRAFFIC_ON,"itemSelected(1) must set On");
        traffic.itemSelected(5,0);
        check(CarPlaySettingsUi.getAltTraffic()==CarPlaySettingsUi.ALT_TRAFFIC_OFF,"invalid itemSelected must clamp to Off");
        check(traffic.getValue()==CarPlaySettingsUi.ALT_TRAFFIC_OFF,"model value must clamp to Off");
        /* ...and Traffic in byte 6, after Speed Limit Sign. */
        CarPlaySettingsUi.selectAltTraffic(CarPlaySettingsUi.ALT_TRAFFIC_ON);
        altCfg=((byte[][])field(com.luka.carplay.bus.CarplayBus.class,"stickyOutbound")
            .get(com.luka.carplay.bus.CarplayBus.getInstance()))[com.luka.carplay.bus.CarplayBus.CMD_ALT_CFG];
        check(altCfg!=null && altCfg.length==7 && altCfg[5]==CarPlaySettingsUi.ALT_SPEED_LIMIT_OFF
            && altCfg[6]==CarPlaySettingsUi.ALT_TRAFFIC_ON, "CMD_ALT_CFG must carry Traffic in byte 6");
        CarPlaySettingsUi.selectAltTraffic(CarPlaySettingsUi.ALT_TRAFFIC_OFF);
    }
    static final class Fixture {
        final MenuController menu=new MenuController();
        final ScreenWidgetEVO screen=new ScreenWidgetEVO(2500140);
        final MenuItemController audio, mix;
        Fixture(int amp) throws Exception {
            put(UI,null,"amplifier",amp);
            ContainerController main=new ContainerController(); main.add(menu); screen.add(main,1);
            Object factory=CarPlaySettingsUi.newFactory(framework);
            invoke(factory,"buildCarPlaySettingsScreen",new Class[]{Screen.class,int.class},screen,0);
            audio=(MenuItemController)screen.findViews(2500500)[0];
            mix=(MenuItemController)screen.findViews(2500501)[0];
            final int expectedRows=33;
            check(menu.getChildrenSize()==expectedRows,"all settings + 5 section headers must exist for amp "+amp+" (got "+menu.getChildrenSize()+")");
            // Verify all 5 non-focusable section headers (Connection, Audio, Cluster & Navigation, Touchpad, Buttons)
            int[] headerIndices=new int[]{0,5,8,20,25};
            int[] headerLabels=new int[]{
                CarPlaySettingsUi.TEXT_SECTION_CONNECTION,
                CarPlaySettingsUi.TEXT_SECTION_AUDIO,
                CarPlaySettingsUi.TEXT_SECTION_CLUSTER,
                CarPlaySettingsUi.TEXT_SECTION_TOUCHPAD,
                CarPlaySettingsUi.TEXT_SECTION_BUTTONS
            };
            for(int h=0;h<headerIndices.length;h++) {
                MenuItemController hdr=(MenuItemController)menu.getChild(headerIndices[h]);
                check(hdr.getType()==MenuItemController.TYPE_LABEL,"section header "+h+" must be TYPE_LABEL");
                check(!hdr.isFocusable(),"section header "+h+" must be non-focusable so knob skips it");
                check(!hdr.isEnabled(),"section header "+h+" must be muted/disabled style");
                check(hdr.getLabelId()==headerLabels[h],"section header "+h+" has wrong labelId");
                check((h==0 ? hdr.topGap==-1 : hdr.topGap>0),"section header "+h+" spacing mismatch");
            }
            check(screen.findViews(CarPlaySettingsUi.MODEL_WIRELESS_CARPLAY).length==1,"missing wireless row");
            check(screen.findViews(CarPlaySettingsUi.MODEL_USB_CARPLAY).length==1,"missing usb row");
            HMIView[] wiredRemViews=screen.findViews(CarPlaySettingsUi.MODEL_WIRED_REMINDER_ONLY);
            check(wiredRemViews!=null && wiredRemViews.length==1,"missing wired_reminder_only row");
            MenuItemController wiredRemRow=(MenuItemController)wiredRemViews[0];
            check(wiredRemRow.getType()==MenuItemController.TYPE_CHECKBOX,"wired_reminder_only must be a checkbox");
            check(menu.getChild(3)==wiredRemRow,"wired_reminder_only must sit right after USB CarPlay under Connection");
            check(CarPlaySettingsUi.isWiredReminderOnly(),"wired_reminder_only must default ON");
            check(screen.findViews(CarPlaySettingsUi.MODEL_WIFI_INTERNET).length==1,"missing wifi_internet row");
            check(screen.findViews(CarPlaySettingsUi.MODEL_RGI_FAR_TIMING).length==1,"missing rgi_far_timing row");
            HMIView[] mapViewViews=screen.findViews(CarPlaySettingsUi.MODEL_ALT_MAP_VIEW);
            check(mapViewViews!=null && mapViewViews.length==1,"missing alt_map_view row");
            MenuItemController mapViewRow=(MenuItemController)mapViewViews[0];
            check(mapViewRow.getType()==MenuItemController.TYPE_COMBO_BOX,"alt_map_view must be a combo");
            check(menu.getChild(11)==mapViewRow,"alt_map_view must sit right after Position under Cluster & Navigation");
            check(CarPlaySettingsUi.getAltMapView()==CarPlaySettingsUi.ALT_MAP_VIEW_COMPLEMENTARY,"alt_map_view must default to Complementary");
            HMIView[] scaleViews=screen.findViews(CarPlaySettingsUi.MODEL_ALT_SCALE);
            check(scaleViews!=null && scaleViews.length==1,"missing alt_scale row");
            MenuItemController scaleRow=(MenuItemController)scaleViews[0];
            check(scaleRow.getType()==MenuItemController.TYPE_COMBO_BOX,"alt_scale must be a combo");
            check(menu.getChild(12)==scaleRow,"alt_scale must sit right after Apple Maps View under Cluster & Navigation");
            check(CarPlaySettingsUi.getAltScale()==CarPlaySettingsUi.ALT_SCALE_STANDARD,"alt_scale must default to Standard");
            HMIView[] speedLimitViews=screen.findViews(CarPlaySettingsUi.MODEL_ALT_SPEED_LIMIT);
            check(speedLimitViews!=null && speedLimitViews.length==1,"missing Speed Limit Sign row");
            MenuItemController speedLimitRow=(MenuItemController)speedLimitViews[0];
            check(speedLimitRow.getType()==MenuItemController.TYPE_COMBO_BOX,"Speed Limit Sign must be a combo");
            check(speedLimitRow.getLabelId()==CarPlaySettingsUi.TEXT_SPEED_LIMIT,"Speed Limit Sign label");
            check(menu.getChild(13)==speedLimitRow,"Speed Limit Sign must sit right after Cluster Scale");
            check(CarPlaySettingsUi.getAltSpeedLimit()==CarPlaySettingsUi.ALT_SPEED_LIMIT_OFF,"Speed Limit Sign must default to Off");
            HMIView[] trafficViews=screen.findViews(CarPlaySettingsUi.MODEL_ALT_TRAFFIC);
            check(trafficViews!=null && trafficViews.length==1,"missing Traffic row");
            MenuItemController trafficRow=(MenuItemController)trafficViews[0];
            check(trafficRow.getType()==MenuItemController.TYPE_COMBO_BOX,"Traffic must be a combo");
            check(trafficRow.getLabelId()==CarPlaySettingsUi.TEXT_TRAFFIC,"Traffic label");
            check(menu.getChild(14)==trafficRow,"Traffic must sit right after Speed Limit Sign");
            check(CarPlaySettingsUi.getAltTraffic()==CarPlaySettingsUi.ALT_TRAFFIC_OFF,"Traffic must default to Off");
            HMIView[] destViews=screen.findViews(CarPlaySettingsUi.MODEL_DEST_SHARING);
            check(destViews!=null && destViews.length==1,"missing destination sharing row");
            MenuItemController destRow=(MenuItemController)destViews[0];
            check(destRow.getType()==MenuItemController.TYPE_COMBO_BOX,"destination sharing must be a combo");
            check(CarPlaySettingsUi.getDestSharingMode()==CarPlaySettingsUi.DEST_SHARING_AUDI_NAV,"destination sharing must default to Audi Nav");
            check(!CarPlaySettingsUi.isWifiInternetEnabled(),"wifi_internet must default off");
            check(menu.getChild(6)==audio && menu.getChild(7)==mix,"audio rows must live under Audio section");
            /* Touchpad Mode (Cursor | D-pad) + Cursor Speed (4 presets) under Touchpad; key rows under Buttons. */
            HMIView[] padMode=screen.findViews(CarPlaySettingsUi.MODEL_TOUCHPAD_MODE);
            check(padMode!=null && padMode.length==1,"missing touchpad mode row");
            MenuItemController mode=(MenuItemController)padMode[0];
            check(mode.getType()==MenuItemController.TYPE_COMBO_BOX,"touchpad mode must be a two-choice combo");
            HMIView[] speedViews=screen.findViews(CarPlaySettingsUi.MODEL_CURSOR_SPEED);
            check(speedViews!=null && speedViews.length==1,"missing cursor speed row");
            MenuItemController speed=(MenuItemController)speedViews[0];
            check(speed.getType()==MenuItemController.TYPE_COMBO_BOX,"cursor speed must be a four-choice combo");
            check(menu.getChild(21)==mode,"touchpad mode must sit directly under Touchpad");
            check(menu.getChild(22)==speed,"cursor speed must sit right after touchpad mode");
            HMIView[] physClickViews=screen.findViews(CarPlaySettingsUi.MODEL_CURSOR_PHYSICAL_CLICK);
            check(physClickViews!=null && physClickViews.length==1,"missing physical click row");
            MenuItemController physClick=(MenuItemController)physClickViews[0];
            check(physClick.getType()==MenuItemController.TYPE_CHECKBOX,"physical click must be a checkbox");
            check(menu.getChild(23)==physClick,"physical click must sit right after cursor speed");
            HMIView[] doubleTapViews=screen.findViews(CarPlaySettingsUi.MODEL_CURSOR_DOUBLE_TAP);
            check(doubleTapViews!=null && doubleTapViews.length==1,"missing double-tap row");
            MenuItemController doubleTap=(MenuItemController)doubleTapViews[0];
            check(doubleTap.getType()==MenuItemController.TYPE_CHECKBOX,"double-tap must be a checkbox");
            check(menu.getChild(24)==doubleTap,"double-tap must sit right after physical click");
            /* One combo per console key (MENU, BACK, NAV, MEDIA, TEL, RADIO), then hold + favorites under Buttons. */
            int[] keyLabels=new int[]{CarPlaySettingsUi.TEXT_KEY_MENU,CarPlaySettingsUi.TEXT_KEY_BACK,
                CarPlaySettingsUi.TEXT_KEY_NAV,CarPlaySettingsUi.TEXT_KEY_MEDIA,
                CarPlaySettingsUi.TEXT_KEY_TEL,CarPlaySettingsUi.TEXT_KEY_RADIO};
            int[] keyDefaults=new int[]{0,0,2,3,5,4};
            int keyPos=26;
            for(int k=0;k<keyLabels.length;k++) {
                if(k==1) {
                    check(screen.findViews(CarPlaySettingsUi.MODEL_KEY_ACTION_BASE+k)==null,"BACK key row must not exist");
                    continue;
                }
                HMIView[] keyViews=screen.findViews(CarPlaySettingsUi.MODEL_KEY_ACTION_BASE+k);
                check(keyViews!=null && keyViews.length==1,"missing key row "+k);
                MenuItemController keyRow=(MenuItemController)keyViews[0];
                check(menu.getChild(keyPos++)==keyRow,"key row "+k+" out of place");
                check(keyRow.getType()==MenuItemController.TYPE_COMBO_BOX,"key row "+k+" must be a combo");
                check(keyRow.getLabelId()==keyLabels[k],"key row "+k+" label");
                check(CarPlaySettingsUi.keyAction(k)==keyDefaults[k],"key "+k+" default action");
            }
            HMIView[] holdViews=screen.findViews(CarPlaySettingsUi.MODEL_KEY_HOLD);
            check(holdViews!=null && holdViews.length==1,"missing key hold row");
            MenuItemController keyHold=(MenuItemController)holdViews[0];
            check(menu.getChild(31)==keyHold,"key hold must sit right after the key rows");
            MenuItemController favBtns=(MenuItemController)menu.getChild(32);
            check(favBtns.getType()==MenuItemController.TYPE_SUBMENU,"favorite buttons row must be TYPE_SUBMENU");
            check(favBtns.getLabelId()==CarPlaySettingsUi.TEXT_FAV_BUTTONS,"favorite buttons row wrong labelId");
            MenuItemController farTiming=(MenuItemController)screen.findViews(CarPlaySettingsUi.MODEL_RGI_FAR_TIMING)[0];
            check(farTiming.getType()==MenuItemController.TYPE_COMBO_BOX,"rgi_far_timing must be a combo");
            invoke(null,"syncMenuEnabledStates",new Class[0]);
            check(mapViewRow.isEnabled(),"alt_map_view must be enabled when CarPlay on Cluster is On");
            check(scaleRow.isEnabled(),"alt_scale must be enabled when CarPlay on Cluster is On");
            check(speedLimitRow.isEnabled(),"Speed Limit Sign must be enabled when CarPlay on Cluster is On");
            check(trafficRow.isEnabled(),"Traffic must be enabled when CarPlay on Cluster is On");
            put(UI,null,"currentAltScreen",Integer.valueOf(CarPlaySettingsUi.ALTSCREEN_OFF));
            invoke(null,"syncMenuEnabledStates",new Class[0]);
            check(!mapViewRow.isEnabled(),"alt_map_view must grey out when CarPlay on Cluster is Off");
            check(!scaleRow.isEnabled(),"alt_scale must grey out when CarPlay on Cluster is Off");
            check(!speedLimitRow.isEnabled(),"Speed Limit Sign must grey out when CarPlay on Cluster is Off");
            check(!trafficRow.isEnabled(),"Traffic must grey out when CarPlay on Cluster is Off");
            put(UI,null,"currentAltScreen",Integer.valueOf(CarPlaySettingsUi.ALTSCREEN_ON));
            invoke(null,"syncMenuEnabledStates",new Class[0]);
            check(mapViewRow.isEnabled(),"alt_map_view must re-enable when CarPlay on Cluster is On");
            check(scaleRow.isEnabled(),"alt_scale must re-enable when CarPlay on Cluster is On");
            check(speedLimitRow.isEnabled(),"Speed Limit Sign must re-enable when CarPlay on Cluster is On");
            check(trafficRow.isEnabled(),"Traffic must re-enable when CarPlay on Cluster is On");
            check(!farTiming.isEnabled(),"rgi_far_timing must grey out when Always next maneuver");
            put(UI,null,"currentRgiFar",CarPlaySettingsUi.RGI_FAR_HIDDEN);
            invoke(null,"syncMenuEnabledStates",new Class[0]);
            check(farTiming.isEnabled(),"rgi_far_timing must enable when Hidden");
            put(UI,null,"currentRgiEnabled",CarPlaySettingsUi.RGI_ENABLED_OFF);
            invoke(null,"syncMenuEnabledStates",new Class[0]);
            check(!farTiming.isEnabled(),"rgi_far_timing must grey out when Route Guidance is Off");
            put(UI,null,"currentRgiEnabled",CarPlaySettingsUi.RGI_ENABLED_ON);
            put(UI,null,"currentRgiFar",CarPlaySettingsUi.RGI_FAR_DEFAULT);
            check(keyHold.getType()==MenuItemController.TYPE_CHECKBOX,"key hold must be a checkbox");
            check(CarPlaySettingsUi.isKeyHoldStock(),"hold for the car function must default on");
            check(keyHold.isEnabled(),"key hold row must be enabled while a key is mapped");
            Object mappedKeys=field(UI,"currentKeyActions").get(null);
            put(UI,null,"currentKeyActions",new int[6]);
            invoke(null,"syncMenuEnabledStates",new Class[0]);
            check(!keyHold.isEnabled(),"key hold row must grey out with every key Off");
            put(UI,null,"currentKeyActions",mappedKeys);
            invoke(null,"syncMenuEnabledStates",new Class[0]);
            check(keyHold.isEnabled(),"key hold row must come back with a mapped key");
            check(CarPlaySettingsUi.currentLevel()==CarPlaySettingsUi.LEVEL_INTENSE,"UpMix must default to Intense");
            check(CarPlaySettingsUi.isTouchpadCursorMode(),"cursor is the default touchpad mode");
            check(CarPlaySettingsUi.getCursorSpeed()==CarPlaySettingsUi.CURSOR_SPEED_NORMAL,"cursor speed must default to Normal");
            check(Math.abs(CarPlaySettingsUi.cursorGain()-0.72)<1e-6,"Normal cursor gain mismatch");
            check(speed.isEnabled(),"cursor speed must be enabled in Cursor mode");
            check(physClick.isEnabled(),"physical click must be enabled in Cursor mode");
            check(doubleTap.isEnabled(),"double-tap must be enabled in Cursor mode");
            put(UI,null,"currentTouchpadMode",Integer.valueOf(CarPlaySettingsUi.TOUCHPAD_MODE_DPAD));
            invoke(null,"syncMenuEnabledStates",new Class[0]);
            check(!CarPlaySettingsUi.isTouchpadCursorMode(),"D-pad mode getter mismatch");
            check(!speed.isEnabled(),"cursor speed must disable in D-pad mode");
            check(!physClick.isEnabled(),"physical click must disable in D-pad mode");
            check(!doubleTap.isEnabled(),"double-tap must disable in D-pad mode");
            put(UI,null,"currentTouchpadMode",Integer.valueOf(CarPlaySettingsUi.TOUCHPAD_MODE_CURSOR));
            invoke(null,"syncMenuEnabledStates",new Class[0]);
            check(CarPlaySettingsUi.isTouchpadCursorMode(),"cursor mode getter mismatch");
            check(speed.isEnabled(),"cursor speed must re-enable in Cursor mode");
            put(MenuController.class,menu,"focusedIndex",new MenuItemIndex(1,0));
        }
        void verify(boolean enabled) throws Exception {
            final int expectedRows=33;
            check(audio.isEnabled()==enabled && mix.isEnabled()==enabled,"wrong native enabled state");
            check(menu.getChildrenSize()==expectedRows && menu.getChild(6)==audio && menu.getChild(7)==mix,"rows removed/reordered");
            check(audio.getParent()==menu && mix.getParent()==menu,"row detached");
            check(menu.hasFocusedItem() && menu.getFocusedIndex().equals(new MenuItemIndex(1,0)),"focus lost");
            check(screen.findViews(2500500)[0]==audio && screen.findViews(2500501)[0]==mix,"bindings changed");
            check(spatial.getValue()==1 && upmix.getValue()==2,"saved values overwritten");
        }
    }
    static void notifyAmp(int amp) throws Exception {
        put(UI,null,"amplifier",amp);
        invoke(null,"requestAudioRowsEnabledState",new Class[0]);
    }
    static void drain() {
        onHmiThread=true;
        try { while(!events.isEmpty()) events.remove(0).dispatch(); }
        finally { onHmiThread=false; }
    }
    static String startup(String body) throws Exception {
        java.io.File f=java.io.File.createTempFile("carplay_startup",".sh"); f.deleteOnExit();
        java.io.FileOutputStream out=new java.io.FileOutputStream(f);
        try { out.write(body.getBytes("ISO-8859-1")); } finally { out.close(); }
        return f.getPath();
    }
    public static void main(String[] args) throws Exception {
        setup();
        // The hook's hardware profile in carplay.env (AUDIO_AMP_MODE) and legacy AUDIO_EXTERNAL_AMP.
        check(CarPlaySettingsUi.readHookPolicy(startup("export AUDIO_AMP_MODE=external\n")),"external is processing");
        check(CarPlaySettingsUi.readHookPolicy(startup("export AUDIO_AMP_MODE=external_512\n")),"external_512 is processing");
        check(!CarPlaySettingsUi.readHookPolicy(startup("export AUDIO_AMP_MODE=internal\n")),"internal is bypass");
        check(!CarPlaySettingsUi.readHookPolicy(startup("export AUDIO_AMP_MODE=stock\n")),"stock is bypass");
        check(!CarPlaySettingsUi.readHookPolicy(startup("# export AUDIO_AMP_MODE=external\nexport AUDIO_AMP_MODE=internal\n")),"commented mode is ignored");
        check(CarPlaySettingsUi.readHookPolicy(startup("#!/bin/sh\nexport AUDIO_EXTERNAL_AMP=1\nexport AUDIO_SPATIAL=1\n")),"legacy =1 is processing");
        check(!CarPlaySettingsUi.readHookPolicy(startup("#!/bin/sh\nexport AUDIO_EXTERNAL_AMP=0\nexport AUDIO_SPATIAL=1\n")),"legacy =0 is bypass");
        check(!CarPlaySettingsUi.readHookPolicy(startup("#!/bin/sh\nexport AUDIO_SPATIAL=1\n")),"a missing line is bypass");
        check(!CarPlaySettingsUi.readHookPolicy(startup("#!/bin/sh\n# export AUDIO_EXTERNAL_AMP=1\nexport AUDIO_EXTERNAL_AMP=0\n")),"a comment is not the line");
        check(CarPlaySettingsUi.readHookPolicy("/nonexistent/carplay.env"),"an unreadable env file leaves the amplifier gate alone");
        // A hook in bypass disables the rows even on an external amplifier.
        put(UI,null,"hookPolicy",0);
        new Fixture(21).verify(false);
        put(UI,null,"hookPolicy",1);
        // Early detection, including repeated screen construction, keeps the same models.
        for(int amp:new int[]{-1,0,1,2,3,4,5,17,21}) new Fixture(amp).verify(amp>3);
        Fixture f=new Fixture(-1); f.verify(false);
        notifyAmp(21); f.verify(false); check(events.size()==1,"callback bypassed HMI queue");
        drain(); f.verify(true);
        notifyAmp(3); f.verify(true); drain(); f.verify(false);
        // Stale queued notifications must not re-enable after an internal/unknown result.
        notifyAmp(21); notifyAmp(-1); drain(); f.verify(false);
        notifyAmp(3); notifyAmp(21); drain(); f.verify(true);
        // Native disabled state must also reject a selection already queued before disable.
        notifyAmp(3);
        spatial.itemSelected(0,0); upmix.itemSelected(0,0);
        drain(); f.verify(false);
        onHmiThread=true;
        try { notifyAmp(21); check(events.isEmpty(),"HMI callback unnecessarily queued"); f.verify(true); }
        finally { onHmiThread=false; }
        new Fixture(3).verify(false);
        new Fixture(21).verify(true);
        verifyAppLinksOemSubmenu();
        System.out.println("CarPlaySettingsAvailabilityTest: PASS (native disabled, saved values, stable focus/bindings, HMI queue, late/repeated detection, OEM AppLinks submenu)");
    }

    static void verifyAppLinksOemSubmenu() throws Exception {
        Fixture f = new Fixture(21);
        de.esolutions.hmi.widgets.audi.evo.widgets.TitleBarWidget titleBar =
            new de.esolutions.hmi.widgets.audi.evo.widgets.TitleBarWidget();
        de.esolutions.hmi.widgets.audi.evo.widgets.LabelController crumbLbl =
            new de.esolutions.hmi.widgets.audi.evo.widgets.LabelController();
        crumbLbl.setTextIds(new int[]{ 2500907 });
        de.esolutions.hmi.widgets.audi.evo.widgets.LabelController titleLbl =
            new de.esolutions.hmi.widgets.audi.evo.widgets.LabelController();
        titleLbl.setTextIds(new int[]{ CarPlaySettingsUi.TEXT_TITLE });
        put(de.esolutions.hmi.widgets.audi.evo.widgets.TitleBarWidget.class, titleBar,
            "breadcrumbWidgets", java.util.Collections.singletonList(crumbLbl));
        put(de.esolutions.hmi.widgets.audi.evo.widgets.TitleBarWidget.class, titleBar,
            "titleWidgets", java.util.Collections.singletonList(titleLbl));
        f.screen.add(titleBar);

        /* Prepare one cached phone with Waze + Spotify so PAGE_PICK_APP renders submenu rows. */
        java.io.File tmpDir = java.nio.file.Files.createTempDirectory("applinks-ui-test").toFile();
        java.io.File iconsDir = new java.io.File(tmpDir, "icons");
        iconsDir.mkdirs();
        java.io.File wazeIcon = new java.io.File(iconsDir, "com.waze.iphone.png");
        java.io.FileOutputStream fos = new java.io.FileOutputStream(wazeIcon);
        try { fos.write(new byte[]{ (byte)0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a }); }
        finally { fos.close(); }
        com.luka.carplay.applinks.AppLinksManager mgr = com.luka.carplay.applinks.AppLinksManager.getInstance();
        mgr.setStorageRootForTest(tmpDir.getAbsolutePath());
        mgr.setTempDirForTest(tmpDir.getAbsolutePath());
        byte[] cat = ("state:i:2\ngen:i:7\nn:i:2\n"
            + "a.0:s:2|aa|com.waze.iphone|" + wazeIcon.getAbsolutePath() + "|Waze\n"
            + "a.1:s:3|bb|com.spotify.client||Spotify\n").getBytes("UTF-8");
        mgr.onFrame(com.luka.carplay.bus.CarplayBus.EVT_APPLINKS_CATALOG, 0, cat, cat.length);
        de.audi.app.terminalmode.device.TMDevice dev = new de.audi.app.terminalmode.device.TMDevice(
            new de.audi.app.terminalmode.device.TMDeviceID("AA:11:22:33:44:55",
                de.audi.app.terminalmode.SmartphoneManager.SmartphoneType.CARPLAY));
        mgr.onDeviceChanged(dev, true);

        MenuItemController favBtns = (MenuItemController) f.menu.getChild(32);
        Object nav = field(favBtns.getClass(), "owner").get(favBtns);

        /* Enter PAGE_PICK_APP via OEM main entry item ("Assign App to Favorite"). */
        invoke(nav, "openPickAppPage", new Class[]{ int.class }, Integer.valueOf(-1));
        check(crumbLbl.getTextIds()[0] == CarPlaySettingsUi.TEXT_TITLE,
            "PAGE_PICK_APP breadcrumb must be CarPlay settings");
        check(titleLbl.getTextIds()[0] == CarPlaySettingsUi.TEXT_FAV_BUTTONS,
            "PAGE_PICK_APP title must be Assign App to Favorite");
        /* Row 0 must be "Refresh app list" right at the top (localized via lang_data.zip text ID). */
        MenuItemController refreshRow = (MenuItemController) f.menu.getChild(0);
        check(refreshRow.getType() == MenuItemController.TYPE_ACTION,
            "row 0 must be TYPE_ACTION Refresh app list");
        check(refreshRow.getLabelId() == CarPlaySettingsUi.TEXT_FAV_REFRESH,
            "row 0 label must use CarPlaySettingsUi.TEXT_FAV_REFRESH");
        check(refreshRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_FAV_REFRESH_HINT,
            "row 0 enabled hint must use CarPlaySettingsUi.TEXT_FAV_REFRESH_HINT");
        check(refreshRow.getPresetPopupData() == null,
            "row 0 Refresh app list must not be storable as a preset");
        int appRows = 0;
        MenuItemController firstAppRow = null;
        for (int i = 0; i < f.menu.getChildrenSize(); i++) {
            MenuItemController row = (MenuItemController) f.menu.getChild(i);
            String txt = getDynamicTextForTest(row.getLabelId());
            check(txt == null || !txt.contains("< Back"), "non-OEM < Back row must not exist");
            check(txt == null || !txt.contains("[Assigned]"), "non-OEM [Assigned] tag must not exist");
            de.audi.tghu.hmi.evo.IPresetPopupData ppd = row.getPresetPopupData();
            if (ppd != null && ppd.getPreset() != null
                    && ppd.getPreset().getExecutionType()
                        == com.luka.carplay.applinks.CarPlayPresetHandler.EXECUTION_TYPE_CARPLAY) {
                appRows++;
                if (firstAppRow == null) firstAppRow = row;
                check(row.getType() == MenuItemController.TYPE_ACTION,
                    "app row must use TYPE_ACTION (no submenu chevron)");
                check(row.getWidgetID() == 1, "app row widgetID must be 1");
                check(row.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_FAV_HOLD_HINT,
                    "app row infoline hint must use localized CarPlaySettingsUi.TEXT_FAV_HOLD_HINT");
            }
        }
        check(appRows == 2, "PAGE_PICK_APP must render both apps with PresetPopupData (got " + appRows + ")");

        /* Pressing OK on an app row is ignored (no slot submenu); stays on PAGE_PICK_APP. */
        int beforeCount = f.menu.getChildrenSize();
        de.audi.atip.hmi.event.KeyEvent okPress = new de.audi.atip.hmi.event.KeyEvent(
            null, de.audi.atip.hmi.event.KeyEvent.KEY_PRESSED, 17, 0);
        firstAppRow.keyPressed(okPress);
        check(okPress.isConsumed(), "OK press on app row must be consumed silently");
        de.audi.atip.hmi.event.KeyEvent okRel = new de.audi.atip.hmi.event.KeyEvent(
            null, de.audi.atip.hmi.event.KeyEvent.KEY_RELEASED, 17, 0);
        firstAppRow.keyReleased(okRel);
        check(okRel.isConsumed(), "OK release on app row must be consumed silently");
        check(titleLbl.getTextIds()[0] == CarPlaySettingsUi.TEXT_FAV_BUTTONS,
            "OK press on app row must keep PAGE_PICK_APP active");
        check(f.menu.getChildrenSize() == beforeCount,
            "OK press on app row must not replace menu with a slot submenu");

        /* When CarPlay is active and Enhanced Integration is disabled (state=0 or state=1) while
         * cached apps remain visible, Refresh + cached app rows must show TEXT_FAV_EMPTY_ENHANCED_HINT
         * and default focus must land on Refresh (row 0, INTERNAL_ID_REFRESH=2509961) rather than
         * jumping to the first app row. */
        Field activeField = field(com.luka.carplay.core.CarPlayApp.class, "active");
        Object prevActive = activeField.get(null);
        activeField.set(null, Boolean.TRUE);
        try {
            /* With state=2 (EI enabled), default focus lands on the first app row (not Refresh). */
            invoke(nav, "clearMenuItems", new Class[0]);
            int defaultFocusEiOn = ((Integer) invoke(nav, "buildPickAppPage", new Class[0])).intValue();
            check(defaultFocusEiOn == firstAppRow.getInternalID(),
                "default focus must land on first app row when state=2 (got " + defaultFocusEiOn + ")");

            int[] disabledStates = new int[]{ 0, 1 };
            for (int si = 0; si < disabledStates.length; si++) {
                int st = disabledStates[si];
                byte[] eiOff = ("state:i:" + st + "\ngen:i:" + (8 + si) + "\nn:i:0\n").getBytes("UTF-8");
                mgr.onFrame(com.luka.carplay.bus.CarplayBus.EVT_APPLINKS_CATALOG, 0, eiOff, eiOff.length);
                invoke(nav, "openPickAppPage", new Class[]{ int.class }, Integer.valueOf(-1));
                MenuItemController refreshRowEiOff = (MenuItemController) f.menu.getChild(0);
                check(refreshRowEiOff.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_FAV_EMPTY_ENHANCED_HINT,
                    "row 0 hint must warn about Enhanced Integration when state=" + st + " with cached apps");
                invoke(nav, "clearMenuItems", new Class[0]);
                int defaultFocus = ((Integer) invoke(nav, "buildPickAppPage", new Class[0])).intValue();
                check(defaultFocus == refreshRowEiOff.getInternalID(),
                    "default focus must stay on Refresh when state=" + st + " (got " + defaultFocus + ")");
                invoke(nav, "openPickAppPage", new Class[]{ int.class }, Integer.valueOf(-1));
                int eiOffApps = 0;
                for (int i = 0; i < f.menu.getChildrenSize(); i++) {
                    MenuItemController row = (MenuItemController) f.menu.getChild(i);
                    de.audi.tghu.hmi.evo.IPresetPopupData ppd = row.getPresetPopupData();
                    if (ppd != null && ppd.getPreset() != null
                            && ppd.getPreset().getExecutionType()
                                == com.luka.carplay.applinks.CarPlayPresetHandler.EXECUTION_TYPE_CARPLAY) {
                        eiOffApps++;
                        check(row.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_FAV_EMPTY_ENHANCED_HINT,
                            "cached app row hint must warn about Enhanced Integration when state=" + st);
                    }
                }
                check(eiOffApps == 2, "cached apps must stay visible when state=" + st + " (got " + eiOffApps + ")");
            }
        } finally {
            activeField.set(null, prevActive);
        }

        /* Back once -> restores PAGE_MAIN with original breadcrumb & intact bindings. */
        check(Boolean.TRUE.equals(invoke(nav, "handleBack", new Class[0])), "Back to PAGE_MAIN");
        check(crumbLbl.getTextIds()[0] == 2500907, "original Options breadcrumb must be restored");
        check(titleLbl.getTextIds()[0] == CarPlaySettingsUi.TEXT_TITLE, "CarPlay settings title restored");
        check(f.menu.getChildrenSize() == 33, "all 33 main items must be restored");
        check(f.menu.getChild(6) == f.audio && f.menu.getChild(7) == f.mix, "original main widgets must be preserved");
        mgr.onDeviceChanged(null, false);

        /* Mirrored "Wired Phone Reminder Only" row on stock MMI Settings (1100076) and Tone (1000068). */
        ScreenWidgetEVO stockRemScreen = new ScreenWidgetEVO(1100076);
        MenuController stockMenu = new MenuController();
        MenuItemController stockSignal = new MenuItemController();
        stockSignal.setModelID(1000102);
        MenuItemController stockPopup = new MenuItemController();
        stockPopup.setModelID(4343);
        stockMenu.add(stockSignal);
        stockMenu.add(stockPopup);
        ContainerController stockMain = new ContainerController();
        stockMain.add(stockMenu);
        stockRemScreen.add(stockMain, 1);
        stockRemScreen.setViews(new int[]{ 4343, 1000102 }, new HMIView[][]{ { stockPopup }, { stockSignal } });
        /* Fail closed when no HMIService is available to verify MODEL_WIRED_REMINDER_ONLY. */
        Object savedFw = field(UI, "fw").get(null);
        Object savedLastFw = field(UI, "lastFactoryFw").get(null);
        put(UI, null, "fw", null);
        put(UI, null, "lastFactoryFw", null);
        try {
            check(!CarPlaySettingsUi.attachWiredReminderRow(stockRemScreen, null, 0, 1109910),
                "attachWiredReminderRow must fail closed when HMIService is unavailable");
            check(stockMenu.getChildrenSize() == 2 && stockRemScreen.findViews(CarPlaySettingsUi.MODEL_WIRED_REMINDER_ONLY) == null,
                "failed attachWiredReminderRow must leave stock reminder screen untouched");
        } finally {
            put(UI, null, "fw", savedFw);
            put(UI, null, "lastFactoryFw", savedLastFw);
        }
        check(CarPlaySettingsUi.attachWiredReminderRow(stockRemScreen, framework, 0, 1109910),
            "must attach mirrored wired reminder row to stock reminder screen");
        check(!CarPlaySettingsUi.attachWiredReminderRow(stockRemScreen, framework, 0, 1109910),
            "duplicate attachWiredReminderRow must be ignored");
        HMIView[] mirrored = stockRemScreen.findViews(CarPlaySettingsUi.MODEL_WIRED_REMINDER_ONLY);
        check(mirrored != null && mirrored.length == 1, "mirrored checkbox must register MODEL_WIRED_REMINDER_ONLY");
        MenuItemController mirRow = (MenuItemController) mirrored[0];
        check(mirRow.getType() == MenuItemController.TYPE_CHECKBOX, "mirrored row must be a checkbox");
        check(mirRow.getLabelId() == CarPlaySettingsUi.TEXT_WIRED_REMINDER_ONLY, "mirrored row label");
        check(mirRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRED_REMINDER_ONLY_HINT, "mirrored row hint");
        check(stockMenu.getChild(2) == mirRow, "mirrored row appended after stock reminder rows");
        check(CarPlaySettingsUi.handlesWiredReminderText(CarPlaySettingsUi.TEXT_WIRED_REMINDER_ONLY)
            && "Wired Phone Reminder Only".equals(CarPlaySettingsUi.resolveWiredReminderText(CarPlaySettingsUi.TEXT_WIRED_REMINDER_ONLY)),
            "mirrored text resolution must provide wired reminder label");
        check(CarPlaySettingsUi.handlesWiredReminderText(CarPlaySettingsUi.TEXT_WIRED_REMINDER_ONLY_HINT)
            && CarPlaySettingsUi.resolveWiredReminderText(CarPlaySettingsUi.TEXT_WIRED_REMINDER_ONLY_HINT).length() > 0,
            "mirrored text resolution must provide wired reminder hint");
    }

    static String getDynamicTextForTest(int id) throws Exception {
        Class<?> cls = Class.forName("com.luka.carplay.connectivity.AppLinksSettingsMenu");
        Method m = cls.getDeclaredMethod("getDynamicText", new Class[]{ int.class });
        m.setAccessible(true);
        return (String) m.invoke(null, new Object[]{ Integer.valueOf(id) });
    }
}
