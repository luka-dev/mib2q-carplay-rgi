package com.luka.carplay.rgd;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.cluster.ClusterLayerController;
import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.core.AltScreenModule;
import com.luka.carplay.core.AltScreenNavStatusGate;
import com.luka.carplay.framework.Log;
import de.audi.atip.interapp.combi.bap.navi.CombiBAPServiceNavi;
import de.audi.tghu.navi.app.cluster.ClusterService;
import de.audi.tghu.navi.app.command.DSIResponseContainer;
import java.lang.reflect.*;
import java.util.*;

/** Audi's route guidance with a phone connected: it owns the cluster and HUD whenever the phone
 * has no route.  Real parser, bridge, gate and context choice; the stock navigator, its
 * dispatcher and the BAP endpoint are controlled here. */
public final class NativeGuidanceCoexistTest {
    static int checks;
    static void check(boolean ok, String why) { checks++; if (!ok) throw new AssertionError(why); }
    static Field field(Class<?> c, String name) throws Exception {
        for (; c != null; c = c.getSuperclass())
            try { Field f = c.getDeclaredField(name); f.setAccessible(true); return f; }
            catch (NoSuchFieldException e) { }
        throw new NoSuchFieldException(name);
    }
    static void set(Object o, String name, Object v) throws Exception { field(o.getClass(), name).set(o, v); }
    static void state(Class<?> c, String name, Object v) throws Exception { field(c, name).set(null, v); }
    static Object state(Class<?> c, String name) throws Exception { return field(c, name).get(null); }

    /** Both writers end here: Audi's through the gate, the phone's directly. */
    static final class Endpoint implements InvocationHandler {
        final List<String> calls = new ArrayList<String>();
        int status = -1;
        public Object invoke(Object proxy, Method m, Object[] a) {
            calls.add(m.getName());
            if (m.getName().equals("updateRGStatus")) status = ((Integer)a[0]).intValue();
            return null;
        }
        CombiBAPServiceNavi service() {
            return (CombiBAPServiceNavi)Proxy.newProxyInstance(getClass().getClassLoader(),
                new Class[]{CombiBAPServiceNavi.class}, this);
        }
    }
    public static final class Cluster extends ClusterService {
        DSIResponseContainer container;
        CombiBAPServiceNavi output;
        Cluster() { super(null, null, null, null, null, null); }
        public DSIResponseContainer getDSIResponseContainer() { return container; }
        public boolean isNativeRgActive() { return container.isRgActive(); }
        public CombiBAPServiceNavi getCombiBAPListenerCombiService() { return output; }
        public void setCombiBAPListenerCombiService(CombiBAPServiceNavi s) { output = s; }
        public void setRouteGuidanceAborted() { }
        public void setCarPlayRgiActive(boolean active) { }
        public void updateRGIString(short[] data) { }
        public void triggerRefreshRGIValid() { }
    }
    static final class Renderer extends RendererServer {
        public boolean isReady() { return true; }
        public boolean isFrameReady() { return true; }
        public boolean isConnected() { return true; }
        public boolean everConnected() { return true; }
        public boolean connect() { return true; }
        public void dispose() { }
        public boolean sendClear() { return true; }
        public boolean sendVisibleArea(int x, int y, int w, int h) { return true; }
        boolean sendLaneGuidance(LaneGuidanceSnapshot s) { return true; }
        public boolean sendProgress(int level, int mode, int state) { return true; }
        public boolean sendManeuver(int icon, int dir, int exit, int side, int[] roads,
                int level, int mode, int perspective) { return true; }
        public boolean sendBapProgressManeuver(int icon, int dir, int exit, int side, int[] roads,
                int level, int mode, int perspective, boolean refresh, boolean snap, int progress) { return true; }
    }

    static final class Fixture {
        final LinkedList<Runnable> jobs = new LinkedList<Runnable>();
        final Endpoint bap = new Endpoint();
        final Cluster cluster = StockNavigation.allocate(Cluster.class);
        final StockNavigation audi;
        final BAPBridge bridge = new BAPBridge();
        final RouteGuidance rg = new RouteGuidance();
        int generation = 100;

        Fixture() throws Exception {
            cluster.container = new DSIResponseContainer();
            audi = StockNavigation.install(cluster);
            Class<?> gate = AltScreenNavStatusGate.class;
            synchronized (gate) {
                state(gate, "gate", null); state(gate, "clusterService", null);
                state(gate, "desiredRouteBlocked", false); state(gate, "desiredCurrentPositionBlocked", false);
                state(gate, "desiredMapOverlayBlocked", false); state(gate, "installScheduled", false);
                final ClusterService service = cluster;
                Class<?> access = Class.forName("com.luka.carplay.core.AltScreenNavStatusGate$NavigationAccess");
                state(gate, "navigationAccess", Proxy.newProxyInstance(access.getClassLoader(), new Class[]{access},
                    new InvocationHandler() { public Object invoke(Object p, Method m, Object[] a) {
                        if (m.getName().equals("cluster")) return service;
                        synchronized (jobs) { jobs.add((Runnable)a[0]); }
                        return Boolean.TRUE;
                    }}));
            }
            cluster.output = AltScreenNavStatusGate.prepareCombiBAPService(cluster, bap.service());
            audi(0);
            state(AltScreenModule.class, "platformSupported", true);
            state(AltScreenModule.class, "connected", true);
            state(AltScreenModule.class, "nativeGuidance", false);
            state(AltScreenModule.class, "desiredCtx", AltScreenModule.CTX_CLUSTER_MAP);
            AltScreenModule.setNavActive(false);
            AltScreenModule.setFarHold(false);
            /* RgdModule.start(), without the bus and the worker thread. */
            set(bridge, "initialized", true);
            set(bridge, "appConnectorNavi", bap.service());
            set(bridge, "rendererClient", new Renderer());
            set(rg, "bap", bridge);
            check(rg.prepareTakeover(), "ClusterService not found at connect");
            set(rg, "running", true);
        }
        void drain() {
            for (;;) {
                Runnable r;
                synchronized (jobs) { if (jobs.isEmpty()) return; r = jobs.removeFirst(); }
                r.run();
            }
        }
        /** Audi's route starts (1) or ends (0): DSI container, ClusterService edge, BAP output. */
        void audi(int status) throws Exception {
            boolean on = status != 0;
            cluster.container.setRgActive(on);
            audi.route = on;
            AltScreenModule.onNativeGuidance(on);
            cluster.output.updateRGStatus(status);
            cluster.output.updateActiveRGType(4);
            cluster.output.updateManeuverState(on ? 1 : 0);
        }
        void phone(String text) throws Exception {
            byte[] b = text.getBytes("UTF-8");
            rg.onFrame(CarplayBus.EVT_RGD_UPDATE, 0, b, b.length);
        }
        void phoneRoute(int distance) throws Exception {
            phone("route_generation:n:" + (++generation) + "\nsource_supports_rg:n:1\nroute_state:n:1\n"
                + "maneuver_count:n:1\nmaneuver_list:s:0\nm0_ver:n:1\nm0_type:n:2\nm0_exit_angle:n:90\n"
                + "m0_junction_type:n:0\ndist_maneuver_m:n:" + distance + "\n");
        }
        void phoneRouteEnd() throws Exception {
            phone("route_state:n:0\nmaneuver_count:n:0\nmaneuver_list:s:\n");
        }
        void disconnect() throws Exception { rg.stop(); rg.disengageTakeover(); }
        boolean blocked() { return ((GatedCombiService)cluster.output).blockRouteGuidance; }
        boolean replay() throws Exception {
            Method m = RouteGuidance.class.getDeclaredMethod("driveCachedPresentation"); m.setAccessible(true);
            return ((Boolean)m.invoke(rg)).booleanValue();
        }
    }
    static int ctx() throws Exception { return ((Integer)state(AltScreenModule.class, "desiredCtx")).intValue(); }

    /** #115: the phone is connected for music only. */
    static void audiRouteWithIdlePhone() throws Exception {
        Fixture f = new Fixture();
        f.phone("route_generation:n:100\nroute_state:n:0\ndisconnect_reason:s:new_identify\n");
        f.audi(1);
        check(!f.replay(), "the worker keeps retrying a takeover without a phone route");
        check(f.audi.stops == 0 && !f.blocked(), "an idle phone stopped or hid Audi's route");
        check(f.bap.status == 1, "Audi's guidance did not reach the cluster");
        f.bap.calls.clear();
        f.disconnect(); f.drain();
        check(f.audi.stops == 0 && f.bap.status == 1, "the disconnect wiped Audi's guidance");
        check(!f.bap.calls.contains("updateLaneGuidance"), "the disconnect cleared outputs the phone never owned");
    }
    static void phoneRouteBetweenAudiRoutes() throws Exception {
        Fixture f = new Fixture();
        f.audi(1);
        f.phoneRoute(200);
        check(f.audi.stops == 1 && f.blocked() && f.bap.status == 1, "phone route did not replace Audi's");
        f.bap.calls.clear();
        f.audi(0);
        check(f.bap.calls.isEmpty(), "Audi's stop reached the cluster during the phone's route");
        f.phoneRouteEnd();
        check(f.bap.status == 0, "phone guidance not withdrawn");
        f.drain();
        check(!f.blocked(), "the gate stayed shut after the phone's route");
        f.audi(1);
        check(f.bap.status == 1 && !f.replay() && f.audi.stops == 1, "Audi's next route is not shown");
        f.phoneRoute(200);
        check(f.audi.stops == 2 && f.blocked(), "a second phone route did not replace Audi's");
        f.disconnect(); f.drain();
        check(!f.blocked(), "the gate stayed shut after the disconnect");
    }
    /** The driver starts Audi's navigation during a phone route: iOS then ends its own. */
    static void audiRouteEndsPhoneRoute() throws Exception {
        Fixture f = new Fixture();
        f.phoneRoute(200);
        check(f.audi.stops == 0 && f.blocked(), "phone route not shown");
        f.audi(1);
        f.phoneRouteEnd();
        check(f.bap.status == 0, "Audi's guidance came back before the phone's was cleared");
        f.drain();
        check(f.bap.status == 1 && f.audi.stops == 0, "Audi's running route was not replayed");
    }
    /** "Hidden" keeps the overlay closed far from the turn, but the phone's route still counts. */
    static void hiddenPhoneRoute() throws Exception {
        int saved = ((Integer)state(CarPlaySettingsUi.class, "currentRgiFar")).intValue();
        state(CarPlaySettingsUi.class, "currentRgiFar", CarPlaySettingsUi.RGI_FAR_HIDDEN);
        try {
            Fixture f = new Fixture();
            f.audi(1);
            f.phoneRoute(20000);
            check(!((Boolean)field(RouteGuidance.class, "rgActive").get(f.rg)).booleanValue(), "setup: overlay closed");
            check(f.audi.stops == 1 && f.blocked(), "a far phone route left Audi's guidance running");
            f.audi(0);
            f.phone("dist_maneuver_m:n:100\n");
            check(f.bap.status == 1, "setup: overlay open");
            f.phone("dist_maneuver_m:n:20000\n"); f.drain();
            check(f.bap.status == 0 && f.blocked(), "closing the overlay ended the takeover");
            f.phoneRouteEnd(); f.drain();
            check(!f.blocked() && f.audi.stops == 1, "route end while closed kept the takeover");
        } finally { state(CarPlaySettingsUi.class, "currentRgiFar", saved); }
    }
    static void navigationNotReady() throws Exception {
        Fixture f = new Fixture();
        f.audi(1);
        de.audi.tghu.navi.app.routeguidance.IRouteManager routes = f.audi.routes;
        f.audi.routes = null;
        f.phoneRoute(200);
        check(!f.blocked() && !f.bridge.isTakeoverEngaged(), "takeover claimed without an answer from Navigation");
        check(f.replay() && f.audi.stops == 0, "start not retried");
        f.audi.routes = routes;
        f.replay();
        check(f.audi.stops == 1 && f.blocked() && f.bridge.isTakeoverEngaged(), "retry did not take over");
        f.disconnect();
    }
    static void routeGuidanceSwitchedOff() throws Exception {
        int saved = ((Integer)state(CarPlaySettingsUi.class, "currentRgiEnabled")).intValue();
        try {
            Fixture f = new Fixture();
            f.phoneRoute(200);
            check(f.blocked(), "setup: phone route");
            state(CarPlaySettingsUi.class, "currentRgiEnabled", 1 - saved);
            check(!CarPlaySettingsUi.isRgiEnabled(), "setup: Route Guidance off");
            f.replay(); f.drain();
            check(!f.blocked(), "Route Guidance off kept the takeover");
            f.audi(1);
            f.phone("dist_maneuver_m:n:150\n");
            check(f.audi.stops == 0 && f.bap.status == 1, "Route Guidance off still replaced Audi's route");
        } finally { state(CarPlaySettingsUi.class, "currentRgiEnabled", saved); }
    }
    static void clusterContext() throws Exception {
        Fixture f = new Fixture();
        check(ctx() == AltScreenModule.CTX_CLUSTER_MAP && AltScreenModule.isConnected(), "setup: phone map");
        f.audi(1);
        check(ctx() == AltScreenModule.CTX_STOCK_CLUSTER && !AltScreenModule.isConnected()
            && !AltScreenModule.isClusterMapActive(), "ctx 81 cannot show Audi's arrow");
        AltScreenModule.setNavActive(true);
        check(ctx() == AltScreenModule.CTX_CLUSTER && AltScreenModule.isClusterMapActive(), "phone route over Audi's");
        f.audi(0);
        check(ctx() == AltScreenModule.CTX_CLUSTER, "Audi's stop moved the phone's context");
        ClusterLayerController.onVcVisibility(true);
        AltScreenModule.setNavActive(false);
        check(ctx() == AltScreenModule.CTX_CLUSTER, "setup: context held until the VC closes the slot");
        f.audi(1);
        check(ctx() == AltScreenModule.CTX_STOCK_CLUSTER && !AltScreenModule.isNavActive(),
            "the held context delayed Audi's arrow");
        AltScreenModule.setNavActive(true);
        AltScreenModule.setNavActive(false);
        check(ctx() == AltScreenModule.CTX_STOCK_CLUSTER, "the VC slot stays open for Audi: do not wait");
        ClusterLayerController.onVcVisibility(false);
        f.audi(0);
        check(ctx() == AltScreenModule.CTX_CLUSTER_MAP, "phone map did not return after Audi's route");
        state(AltScreenModule.class, "connected", false);
        f.audi(1);
        check(((Boolean)state(AltScreenModule.class, "nativeGuidance")).booleanValue(),
            "a route started before the phone connects is forgotten");
    }
    /** The real stock callback feeds the context choice. */
    static void stockCallback() throws Exception {
        new Fixture();
        ClusterService stock = StockNavigation.allocate(ClusterService.class);
        Constructor<?> log = Class.forName("com.luka.carplay.rgd.BAPBridge$SilentLogChannel").getDeclaredConstructor();
        log.setAccessible(true);
        set(stock, "logChannel", log.newInstance());
        try { stock.updateRgActive(true); } catch (NullPointerException e) { /* the rest of the app is absent */ }
        check(ctx() == AltScreenModule.CTX_STOCK_CLUSTER, "ClusterService.updateRgActive not connected");
    }
    public static void main(String[] args) throws Exception {
        Log.setLevel(-1);
        try {
            audiRouteWithIdlePhone(); phoneRouteBetweenAudiRoutes(); audiRouteEndsPhoneRoute(); hiddenPhoneRoute();
            navigationNotReady(); routeGuidanceSwitchedOff(); clusterContext(); stockCallback();
        } finally { StockNavigation.uninstall(); }
        System.out.println("NativeGuidanceCoexistTest: PASS (" + checks + " checks)");
    }
}
