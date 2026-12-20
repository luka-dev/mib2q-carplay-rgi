import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.core.VehicleDataModule;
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
import de.audi.atip.storage.IStorageAccess;
import de.esolutions.hmi.widgets.audi.base.AbstractWidget;
import de.esolutions.hmi.widgets.audi.base.eal.IWrappedFont;
import de.esolutions.hmi.widgets.audi.evo.ScreenWidgetEVO;
import de.esolutions.hmi.widgets.audi.evo.widgets.ContainerController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemIndex;
import java.lang.reflect.*;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/** Real shipping screen builder/models and stock CN/US/EU widgets, without native graphics.
 * The framework event queue and fonts are substituted; no installed settings are written. */
public final class CarPlaySettingsAvailabilityTest {
    static final int MAIN_ROWS = 33;
    static final int TOUCHPAD = 22;
    static final int BUTTONS = 25;
    static final Class<?> UI = CarPlaySettingsUi.class;
    static final LogChannel LOG = new LogChannel() {
        public void log(int a,String b,Object c,Object d,Object e,Object f,long g,long h,long i,int j,Throwable k) {}
        public void log(int a,int b,Object c,Object d,Object e,Object f,long g,long h,long i,int j,Throwable k) {}
    };
    static final List<RunnableEvent> events = new ArrayList<RunnableEvent>();
    static final Map<Integer, Integer> storedSettings = new HashMap<Integer, Integer>();
    static boolean onHmiThread;
    static IFrameworkAccess framework;
    static ChoiceModel spatial, upmix;
    static ChoiceModel vehicleCard, vehicleCardTop, vehicleCardBottom, vehicleCardSmallScreen;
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
            throw new AssertionError(m.getName());
        });
        framework=proxy(IFrameworkAccess.class,(o,m,a)-> {
            if (m.getName().equals("getLogChannel")) return LOG;
            if (m.getName().equals("getHMIService")) return hmi;
            if (m.getName().equals("getStorageMgr")) return proxy(IStorageAccess.class,(x,method,args)-> {
                if (method.getName().equals("getInt")) return storedSettings.getOrDefault((Integer)args[1], (Integer)args[2]);
                if (method.getName().equals("setInt")) {
                    check((Integer)args[0] == 1009, "expected CarPlay storage namespace");
                    storedSettings.put((Integer)args[1], (Integer)args[2]);
                    return method.getReturnType() == boolean.class ? Boolean.TRUE : null;
                }
                throw new AssertionError(method.getName());
            });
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
        invoke(bank,"createModel",new Class[]{int.class},CarPlaySettingsUi.MODEL_VEHICLE_CARD % 100000);
        invoke(bank,"createModel",new Class[]{int.class},CarPlaySettingsUi.MODEL_VEHICLE_CARD_TOP % 100000);
        invoke(bank,"createModel",new Class[]{int.class},CarPlaySettingsUi.MODEL_VEHICLE_CARD_BOTTOM % 100000);
        invoke(bank,"createModel",new Class[]{int.class},CarPlaySettingsUi.MODEL_VEHICLE_CARD_SMALLSCREEN % 100000);
        spatial=(ChoiceModel)field(UI,"spatialModel").get(null);
        upmix=(ChoiceModel)field(UI,"upmixModel").get(null);
        vehicleCard=(ChoiceModel)field(UI,"vehicleCardModel").get(null);
        vehicleCardTop=(ChoiceModel)field(UI,"vehicleCardTopModel").get(null);
        vehicleCardBottom=(ChoiceModel)field(UI,"vehicleCardBottomModel").get(null);
        vehicleCardSmallScreen=(ChoiceModel)field(UI,"vehicleCardSmallScreenModel").get(null);

        storedSettings.put(1043, 1);
        storedSettings.put(1044, 1);
        storedSettings.put(1045, 8);
        storedSettings.put(1046, 3); // retired oil temperature
        storedSettings.put(1047, 12); // retired current consumption
        invoke(null,"migrateVehicleCard",new Class[]{boolean.class},false);
        check(!storedSettings.containsKey(1049) && storedSettings.get(1043) == 1
            && storedSettings.get(1044) == 1 && storedSettings.get(1046) == 3,
            "upstream-only settings must not be migrated");
        invoke(null,"migrateVehicleCard",new Class[]{boolean.class},true);
        invoke(null,"loadVehicleCardRows",new Class[0]);
        check(storedSettings.get(1049) == 1 && storedSettings.get(1043) == 0
            && storedSettings.get(1044) == 0 && storedSettings.get(1046) == 0
            && CarPlaySettingsUi.getVehicleCardTop() == VehicleDataModule.CARD_SHORT_CONSUMPTION
            && CarPlaySettingsUi.getVehicleCardBottom() == VehicleDataModule.CARD_RANGE,
            "recognized card migrates old position and rows before freeing upstream slots");
        storedSettings.put(1043, 1);
        invoke(null,"migrateVehicleCard",new Class[]{boolean.class},true);
        check(storedSettings.get(1043) == 1, "migration must not overwrite later settings");
        storedSettings.clear();
        invoke(null,"loadVehicleCardRows",new Class[0]);
        invoke(bank,"createModel",new Class[]{int.class},525);
        invoke(bank,"createModel",new Class[]{int.class},526);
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
            check(menu.getChildrenSize()==MAIN_ROWS,"all settings + 5 section headers must exist for amp "+amp+" (got "+menu.getChildrenSize()+")");
            // Verify all 5 non-focusable section headers (Connection, Audio, Cluster & Navigation, Touchpad, Buttons)
            int[] headerIndices=new int[]{0,4,7,TOUCHPAD,BUTTONS};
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
            check(screen.findViews(CarPlaySettingsUi.MODEL_WIFI_INTERNET).length==1,"missing wifi_internet row");
            check(screen.findViews(CarPlaySettingsUi.MODEL_RGI_FAR_TIMING).length==1,"missing rgi_far_timing row");
            HMIView[] mapViewViews=screen.findViews(CarPlaySettingsUi.MODEL_ALT_MAP_VIEW);
            check(mapViewViews!=null && mapViewViews.length==1,"missing alt_map_view row");
            MenuItemController mapViewRow=(MenuItemController)mapViewViews[0];
            check(mapViewRow.getType()==MenuItemController.TYPE_COMBO_BOX,"alt_map_view must be a combo");
            check(menu.getChild(10)==mapViewRow,"alt_map_view must sit right after Position under Cluster & Navigation");
            check(CarPlaySettingsUi.getAltMapView()==CarPlaySettingsUi.ALT_MAP_VIEW_COMPLEMENTARY,"alt_map_view must default to Complementary");
            HMIView[] scaleViews=screen.findViews(CarPlaySettingsUi.MODEL_ALT_SCALE);
            check(scaleViews!=null && scaleViews.length==1,"missing alt_scale row");
            MenuItemController scaleRow=(MenuItemController)scaleViews[0];
            check(scaleRow.getType()==MenuItemController.TYPE_COMBO_BOX,"alt_scale must be a combo");
            check(menu.getChild(11)==scaleRow,"alt_scale must sit right after Apple Maps View under Cluster & Navigation");
            check(CarPlaySettingsUi.getAltScale()==CarPlaySettingsUi.ALT_SCALE_STANDARD,"alt_scale must default to Standard");
            HMIView[] destViews=screen.findViews(CarPlaySettingsUi.MODEL_DEST_SHARING);
            check(destViews!=null && destViews.length==1,"missing destination sharing row");
            MenuItemController destRow=(MenuItemController)destViews[0];
            check(destRow.getType()==MenuItemController.TYPE_COMBO_BOX,"destination sharing must be a combo");
            check(CarPlaySettingsUi.getDestSharingMode()==CarPlaySettingsUi.DEST_SHARING_AUDI_NAV,"destination sharing must default to Audi Nav");
            MenuItemController card = (MenuItemController)screen.findViews(CarPlaySettingsUi.MODEL_VEHICLE_CARD)[0];
            MenuItemController top = (MenuItemController)screen.findViews(CarPlaySettingsUi.MODEL_VEHICLE_CARD_TOP)[0];
            MenuItemController bottom = (MenuItemController)screen.findViews(CarPlaySettingsUi.MODEL_VEHICLE_CARD_BOTTOM)[0];
            MenuItemController smallScreen = (MenuItemController)screen.findViews(CarPlaySettingsUi.MODEL_VEHICLE_CARD_SMALLSCREEN)[0];
            check(card.isEnabled() && !top.isEnabled() && !bottom.isEnabled() && !smallScreen.isEnabled()
                && CarPlaySettingsUi.getVehicleCardPosition() == 0 && !CarPlaySettingsUi.isVehicleCardSmallScreenEnabled(),
                "card defaults off and disables its options including small view");
            vehicleCard.itemSelected(3, 0);
            check(top.isEnabled() && bottom.isEnabled() && smallScreen.isEnabled()
                && CarPlaySettingsUi.getVehicleCardPosition() == 3 && storedSettings.get(1049) == 3,
                "right placement is applied and stored");
            vehicleCardSmallScreen.itemSelected(1, 0);
            check(CarPlaySettingsUi.isVehicleCardSmallScreenEnabled() && storedSettings.get(1048) == 1,
                "small view toggle can be enabled and saved");
            vehicleCardSmallScreen.itemSelected(0, 0);
            check(!CarPlaySettingsUi.isVehicleCardSmallScreenEnabled() && storedSettings.get(1048) == 0,
                "small view toggle can be disabled and saved");
            int[] visibleFields = {2501504, 2501606, 2501607, 2501608, 2501609, 2501610, 2501611, 2501603, 2501604};
            check(java.util.Arrays.equals(top.getTextIds(), visibleFields)
                && java.util.Arrays.equals(bottom.getTextIds(), visibleFields), "both rows expose only the supported fields");
            vehicleCardTop.itemSelected(5, 0); // speed
            vehicleCardBottom.itemSelected(6, 0); // fuel
            check(CarPlaySettingsUi.getVehicleCardTop() == VehicleDataModule.CARD_SPEED && storedSettings.get(1050) == 8 &&
                CarPlaySettingsUi.getVehicleCardBottom() == VehicleDataModule.CARD_FUEL && storedSettings.get(1047) == 9,
                "speed and fuel are selected and saved independently");
            invoke(null,"loadVehicleCardRows",new Class[0]);
            check(CarPlaySettingsUi.getVehicleCardTop() == VehicleDataModule.CARD_SPEED &&
                CarPlaySettingsUi.getVehicleCardBottom() == VehicleDataModule.CARD_FUEL &&
                vehicleCardTop.getValue() == 5 && vehicleCardBottom.getValue() == 6,
                "saved field IDs stay stable despite the new menu order");
            vehicleCard.itemSelected(0, 0);
            check(!top.isEnabled() && CarPlaySettingsUi.getVehicleCardTop() == VehicleDataModule.CARD_SPEED, "card Off retains rows");
            put(UI,null,"currentAltScreen",CarPlaySettingsUi.ALTSCREEN_OFF);
            invoke(null,"syncMenuEnabledStates",new Class[0]);
            check(!card.isEnabled() && !top.isEnabled() && !bottom.isEnabled() && !smallScreen.isEnabled(),
                "cluster map off disables vehicle data rows");
            put(UI,null,"currentAltScreen",CarPlaySettingsUi.ALTSCREEN_ON);
            invoke(null,"syncMenuEnabledStates",new Class[0]);
            vehicleCard.itemSelected(1, 0);
            vehicleCardBottom.itemSelected(8, 0); // short-term average
            vehicleCardTop.itemSelected(VehicleDataModule.CARD_OFF, 0);
            check(CarPlaySettingsUi.getVehicleCardTop() == VehicleDataModule.CARD_OFF &&
                CarPlaySettingsUi.getVehicleCardBottom() == VehicleDataModule.CARD_SHORT_CONSUMPTION,
                "top can be disabled while short-term consumption is selected below");
            vehicleCard.itemSelected(0, 0);
            check(!CarPlaySettingsUi.isWifiInternetEnabled(),"wifi_internet must default off");
            check(menu.getChild(5)==audio && menu.getChild(6)==mix,"audio rows must live under Audio section");
            /* Touchpad Mode (Cursor | D-pad) + Cursor Speed (4 presets) under Touchpad; key rows under Buttons. */
            HMIView[] padMode=screen.findViews(CarPlaySettingsUi.MODEL_TOUCHPAD_MODE);
            check(padMode!=null && padMode.length==1,"missing touchpad mode row");
            MenuItemController mode=(MenuItemController)padMode[0];
            check(mode.getType()==MenuItemController.TYPE_COMBO_BOX,"touchpad mode must be a two-choice combo");
            HMIView[] speedViews=screen.findViews(CarPlaySettingsUi.MODEL_CURSOR_SPEED);
            check(speedViews!=null && speedViews.length==1,"missing cursor speed row");
            MenuItemController speed=(MenuItemController)speedViews[0];
            check(speed.getType()==MenuItemController.TYPE_COMBO_BOX,"cursor speed must be a four-choice combo");
            check(menu.getChild(TOUCHPAD + 1)==mode,"touchpad mode must sit directly under Touchpad");
            check(menu.getChild(TOUCHPAD + 2)==speed,"cursor speed must sit right after touchpad mode");
            /* One combo per console key (MENU, BACK, NAV, MEDIA, TEL, RADIO), then hold + favorites under Buttons. */
            int[] keyLabels=new int[]{CarPlaySettingsUi.TEXT_KEY_MENU,CarPlaySettingsUi.TEXT_KEY_BACK,
                CarPlaySettingsUi.TEXT_KEY_NAV,CarPlaySettingsUi.TEXT_KEY_MEDIA,
                CarPlaySettingsUi.TEXT_KEY_TEL,CarPlaySettingsUi.TEXT_KEY_RADIO};
            int[] keyDefaults=new int[]{0,0,2,3,5,4};
            int keyPos=BUTTONS+1;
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
            check(menu.getChild(keyPos)==keyHold,"key hold must sit right after the key rows");
            MenuItemController favBtns=(MenuItemController)menu.getChild(keyPos+1);
            check(favBtns.getType()==MenuItemController.TYPE_SUBMENU,"favorite buttons row must be TYPE_SUBMENU");
            check(favBtns.getLabelId()==CarPlaySettingsUi.TEXT_FAV_BUTTONS,"favorite buttons row wrong labelId");
            MenuItemController farTiming=(MenuItemController)screen.findViews(CarPlaySettingsUi.MODEL_RGI_FAR_TIMING)[0];
            check(farTiming.getType()==MenuItemController.TYPE_COMBO_BOX,"rgi_far_timing must be a combo");
            invoke(null,"syncMenuEnabledStates",new Class[0]);
            check(mapViewRow.isEnabled(),"alt_map_view must be enabled when CarPlay on Cluster is On");
            check(scaleRow.isEnabled(),"alt_scale must be enabled when CarPlay on Cluster is On");
            put(UI,null,"currentAltScreen",Integer.valueOf(CarPlaySettingsUi.ALTSCREEN_OFF));
            invoke(null,"syncMenuEnabledStates",new Class[0]);
            check(!mapViewRow.isEnabled(),"alt_map_view must grey out when CarPlay on Cluster is Off");
            check(!scaleRow.isEnabled(),"alt_scale must grey out when CarPlay on Cluster is Off");
            put(UI,null,"currentAltScreen",Integer.valueOf(CarPlaySettingsUi.ALTSCREEN_ON));
            invoke(null,"syncMenuEnabledStates",new Class[0]);
            check(mapViewRow.isEnabled(),"alt_map_view must re-enable when CarPlay on Cluster is On");
            check(scaleRow.isEnabled(),"alt_scale must re-enable when CarPlay on Cluster is On");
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
            put(UI,null,"currentTouchpadMode",Integer.valueOf(CarPlaySettingsUi.TOUCHPAD_MODE_DPAD));
            invoke(null,"syncMenuEnabledStates",new Class[0]);
            check(!CarPlaySettingsUi.isTouchpadCursorMode(),"D-pad mode getter mismatch");
            check(!speed.isEnabled(),"cursor speed must disable in D-pad mode");
            put(UI,null,"currentTouchpadMode",Integer.valueOf(CarPlaySettingsUi.TOUCHPAD_MODE_CURSOR));
            invoke(null,"syncMenuEnabledStates",new Class[0]);
            check(CarPlaySettingsUi.isTouchpadCursorMode(),"cursor mode getter mismatch");
            check(speed.isEnabled(),"cursor speed must re-enable in Cursor mode");
            put(MenuController.class,menu,"focusedIndex",new MenuItemIndex(1,0));
        }
        void verify(boolean enabled) throws Exception {
            check(audio.isEnabled()==enabled && mix.isEnabled()==enabled,"wrong native enabled state");
            check(menu.getChildrenSize()==MAIN_ROWS && menu.getChild(5)==audio && menu.getChild(6)==mix,"rows removed/reordered");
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
        verifyVehicleCardNavigationHint();
        verifyAppLinksOemSubmenu();
        System.out.println("CarPlaySettingsAvailabilityTest: PASS (native disabled, saved values, stable focus/bindings, HMI queue, late/repeated detection, OEM AppLinks submenu)");
    }

    static void verifyVehicleCardNavigationHint() throws Exception {
        Fixture f = new Fixture(21);
        MenuItemController row = (MenuItemController) f.screen.findViews(CarPlaySettingsUi.MODEL_VEHICLE_CARD)[0];
        MenuItemController notice = (MenuItemController) field(UI, "vehicleCardNoticeItem").get(null);
        check(f.menu.getChild(f.menu.getMenuItemIndex(row).widget + 1) == notice && !notice.isFocusable(),
            "notice must be a static row adjacent to the position choice");
        CarPlaySettingsUi.selectAltUrl(CarPlaySettingsUi.ALT_URL_CARDS_ALWAYS);
        CarPlaySettingsUi.selectAltLayout(CarPlaySettingsUi.ALT_LAYOUT_LEFT);
        check(!notice.isVisible(), "no notice while vehicle card is off");
        vehicleCard.itemSelected(1, 0);
        check(notice.isVisible() && notice.getLabelId() == 2501617,
            "same-side settings must show planned move right even before navigation and with other focus");
        CarPlaySettingsUi.showVehicleCardAvoidance(3);
        CarPlaySettingsUi.showVehicleCardAvoidance(3);
        check(events.size() == 1 && notice.getLabelId() == 2501617,
            "passive vehicle updates should queue once and touch no widget off the HMI thread");
        drain();
        check(notice.isVisible() && notice.getLabelId() == 2501614, "active navigation must show actual temporary right");
        check(vehicleCard.getValue() == 1 && storedSettings.get(1049) == 1, "avoidance must keep the saved left choice");
        CarPlaySettingsUi.showVehicleCardAvoidance(0);
        drain();
        check(notice.isVisible() && notice.getLabelId() == 2501615, "compact pause must replace the position notice");
        CarPlaySettingsUi.showVehicleCardAvoidance(3);
        CarPlaySettingsUi.showVehicleCardAvoidance(-1);
        drain();
        check(notice.isVisible() && notice.getLabelId() == 2501617,
            "route end must keep the planned notice while the chosen positions still conflict");
        CarPlaySettingsUi.selectAltLayout(CarPlaySettingsUi.ALT_LAYOUT_RIGHT);
        check(!notice.isVisible(), "notice hides as soon as the chosen positions no longer conflict");
        vehicleCard.itemSelected(3, 0);
        check(notice.isVisible() && notice.getLabelId() == 2501616, "right-side conflict plans a move left");
        CarPlaySettingsUi.showVehicleCardAvoidance(1);
        drain();
        check(notice.isVisible() && notice.getLabelId() == 2501613, "temporary left status appears during navigation");
        CarPlaySettingsUi.showVehicleCardAvoidance(-1);
        drain();
        check(f.menu.getFocusedIndex().equals(new MenuItemIndex(1, 0)), "the notice must not change menu focus");
        vehicleCard.itemSelected(0, 0);
        check(!notice.isVisible(), "turning the card off hides the notice");
        CarPlaySettingsUi.selectAltUrl(CarPlaySettingsUi.ALT_URL_MAP_WHEN_RGI);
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

        MenuItemController favBtns = (MenuItemController) f.menu.getChild(MAIN_ROWS - 1);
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

        /* Back once -> restores PAGE_MAIN with original breadcrumb & intact bindings. */
        check(Boolean.TRUE.equals(invoke(nav, "handleBack", new Class[0])), "Back to PAGE_MAIN");
        check(crumbLbl.getTextIds()[0] == 2500907, "original Options breadcrumb must be restored");
        check(titleLbl.getTextIds()[0] == CarPlaySettingsUi.TEXT_TITLE, "CarPlay settings title restored");
        check(f.menu.getChildrenSize() == MAIN_ROWS, "all main items must be restored");
        check(f.menu.getChild(5) == f.audio && f.menu.getChild(6) == f.mix, "original main widgets must be preserved");
        mgr.onDeviceChanged(null, false);
    }

    static String getDynamicTextForTest(int id) throws Exception {
        Class<?> cls = Class.forName("com.luka.carplay.connectivity.AppLinksSettingsMenu");
        Method m = cls.getDeclaredMethod("getDynamicText", new Class[]{ int.class });
        m.setAccessible(true);
        return (String) m.invoke(null, new Object[]{ Integer.valueOf(id) });
    }
}
