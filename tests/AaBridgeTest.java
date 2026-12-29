package com.luka.carplay.aa;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.framework.Log;
import de.audi.app.terminalmode.IContext;
import de.audi.app.terminalmode.ITerminalLogger;
import de.audi.app.terminalmode.device.IActiveDeviceStateListener;
import de.audi.app.terminalmode.device.IDeviceManager;
import de.audi.app.terminalmode.device.TMDevice;
import de.audi.app.terminalmode.smartphone.androidauto2.AndroidAuto2ListenerDistributor;
import de.audi.app.terminalmode.smartphone.androidauto2.nav.AndroidAuto2NavHandler;
import de.audi.atip.log.LogChannel;
import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.net.URL;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import org.dsi.ifc.androidauto2.DSIAndroidAuto2;
import sun.misc.Unsafe;

/**
 * The stock Android Auto classes of one firmware with this jar in front, and the real bridge:
 * constructor hooks, phone session, turn events to the bus.  Only CarPlayApp is a stand-in.
 * args: "patched" (US/EU jar) or "stock" (CN jar: Android Auto stays stock).
 */
public final class AaBridgeTest {
    private static final String DIR = "de/audi/app/terminalmode/smartphone/androidauto2/";
    private static final String[][] CLASSES = {
        {DIR + "AndroidAuto2ListenerDistributor.class", "fe512c158974f34c8aa5b765f399231ce119334a026b08ad53ac6fe64ec760bf"},
        {DIR + "nav/AndroidAuto2NavHandler.class", "39f2d7390a992bef85b3ae13c8c4bfc7968d8c193769583e7abb6dbbaf1e1b6a"}};
    private static final List<Object> deviceListeners = new ArrayList<Object>();
    private static final List<int[]> subscriptions = new ArrayList<int[]>();
    private static final List<CarplayBus.Data> frames = new ArrayList<CarplayBus.Data>();

    private static void check(boolean ok, String what) { if (!ok) throw new AssertionError(what); }

    private static Object field(Class<?> c, Object o, String name) throws Exception {
        Field f = c.getDeclaredField(name);
        f.setAccessible(true);
        return f.get(o);
    }

    private static void set(Class<?> c, Object o, String name, Object v) throws Exception {
        Field f = c.getDeclaredField(name);
        f.setAccessible(true);
        f.set(o, v);
    }

    private static String sha(URL url) throws Exception {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        InputStream in = url.openStream();
        try { for (int b; (b = in.read()) >= 0;) out.write(b); }
        finally { in.close(); }
        StringBuilder s = new StringBuilder();
        for (byte b : MessageDigest.getInstance("SHA-256").digest(out.toByteArray())) s.append(String.format("%02x", b));
        return s.toString();
    }

    /** The jar patches exactly the class this firmware has, or leaves it alone. */
    private static void sources(boolean patched) throws Exception {
        for (String[] c : CLASSES) {
            List<URL> urls = Collections.list(AaBridgeTest.class.getClassLoader().getResources(c[0]));
            check(urls.size() == (patched ? 2 : 1), c[0] + " copies: " + urls);
            if (patched) check(sha(urls.get(1)).equals(c[1]), "patched from another class than this firmware's: " + c[0]);
        }
    }

    private static Object proxy(Class<?> type, InvocationHandler h) {
        return Proxy.newProxyInstance(AaBridgeTest.class.getClassLoader(), new Class<?>[] {type}, h);
    }

    private static final LogChannel LOG = new LogChannel() {
        public void log(int a, String b, Object c, Object d, Object e, Object f,
                        long g, long h, long i, int j, Throwable k) { }
        public void log(int a, int b, Object c, Object d, Object e, Object f,
                        long g, long h, long i, int j, Throwable k) { }
    };

    private static IContext context() {
        final Object devices = proxy(IDeviceManager.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                if (m.getName().equals("addActiveDeviceListener")) deviceListeners.add(a[0]);
                return null;
            }
        });
        final Object logger = proxy(ITerminalLogger.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) { return LOG; }
        });
        return (IContext) proxy(IContext.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                if (m.getName().equals("getDeviceManager")) return devices;
                if (m.getName().equals("getLogger")) return logger;
                return null;
            }
        });
    }

    private static DSIAndroidAuto2 dsi() {
        return (DSIAndroidAuto2) proxy(DSIAndroidAuto2.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                if (m.getName().equals("setNotification")) subscriptions.add((int[]) a[0]);
                return null;
            }
        });
    }

    /** Constructor side effects only: both stock super-chains are left as they are. */
    private static AndroidAuto2ListenerDistributor construct(IContext context) {
        AndroidAuto2ListenerDistributor d = new AndroidAuto2ListenerDistributor(context);
        new AndroidAuto2NavHandler(null, dsi(), null, context);
        return d;
    }

    public static class Phone extends TMDevice {
        ConnectionState state;
        Phone() { super(null); }
        public boolean isAndroidAutoDevice() { return true; }
        public boolean isCarplayDevice() { return false; }
        public ConnectionState connectionState() { return state; }
    }

    private static CarplayBus.Data next() throws Exception {
        long end = System.currentTimeMillis() + 3000;
        synchronized (frames) {
            while (frames.isEmpty()) {
                long left = end - System.currentTimeMillis();
                check(left > 0, "no frame");
                frames.wait(left);
            }
            return frames.remove(0);
        }
    }

    private static void none(String what) throws Exception {
        Thread.sleep(100);
        synchronized (frames) { check(frames.isEmpty(), what); }
    }

    private static void session(AndroidAuto2ListenerDistributor d, AaBridge bridge) throws Exception {
        CarplayBus.getInstance().on(CarplayBus.EVT_RGD_UPDATE, new CarplayBus.Listener() {
            public void onFrame(int type, int flags, byte[] payload, int len) {
                synchronized (frames) { frames.add(CarplayBus.parseText(payload, len)); frames.notifyAll(); }
            }
        });
        Field unsafe = Unsafe.class.getDeclaredField("theUnsafe");
        unsafe.setAccessible(true);
        Phone phone = (Phone) ((Unsafe) unsafe.get(null)).allocateInstance(Phone.class);
        IActiveDeviceStateListener devices = (IActiveDeviceStateListener) deviceListeners.get(0);

        d.updateNavigationNextTurnEvent("Early", 1, AaManeuverMap.EV_TURN, 0, 0, 1);
        none("turn without a phone session");
        phone.state = TMDevice.ConnectionState.ACTIVATING;
        devices.updateActiveDeviceState(phone);
        phone.state = TMDevice.ConnectionState.ACTIVE;
        devices.updateActiveDeviceState(phone);
        check(CarPlayApp.starts == 1, "one start per session");
        check(next().num("route_state", -1) == 0, "session starts without a route");

        d.updateNavigationNextTurnEvent("Main St", 1, AaManeuverMap.EV_TURN, 0, 0, 1);
        CarplayBus.Data f = next();
        check(f.num("route_state", -1) == 1 && "Main St".equals(f.str("m0_after_road")), "turn frame");
        d.updateNavigationNextTurnDistance(300, 20, 1);
        check(next().num("dist_maneuver_m", -1) == 300, "distance frame");
        d.updateNavigationNextTurnDistance(300, 19, 1);
        none("unchanged distance sent");

        bridge.poll(System.currentTimeMillis() + 14L * 60L * 1000L);
        none("route ended before 15 minutes");
        bridge.poll(System.currentTimeMillis() + 16L * 60L * 1000L);
        check(next().num("route_state", -1) == 0, "silent route not ended");

        d.updateNavigationNextTurnEvent("Oak Ave", 2, AaManeuverMap.EV_TURN, 0, 0, 1);
        check(next().num("route_state", -1) == 1, "route after the silent one");
        phone.state = TMDevice.ConnectionState.NOT_ATTACHED;
        devices.updateActiveDeviceState(phone);
        check(CarPlayApp.stops == 1, "session not stopped");
        check(next().num("route_state", -1) == 0, "route left on the cluster after the phone");

        /* A CarPlay phone took over: nothing of Android Auto reaches its session. */
        phone.state = TMDevice.ConnectionState.ACTIVE;
        devices.updateActiveDeviceState(phone);
        next();
        CarPlayApp.androidAuto = false;
        CarPlayApp.carPlay = true;
        d.updateNavigationNextTurnEvent("Elm St", 1, AaManeuverMap.EV_TURN, 0, 0, 1);
        none("Android Auto turn in a CarPlay session");
        devices.updateActiveDeviceState(null);
        none("Android Auto route end in a CarPlay session");
        check(CarPlayApp.carPlay && CarPlayApp.stops == 1, "CarPlay session touched");
    }

    public static void main(String[] args) throws Exception {
        Log.setLevel(-1);
        boolean patched = args[0].equals("patched");
        sources(patched);

        /* Default: no marker file on this host. */
        construct(context());
        check(field(AaBridge.class, null, "instance") == null && deviceListeners.isEmpty() && subscriptions.isEmpty(),
            "bridge attached without android_auto.on");

        set(AaBridge.class, null, "enabled", Boolean.TRUE);
        IContext context = context();
        AndroidAuto2ListenerDistributor d = construct(context);
        AaBridge bridge = (AaBridge) field(AaBridge.class, null, "instance");
        if (patched) {
            check(bridge != null && deviceListeners.size() == 1, "bridge not attached");
            check(subscriptions.size() == 1 && Arrays.equals(subscriptions.get(0), new int[] {
                DSIAndroidAuto2.ATTR_NAVIGATIONNEXTTURNEVENT, DSIAndroidAuto2.ATTR_NAVIGATIONNEXTTURNDISTANCE}),
                "next-turn subscription");
            construct(context);
            check(field(AaBridge.class, null, "instance") == bridge && deviceListeners.size() == 1, "second bridge");
            session(d, bridge);
        } else {
            check(bridge == null && subscriptions.isEmpty(), "CN Android Auto is not stock");
        }
        System.out.println("AaBridgeTest: " + args[0] + " PASS");
        System.exit(0);
    }
}
