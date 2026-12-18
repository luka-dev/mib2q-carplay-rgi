import com.luka.carplay.cluster.ClusterLayerController;
import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.core.AltScreenModule;
import com.luka.carplay.rgd.GatedCombiService;
import com.luka.carplay.framework.Log;
import de.audi.app.bap.fw.functiontypes.BAPFunctionPropertyFSG;
import de.audi.app.combi.bap.app.navi.AppConnectorNavi;
import de.audi.app.combi.bap.app.navi.BAPIndicationHandlerNavi;
import de.audi.app.combi.bap.app.navi.CombiModuleNavi;
import de.audi.app.navi.evo.map.MapManagerEvo;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.storage.IStorageAccess;
import de.audi.tghu.navi.app.NavigationEnv;
import de.audi.tghu.navi.app.cluster.AltScreenCombiBAPListener;
import de.audi.tghu.navi.app.cluster.ClusterService;
import de.audi.tghu.navi.app.map.AbstractMap;
import de.audi.tghu.navi.app.map.handler.ISetupHandler;
import de.audi.tghu.navi.app.map.instances.MapMain;
import de.audi.atip.interapp.combi.bap.navi.CombiBAPServiceNavi;
import de.audi.atip.interapp.combi.bap.navi.CombiBAPServiceNaviListener;
import de.audi.atip.mmicombi.IViewSizeManager;
import de.audi.tghu.fwhmi.IDisplayManagerKombiControl;
import de.vw.mib.bap.generated.navsd.serializer.*;
import de.vw.mib.bap.requests.StatusProperty;
import java.lang.reflect.*;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import sun.misc.Unsafe;

/** Real patched listener -> stock MU1316 super -> real RG gate -> Status sink.
 * Checks layer ordering at the exact outgoing acknowledgement boundary. */
public final class ClusterKdkBapChainTest {
    public static final class Service extends ClusterService {
        int supplement;
        Service() { super(null,null,null,null,null,null); }
        public void setSupplementaryMap(int view, boolean visible) { supplement = view; }
    }
    /** Only the BAP transport is replaced; exercise the firmware's SetGet comparisons
     * and the real status sender's read/modify/write of each composite property. */
    public static final class Property extends BAPFunctionPropertyFSG {
        StatusProperty last;
        int replies;
        Property() { super(null, 43); }
        public StatusProperty getLastStatus() { return last; }
        public void sendStatusIfChanged(StatusProperty status) { last = status; replies++; }
        public void resendLastStatus() { replies++; }
    }
    public static final class Module extends CombiModuleNavi {
        Property color, view, scale;
        Module() { super(null, null); }
        public BAPFunctionPropertyFSG getBAPFunctionPropertyFSG(int id) {
            if (id == 43) return color;
            if (id == 44) return view;
            if (id == 45) return scale;
            throw new AssertionError("Unexpected map function " + id);
        }
    }
    public static final class Menu extends BAPIndicationHandlerNavi {
        AltScreenCombiBAPListener listener;
        Menu() { super(null); }
        public CombiBAPServiceNaviListener getNaviService() { return listener; }
        void color(Property p, int color) {
            MapColorAndType_Status prev = (MapColorAndType_Status)p.last;
            MapColorAndType_SetGet req = new MapColorAndType_SetGet();
            req.activeMapType = prev.activeMapType;
            req.mainMapSetup = prev.mainMapSetup;
            req.colour = color;
            int before = p.replies;
            processMapColorAndTypeSetGet(p, req);
            MapColorAndType_Status reply = (MapColorAndType_Status)p.last;
            ClusterKdkSyncTest.check(p.replies == before + 1 && reply.colour == color
                && reply.activeMapType == 2 && reply.mainMapSetup == 1
                && reply.supportedMapTypes.position3DMapIsSupported, "bad color SetGet " + color);
        }
        void view(Property p, int view, int supplementary) {
            MapViewAndOrientation_Status prev = (MapViewAndOrientation_Status)p.last;
            MapViewAndOrientation_SetGet req = new MapViewAndOrientation_SetGet();
            req.mapView = view;
            req.supplementaryMapView = supplementary;
            req.mapVisibility.lvdsMapIsVisible = prev.mapVisibility.lvdsMapIsVisible;
            req.mapVisibility.supplementaryMapViewIsVisible = prev.mapVisibility.supplementaryMapViewIsVisible;
            req.mapOrientation = prev.mapOrientation;
            int before = p.replies;
            processMapViewAndOrientationSetGet(p, req);
            MapViewAndOrientation_Status reply = (MapViewAndOrientation_Status)p.last;
            ClusterKdkSyncTest.check(p.replies == before + 1 && reply.mapView == 0
                && reply.supplementaryMapView == supplementary && reply.mapOrientation == 2
                && reply.mapVisibility.lvdsMapIsVisible, "bad view SetGet " + view);
        }
    }
    static void mapOptions(Unsafe u, AltScreenCombiBAPListener listener, Service service, Object log) throws Exception {
        Module module = (Module)u.allocateInstance(Module.class);
        module.color = (Property)u.allocateInstance(Property.class);
        module.color.last = new MapColorAndType_Status();
        module.view = (Property)u.allocateInstance(Property.class);
        module.view.last = new MapViewAndOrientation_Status();
        module.scale = (Property)u.allocateInstance(Property.class);
        module.scale.last = new MapScale_Status();
        AppConnectorNavi sender = (AppConnectorNavi)u.allocateInstance(AppConnectorNavi.class);
        set(sender, "moduleFsg", module);
        set(sender, "logChannel", log);
        Menu menu = (Menu)u.allocateInstance(Menu.class);
        set(menu, "logChannel", log);
        menu.listener = listener;
        GatedCombiService gate = new GatedCombiService(sender);
        set(listener, "combiservice", gate);
        set(listener, "mapView", 1);
        gate.updateMapType(2, 1);
        gate.updateSupportedMapTypes(true, 6);
        gate.updateMapColor(0);
        gate.updateMapView(1, 0);
        gate.updateSupportedMapViews(7, 5);
        gate.updateMapVisibility(true, false);
        gate.updateMapOrientation(2);
        gate.setMapOverlayBlocked(true);
        ClusterKdkSyncTest.check(((MapColorAndType_Status)module.color.last).colour == 0, "takeover did BAP I/O");
        gate.replayPending();
        ClusterKdkSyncTest.check(((MapColorAndType_Status)module.color.last).colour == 2, "Automatic not seeded");
        MapViewAndOrientation_Status v = (MapViewAndOrientation_Status)module.view.last;
        ClusterKdkSyncTest.check(v.mapView == 0 && v.supportedMapViews.standardMapIsSupported
            && !v.supportedMapViews.googleEarthMapIsSupported && !v.supportedMapViews.trafficMapIsSupported
            && v.supportedSupplementaryMapViews._1BoxSupported, "CarPlay advertised Audi layers");

        // No native MapManager is installed: neither selection may reach its setters.
        clusterColors(menu, module.color);
        menu.view(module.view, 1, 0);
        menu.view(module.view, 2, 1);
        menu.view(module.view, 0, 1);
        ClusterKdkSyncTest.check(service.supplement == 1, "supplementary view lost");
        gate.updateMapColor(1);
        gate.updateMapView(2, 1);
        gate.updateSupportedMapViews(5, 3);
        v = (MapViewAndOrientation_Status)module.view.last;
        ClusterKdkSyncTest.check(((MapColorAndType_Status)module.color.last).colour == 2
            && v.mapView == 0 && !v.supportedMapViews.trafficMapIsSupported
            && v.supportedSupplementaryMapViews.compassSupported, "native change crossed the map gate");
        gate.setMapOverlayBlocked(false);
        gate.replayPending();
        v = (MapViewAndOrientation_Status)module.view.last;
        ClusterKdkSyncTest.check(((MapColorAndType_Status)module.color.last).colour == 1
            && v.mapView == 2 && v.supplementaryMapView == 1 && v.supportedMapViews.trafficMapIsSupported
            && !v.supportedMapViews.googleEarthMapIsSupported, "latest native map options not restored");
        stockColors(u, menu, module.color);
    }

    static void clusterColors(Menu menu, Property color) throws Exception {
        int[] saved = {-1}, lightWrites = {0};
        CountDownLatch savedLight = new CountDownLatch(1);
        ClassLoader loader = ClusterKdkBapChainTest.class.getClassLoader();
        Object storage = Proxy.newProxyInstance(loader, new Class[]{IStorageAccess.class}, (o, m, a) -> {
            if (!m.getName().equals("setInt") || !a[0].equals(1009) || !a[1].equals(1035))
                throw new AssertionError(m.getName());
            if (a[2].equals(1) && ++lightWrites[0] == 1) throw new IllegalStateException("storage offline");
            saved[0] = (Integer)a[2];
            if (saved[0] == 1) savedLight.countDown();
            return null;
        });
        Field fw = CarPlaySettingsUi.class.getDeclaredField("fw");
        fw.setAccessible(true);
        Object previous = fw.get(null);
        fw.set(null, Proxy.newProxyInstance(loader, new Class[]{IFrameworkAccess.class}, (o, m, a) -> {
            if (m.getName().equals("getStorageMgr")) return storage;
            throw new AssertionError(m.getName());
        }));
        try {
            ClusterKdkSyncTest.field("navActive", Boolean.FALSE);
            menu.color(color, 1);
            ClusterKdkSyncTest.check(CarPlaySettingsUi.getAltStyle() == 2 && saved[0] == 2, "Night did not save Dark");
            int replies;
            synchronized (CarPlaySettingsUi.class) {
                menu.color(color, 0);
                menu.color(color, 0); // The stock handler resends Status without calling setMapColor.
                ClusterKdkSyncTest.check(CarPlaySettingsUi.getAltStyle() == 1 && saved[0] == 2
                    && lightWrites[0] == 1, "expected live Light with one failed write");
                replies = color.replies;
            }
            ClusterKdkSyncTest.check(savedLight.await(4, TimeUnit.SECONDS), "unchanged menu color never persisted");
            ClusterKdkSyncTest.check(lightWrites[0] == 2 && saved[0] == 1 && color.replies == replies,
                "save retry changed the BAP reply or stored the wrong style");
            ClusterKdkSyncTest.field("navActive", Boolean.TRUE);
            menu.color(color, 2);
            ClusterKdkSyncTest.check(CarPlaySettingsUi.getAltStyle() == 0 && saved[0] == 0, "Auto did not clear the override");
        } finally {
            fw.set(null, previous);
        }
    }

    static void stockColors(Unsafe u, Menu menu, Property color) throws Exception {
        final int[] applied = {-1};
        ClassLoader loader = ClusterKdkBapChainTest.class.getClassLoader();
        NavigationEnv env = (NavigationEnv)u.allocateInstance(NavigationEnv.class);
        set(env, "framework", Proxy.newProxyInstance(loader, new Class[]{IFrameworkAccess.class},
            (o, m, a) -> {
                if (m.getName().equals("getSysConst")) return 0;
                throw new AssertionError(m.getName());
            }));
        MapMain main = (MapMain)u.allocateInstance(MapMain.class);
        set(main, "setupHandler", Proxy.newProxyInstance(loader, new Class[]{ISetupHandler.class},
            (o, m, a) -> {
                if (m.getName().equals("isInitializationPhasefinished")) return true;
                if (m.getName().equals("setOption")) { applied[0] = (Integer)a[1]; return null; }
                throw new AssertionError(m.getName());
            }));
        MapManagerEvo maps = (MapManagerEvo)u.allocateInstance(MapManagerEvo.class);
        set(maps, "maps", new AbstractMap[]{main, null, null, null});
        set(menu.listener, "env", env);
        set(menu.listener, "mapManager", maps);
        CarPlaySettingsUi.selectAltScreen(0);
        menu.color(color, 0);
        ClusterKdkSyncTest.check(applied[0] == 0 && AltScreenModule.isConnected(), "guidance over stock map stole Day");
        ClusterKdkSyncTest.field("connected", Boolean.FALSE);
        CarPlaySettingsUi.selectAltScreen(1);
        menu.color(color, 1);
        ClusterKdkSyncTest.check(applied[0] == 1, "disconnected Night did not reach Audi");
        ClusterKdkSyncTest.field("connected", Boolean.TRUE);
        ClusterKdkSyncTest.field("platformSupported", Boolean.FALSE);
        menu.color(color, 2);
        ClusterKdkSyncTest.check(applied[0] == 2, "unsupported cluster lost the Audi setting");
    }
    static void set(Object object,String name,Object value) throws Exception {
        for(Class c=object.getClass();c!=null;c=c.getSuperclass()) {
            try {Field f=c.getDeclaredField(name);f.setAccessible(true);f.set(object,value);return;}
            catch(NoSuchFieldException e) { }
        }
        throw new NoSuchFieldException(name);
    }
    public static void main(String[] args) throws Exception {
        Log.setLevel(-1);
        Field uf=Unsafe.class.getDeclaredField("theUnsafe");uf.setAccessible(true);
        Unsafe u=(Unsafe)uf.get(null);
        final ClusterKdkSyncTest capture=new ClusterKdkSyncTest();
        IDisplayManagerKombiControl dm=(IDisplayManagerKombiControl)Proxy.newProxyInstance(
            ClusterKdkBapChainTest.class.getClassLoader(),new Class[]{IDisplayManagerKombiControl.class},capture);
        ClusterKdkSyncTest.field("platformSupported",Boolean.TRUE);
        ClusterKdkSyncTest.field("connected",Boolean.TRUE);ClusterKdkSyncTest.field("navActive",Boolean.TRUE);
        ClusterLayerController.bind(dm,1);
        ClusterLayerController.apply(dm,1,null,false,0,true);
        final int[] acknowledgements={0,0};
        CombiBAPServiceNavi sink=(CombiBAPServiceNavi)Proxy.newProxyInstance(
            ClusterKdkBapChainTest.class.getClassLoader(),new Class[]{CombiBAPServiceNavi.class},new InvocationHandler(){
                public Object invoke(Object p,Method m,Object[] a) {
                    if(m.getName().equals("updateMapVisibility")) {
                        boolean visible=((Boolean)a[1]).booleanValue();
                        ClusterKdkSyncTest.check(capture.opacity(98)==(visible?100:0),"Status sent before layer visibility applied");
                        acknowledgements[0]++;
                    }
                    if(m.getName().equals("updateMapPresentation")) {
                        boolean popup=((Boolean)a[0]).booleanValue();
                        ClusterKdkSyncTest.check(ClusterLayerController.maneuverViewport()[2]==(popup?210:328),"Status sent before VC stage applied");
                        acknowledgements[1]++;
                    }
                    return null;
                }
            });
        GatedCombiService gate=new GatedCombiService(sink);gate.setRouteGuidanceBlocked(true);
        AltScreenCombiBAPListener listener=(AltScreenCombiBAPListener)u.allocateInstance(AltScreenCombiBAPListener.class);
        Constructor log=Class.forName("com.luka.carplay.rgd.BAPBridge$SilentLogChannel").getDeclaredConstructor();log.setAccessible(true);
        set(listener,"logChannel",log.newInstance());set(listener,"combiservice",gate);
        Service service=(Service)u.allocateInstance(Service.class);
        set(listener,"clusterservice",service);
        set(listener,"viewSizeManagerFPK",Proxy.newProxyInstance(ClusterKdkBapChainTest.class.getClassLoader(),
            new Class[]{IViewSizeManager.class},new InvocationHandler(){
                public Object invoke(Object p,Method m,Object[] a) {return null;}
            }));
        listener.setMapPresentation(true,false,false);
        listener.setMapVisibility(false,true);capture.visible(100,0,100);
        listener.setMapVisibility(false,false);capture.visible(0,0,0);
        listener.setMapPresentation(false,false,false);capture.visible(0,0,0);
        listener.setMapVisibility(false,true);capture.visible(100,100,0);
        listener.setMapVisibility(false,true);capture.visible(100,100,0);
        // Internal stock changes bypass setMapVisibility(boolean, boolean).
        listener.setSupplementaryMapVisibility(false,true);capture.visible(0,0,0);
        listener.setMapVisibility(false,true,true);capture.visible(100,100,0);
        ClusterKdkSyncTest.check(acknowledgements[0]==6 && acknowledgements[1]==2,"stock Status acknowledgements lost through RG gate");
        mapOptions(u, listener, service, log.newInstance());
        System.out.println("ClusterKdkBapChainTest: KDK, map options, SetGet replies and native restoration PASS");
    }
}
