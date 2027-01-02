package com.luka.carplay.rgd;

import de.audi.tghu.navi.app.Navigation;
import de.audi.tghu.navi.app.cluster.ClusterService;
import de.audi.tghu.navi.app.routeguidance.IRouteManager;
import java.lang.reflect.*;
import org.dsi.ifc.navigation.Route;
import sun.misc.Unsafe;

/** The Navigation singleton BAPBridge asks for Audi's route, without starting the stock app. */
public final class StockNavigation extends Navigation {
    ClusterService cluster;
    IRouteManager routes;
    boolean route;
    int stops;

    private StockNavigation() { super(null); }   // never run, see install()

    public IRouteManager getRouteManager() { return routes; }
    public ClusterService getClusterService() { return cluster; }

    static <T> T allocate(Class<T> type) throws Exception {
        Field f = Unsafe.class.getDeclaredField("theUnsafe"); f.setAccessible(true);
        return type.cast(((Unsafe)f.get(null)).allocateInstance(type));
    }

    static StockNavigation install(ClusterService cluster) throws Exception {
        final StockNavigation n = allocate(StockNavigation.class);
        n.cluster = cluster;
        n.routes = (IRouteManager)Proxy.newProxyInstance(StockNavigation.class.getClassLoader(),
            new Class[]{IRouteManager.class}, new InvocationHandler() {
                public Object invoke(Object proxy, Method m, Object[] args) throws Exception {
                    if (m.getName().equals("getRoute")) return n.route ? allocate(Route.class) : null;
                    if (m.getName().equals("stopRouteGuidance")) { n.stops++; return null; }
                    throw new AssertionError("unexpected route command: " + m.getName());
                }
            });
        instance = n;
        return n;
    }
    static void uninstall() { instance = null; }
}
