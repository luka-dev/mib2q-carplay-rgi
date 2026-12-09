package com.luka.carplay.core;

import com.luka.carplay.bus.CarplayBus;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.HMIService;
import de.audi.atip.hmi.view.IScreenManager;
import de.audi.atip.hmi.view.Screen;
import de.audi.atip.log.LogChannel;
import de.audi.tghu.hmi.evo.IPartialPopupControllerEvo;
import de.esolutions.hmi.widgets.audi.base.AbstractWidget;
import de.esolutions.hmi.widgets.audi.evo.high.PartialPopupManagerEvoHigh;
import java.io.DataOutputStream;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.net.ServerSocket;
import java.net.Socket;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.concurrent.TimeUnit;
import org.dsi.ifc.carplay.AppState;
import org.dsi.ifc.carplay.DSICarplay;
import sun.misc.Unsafe;

/** Exercises CarPlayFuelSearch state/bus gating and PartialPopupManagerEvoHigh popup 400103 guard. */
public final class VehicleFuelSearchTest {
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

    private static void check(boolean ok, String why) {
        if (!ok) throw new AssertionError(why);
    }

    private static CarplayBus newEphemeralBus() throws Exception {
        Constructor c = CarplayBus.class.getDeclaredConstructor(Integer.TYPE);
        c.setAccessible(true);
        return (CarplayBus)c.newInstance(Integer.valueOf(0));
    }

    private static int busPort(CarplayBus bus) throws Exception {
        Field lockF = CarplayBus.class.getDeclaredField("lock"); lockF.setAccessible(true);
        Field ssF = CarplayBus.class.getDeclaredField("serverSocket"); ssF.setAccessible(true);
        long end = System.nanoTime() + TimeUnit.SECONDS.toNanos(3);
        while (System.nanoTime() < end) {
            synchronized (lockF.get(bus)) {
                ServerSocket s = (ServerSocket)ssF.get(bus);
                if (s != null) return s.getLocalPort();
            }
            Thread.sleep(1);
        }
        throw new AssertionError("bus server did not start");
    }

    private static void sendSubFrame(Socket peer, int mask) throws Exception {
        DataOutputStream out = new DataOutputStream(peer.getOutputStream());
        out.writeInt(CarplayBus.MAGIC);
        out.writeInt(1);
        out.writeShort(CarplayBus.EVT_VEHICLE_STATUS_SUB);
        out.writeByte(CarplayBus.FLAG_BINARY | CarplayBus.FLAG_STICKY);
        out.writeByte(0);
        out.writeInt(1);
        out.writeByte(mask);
        out.flush();
    }

    private static void awaitSuppress(boolean expected, String why) throws Exception {
        long end = System.nanoTime() + TimeUnit.SECONDS.toNanos(3);
        while (System.nanoTime() < end) {
            if (CarPlayFuelSearch.suppressNativeOffer() == expected) return;
            Thread.sleep(1);
        }
        check(false, why + ": suppressNativeOffer remained " + CarPlayFuelSearch.suppressNativeOffer());
    }

    private static void mode(int id, int owner, int validity) {
        CarPlayFuelSearch.updateMode(new AppState[] {new AppState(id, owner, 0)}, validity);
    }

    private static void setField(Object target, String name, Object val) throws Exception {
        for (Class c = target.getClass(); c != null; c = c.getSuperclass()) {
            try {
                Field f = c.getDeclaredField(name);
                f.setAccessible(true);
                f.set(target, val);
                return;
            } catch (NoSuchFieldException ignored) {}
        }
        throw new NoSuchFieldException(name);
    }

    private static Object proxy(Class iface, final InvocationHandler h) {
        return Proxy.newProxyInstance(VehicleFuelSearchTest.class.getClassLoader(), new Class[] {iface}, h);
    }

    private static int invokeDoShowPopup(PartialPopupManagerEvoHigh mgr, IPartialPopupControllerEvo popup)
            throws Exception {
        Method m = PartialPopupManagerEvoHigh.class.getDeclaredMethod(
            "doShowPopup", IPartialPopupControllerEvo.class, Integer.TYPE);
        m.setAccessible(true);
        return ((Integer)m.invoke(mgr, popup, Integer.valueOf(0))).intValue();
    }

    public static void main(String[] args) throws Exception {
        CarplayBus bus = newEphemeralBus();
        CarPlayFuelSearch.attachBusForTest(bus);
        bus.start();
        Socket peer = new Socket("127.0.0.1", busPort(bus));
        try {
            long end = System.nanoTime() + TimeUnit.SECONDS.toNanos(3);
            while (!bus.isConnected() && System.nanoTime() < end) Thread.sleep(1);
            check(bus.isConnected(), "ephemeral bus connected");

            CarPlayFuelSearch.session(false);
            mode(DSICarplay.APPLICATIONID_NAVIGATION, DSICarplay.APPLICATIONOWNER_DEVICE, 1);
            check(!CarPlayFuelSearch.suppressNativeOffer(), "disconnected callback");

            sendSubFrame(peer, CarPlayFuelSearch.WANT_RANGE_WARNING);
            CarPlayFuelSearch.session(true);
            awaitSuppress(true, "early navigation preserved across session(true)");

            mode(DSICarplay.APPLICATIONID_PHONE, DSICarplay.APPLICATIONOWNER_DEVICE, 1);
            check(!CarPlayFuelSearch.suppressNativeOffer(), "phone app is not guidance");

            mode(DSICarplay.APPLICATIONID_NAVIGATION, DSICarplay.APPLICATIONOWNER_DEVICE, 1);
            awaitSuppress(true, "subscribed phone guidance");

            mode(DSICarplay.APPLICATIONID_NAVIGATION, DSICarplay.APPLICATIONOWNER_DEVICE, 1 | 0x80);
            check(CarPlayFuelSearch.suppressNativeOffer(), "valid confirmation snapshot");

            mode(DSICarplay.APPLICATIONID_SPEECH, DSICarplay.APPLICATIONOWNER_DEVICE, 1);
            check(!CarPlayFuelSearch.suppressNativeOffer(), "navigation disappearing from AppState[] clears guidance");

            mode(DSICarplay.APPLICATIONID_NAVIGATION, DSICarplay.APPLICATIONOWNER_DEVICE, 1);
            check(CarPlayFuelSearch.suppressNativeOffer(), "navigation back in AppState[] restores guidance");

            mode(DSICarplay.APPLICATIONID_NAVIGATION, DSICarplay.APPLICATIONOWNER_MAINUNIT, 1);
            check(!CarPlayFuelSearch.suppressNativeOffer(), "native guidance restores popup");

            mode(DSICarplay.APPLICATIONID_NAVIGATION, DSICarplay.APPLICATIONOWNER_DEVICE, 1);
            check(CarPlayFuelSearch.suppressNativeOffer(), "device guidance again");

            CarPlayFuelSearch.updateMode(null, 0x80);
            check(!CarPlayFuelSearch.suppressNativeOffer(), "invalid mode clears guidance");

            mode(DSICarplay.APPLICATIONID_NAVIGATION, DSICarplay.APPLICATIONOWNER_DEVICE, 1);
            check(CarPlayFuelSearch.suppressNativeOffer(), "restored device guidance");

            sendSubFrame(peer, 0);
            awaitSuppress(false, "0xA102 clears RangeWarning subscription");

            sendSubFrame(peer, CarPlayFuelSearch.WANT_RANGE_WARNING);
            awaitSuppress(true, "re-subscribed RangeWarning");

            CarPlayFuelSearch.session(false);
            check(!CarPlayFuelSearch.suppressNativeOffer(), "disconnect clears session");
            CarPlayFuelSearch.session(true);
            check(!CarPlayFuelSearch.suppressNativeOffer(), "reconnect clears stale phoneGuidance");

            mode(DSICarplay.APPLICATIONID_NAVIGATION, DSICarplay.APPLICATIONOWNER_DEVICE, 1);
            check(CarPlayFuelSearch.suppressNativeOffer(), "active phone guidance + subscribed bus");

            /* Seed AbstractWidget.framework before loading AbstractPartialPopupManager/IWidgetLogChannel. */
            final LogChannel dummyLog = new LogChannel() {
                public boolean isInfo() { return false; }
                public boolean isDebug2() { return false; }
                public void log(int a, String b, Object c, Object d, Object e, Object f,
                                long g, long h, long i, int j, Throwable k) {}
                public void log(int a, int b, Object c, Object d, Object e, Object f,
                                long g, long h, long i, int j, Throwable k) {}
            };
            AbstractWidget.framework = (IFrameworkAccess)proxy(IFrameworkAccess.class, new InvocationHandler() {
                public Object invoke(Object p, Method m, Object[] a) {
                    return "getLogChannel".equals(m.getName()) ? dummyLog : null;
                }
            });

            /* Exercise PartialPopupManagerEvoHigh directly for popup 400103 (gas warning). */
            final int[] shown = {0};
            IPartialPopupControllerEvo fuelPopup = (IPartialPopupControllerEvo)proxy(
                IPartialPopupControllerEvo.class, new InvocationHandler() {
                    public Object invoke(Object p, Method m, Object[] a) {
                        String n = m.getName();
                        if ("getID".equals(n)) return Integer.valueOf(CarPlayFuelSearch.FUEL_WARNING_POPUP_ID);
                        if ("getSlot".equals(n)) return Integer.valueOf(3);
                        if ("getPriority".equals(n)) return Integer.valueOf(250);
                        if ("getStyle".equals(n)) return Integer.valueOf(1);
                        if ("isPopupActive".equals(n)) return Boolean.TRUE;
                        if ("isShowImmediately".equals(n)) return Boolean.FALSE;
                        if ("isVisible".equals(n)) return Boolean.FALSE;
                        if ("show".equals(n)) { shown[0]++; return Integer.valueOf(1); }
                        return m.getReturnType() == Integer.TYPE ? Integer.valueOf(0)
                             : m.getReturnType() == Boolean.TYPE ? Boolean.FALSE : null;
                    }
                });
            PartialPopupManagerEvoHigh mgr =
                (PartialPopupManagerEvoHigh)U.allocateInstance(PartialPopupManagerEvoHigh.class);
            setField(mgr, "registeredAtDrawerFocusManager", Boolean.TRUE);
            setField(mgr, "partialPopupsGloballyEnabled", Boolean.TRUE);
            Map popups = new HashMap();
            popups.put(Integer.valueOf(CarPlayFuelSearch.FUEL_WARNING_POPUP_ID), fuelPopup);
            setField(mgr, "popups", popups);
            setField(mgr, "blockedPopups", new HashSet());
            setField(mgr, "partialPopupListenerList", new HashMap());
            List[] queues = new List[14];
            for (int i = 0; i < queues.length; i++) queues[i] = new ArrayList();
            setField(mgr, "waitingPopupsQueues", queues);
            setField(mgr, "currentVisiblePopups", new IPartialPopupControllerEvo[14]);
            setField(mgr, "currentAnimatingPopups", new IPartialPopupControllerEvo[14]);
            setField(mgr, "currentConnectedScreen", proxy(Screen.class, new InvocationHandler() {
                public Object invoke(Object p, Method m, Object[] a) {
                    if ("getID".equals(m.getName())) return Integer.valueOf(0);
                    return m.getReturnType() == Boolean.TYPE ? Boolean.FALSE
                         : m.getReturnType() == Integer.TYPE ? Integer.valueOf(0) : null;
                }
            }));
            setField(mgr, "screenManager", proxy(IScreenManager.class, new InvocationHandler() {
                public Object invoke(Object p, Method m, Object[] a) { return Boolean.FALSE; }
            }));
            final HMIService hmi = (HMIService)proxy(HMIService.class, new InvocationHandler() {
                public Object invoke(Object p, Method m, Object[] a) { return Integer.valueOf(0); }
            });
            setField(mgr, "framework", proxy(IFrameworkAccess.class, new InvocationHandler() {
                public Object invoke(Object p, Method m, Object[] a) {
                    return "getHMIService".equals(m.getName()) ? hmi : null;
                }
            }));

            check(mgr.showPopup(CarPlayFuelSearch.FUEL_WARNING_POPUP_ID) == 2 && shown[0] == 0,
                "showPopup(400103) must suppress gas warning while CarPlay guides");
            check(invokeDoShowPopup(mgr, fuelPopup) == 2 && shown[0] == 0,
                "doShowPopup(400103) must suppress queued gas warning replay while CarPlay guides");

            peer.close();
            awaitSuppress(false, "dropped CarplayBus must stop suppressing native fuel warning");

            check(mgr.showPopup(CarPlayFuelSearch.FUEL_WARNING_POPUP_ID) == 1 && shown[0] == 1,
                "showPopup(400103) must restore stock gas warning once bus drops");
            System.out.println("VehicleFuelSearchTest: state machine, bus gating, and PartialPopupManagerEvoHigh(400103) PASS");
        } finally {
            try { peer.close(); } catch (Exception ignored) {}
            CarPlayFuelSearch.attachBusForTest(null);
            bus.stop();
        }
    }
}
