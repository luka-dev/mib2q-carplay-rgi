/* VehicleDataSurvey: off unless carplay_verbose is on, subscribes to the listed attributes only,
 * calls no setter, and reports offered options, value ranges and update gaps.  Runs on the stock
 * classes of every firmware, because the DSI structs are not the same everywhere. */
package com.luka.carplay.core;

import com.luka.carplay.framework.Log;

import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

import org.dsi.ifc.carkombi.BCViewOptions;
import org.dsi.ifc.carkombi.DSICarKombi;
import org.dsi.ifc.carvehiclestates.DSICarVehicleStates;
import org.dsi.ifc.carvehiclestates.DynamicVehicleInfoHighFrequent;
import org.dsi.ifc.global.CarBCSpeed;
import org.dsi.ifc.global.CarViewOption;
import org.osgi.framework.ServiceReference;

public final class VehicleDataSurveyTest {
    /* "service.method[attrs]" for every call on a DSI service. */
    private static final List<String> calls = new ArrayList<String>();
    private static int registered, unregistered, taken, released;

    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    private static void has(String text, String part) {
        check(text.indexOf(part) >= 0, "missing <" + part + "> in <" + text + ">");
    }

    private static Object mock(Class<?> type, InvocationHandler h) {
        return Proxy.newProxyInstance(VehicleDataSurveyTest.class.getClassLoader(), new Class<?>[]{ type }, h);
    }

    private static Object nothing(Class<?> r) {
        if (!r.isPrimitive() || r == void.class) return null;
        if (r == boolean.class) return Boolean.FALSE;
        if (r == long.class) return Long.valueOf(0);
        return Integer.valueOf(0);
    }

    private static FrameworkRef framework() {
        final Object fw = mock(de.audi.atip.base.IFrameworkAccess.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) { return nothing(m.getReturnType()); }
        });
        final Object registration = mock(org.osgi.framework.ServiceRegistration.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                if (m.getName().equals("unregister")) unregistered++;
                return nothing(m.getReturnType());
            }
        });
        final Object services = mock(de.audi.app.terminalmode.osgi.IServiceManager.class, new InvocationHandler() {
            private Class<?> wanted;
            public Object invoke(Object p, Method m, Object[] a) {
                String n = m.getName();
                if (n.equals("getServiceReferences") && a[0] instanceof Class) {
                    wanted = (Class<?>)a[0];
                    return new ServiceReference[]{ (ServiceReference)mock(ServiceReference.class, this) };
                }
                if (n.equals("getService")) { taken++; return service(wanted); }
                if (n.equals("releaseService")) released++;
                if (n.equals("registerDSIListener")) { registered++; return registration; }
                return nothing(m.getReturnType());
            }
        });
        return new FrameworkRef((de.audi.app.terminalmode.IContext)mock(de.audi.app.terminalmode.IContext.class,
            new InvocationHandler() {
                public Object invoke(Object p, Method m, Object[] a) {
                    if (m.getName().equals("getFramework")) return fw;
                    if (m.getName().equals("getServiceManager")) return services;
                    return nothing(m.getReturnType());
                }
            }));
    }

    private static Object service(final Class<?> type) {
        return mock(type, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                if (m.getDeclaringClass() != Object.class) synchronized (calls) {
                    calls.add(type.getSimpleName() + "." + m.getName()
                        + (a != null && a[0] instanceof int[] ? Arrays.toString((int[])a[0]) : ""));
                }
                return nothing(m.getReturnType());
            }
        });
    }

    private static int count(String call) {
        int n = 0;
        synchronized (calls) { for (String c : calls) if (c.equals(call)) n++; }
        return n;
    }

    private static final String[] SURVEY = { "DSICarVehicleStates.%s[12, 13, 14, 15, 16, 17]", "DSICarKombi.%s[4, 63, 64]" };

    private static void session(boolean verbose) {
        calls.clear();
        registered = unregistered = taken = released = 0;
        Log.setLevel(verbose ? Log.I : Log.W);
        VehicleDataModule mod = new VehicleDataModule();
        check(mod.start(framework()), "start");
        mod.stop();
        for (String s : SURVEY) {
            check(count(String.format(s, "setNotification")) == (verbose ? 1 : 0), s + " subscribed, verbose=" + verbose);
            check(count(String.format(s, "clearNotification")) == (verbose ? 1 : 0), s + " cleared, verbose=" + verbose);
        }
        for (String c : calls) check(c.indexOf(".setNotification[") > 0 || c.indexOf(".clearNotification[") > 0, "not read-only: " + c);
        check(registered == (verbose ? 5 : 3) && unregistered == registered, "listeners " + registered + "/" + unregistered);
        check(taken == registered && released == taken, "services " + taken + "/" + released);
    }

    private static CarViewOption option(int state, int reason) {
        CarViewOption o = new CarViewOption();
        o.state = state;
        o.reason = reason;
        return o;
    }

    private static void options() throws Exception {
        org.dsi.ifc.carvehiclestates.DynamicVehicleInfoMidFrequentViewOptions m =
            new org.dsi.ifc.carvehiclestates.DynamicVehicleInfoMidFrequentViewOptions();
        m.gearboxOilTemperature = option(2, 0);
        m.batteryVoltage = option(1, 5);
        m.tirePressureFrontLeft = option(0, 0);
        String s = VehicleDataSurvey.Options.describe(m, null);
        has(s, "offered: gearboxOilTemperature; not accessible: batteryVoltage(reason 5); not in this car:");
        has(s.substring(s.indexOf("not in this car:")), " tirePressureFrontLeft");
        has(s.substring(s.indexOf("not in this car:")), " currentGear");

        BCViewOptions k = new BCViewOptions();
        k.oilTemperatureValue = option(2, 0);
        k.totalDistance = option(2, 0);
        s = VehicleDataSurvey.Options.describe(k, new String[]{ "oilTemperatureValue", "coolantTemperature" });
        check(s.equals("offered: oilTemperatureValue; not accessible: none; not in this car: coolantTemperature"), s);
    }

    private static void values() {
        VehicleDataSurvey.Stream st = new VehicleDataSurvey.Stream("high");
        check(st.describe().equals("high: 0 valid, 0 invalid"), st.describe());
        DynamicVehicleInfoHighFrequent d = new DynamicVehicleInfoHighFrequent();
        d.engineSpeed = 800;
        d.lateralAcceleration = -0.25f;
        d.vehicleSpeed = new CarBCSpeed(1, 50f, 0);
        st.update(d, 1, 1000L);
        d.engineSpeed = 3000;
        d.lateralAcceleration = Float.NaN;
        st.update(d, 1, 1100L);
        d.engineSpeed = 2000;
        d.lateralAcceleration = 0.5f;
        st.update(d, 1, 1400L);
        String s = st.describe();
        has(s, "high: 3 valid, 0 invalid, every 200 ms, longest gap 300 ms");
        has(s, " engineSpeed=800..3000(2)");
        has(s, " lateralAcceleration=-0.25..0.5(1)");
        has(s, " vehicleSpeed.speedValue=50");
        has(s, " yawRate=0");
        has(s, " realVehicleSpeed.speedValue=-");
        check(s.indexOf("error") < 0, s);

        st.update(null, 0, 1500L);                          /* invalid: no gap across it */
        st.update(d, 1, 90000L);
        st.update(d, 1, 5000L);                             /* the unit set its clock back */
        has(st.describe(), "high: 5 valid, 1 invalid, every 200 ms, longest gap 300 ms");
    }

    public static void main(String[] args) throws Exception {
        for (int a : VehicleDataSurvey.VEHICLE_ATTRS)
            check(a != DSICarVehicleStates.ATTR_VINDATA && a != DSICarVehicleStates.ATTR_KEYDATA, "private attribute " + a);
        check(DSICarVehicleStates.ATTR_DYNAMICVEHICLEINFOMIDFREQUENT == 15
            && DSICarVehicleStates.ATTR_SEMISTATICVEHICLEDATA == 17
            && DSICarKombi.ATTR_BCVIEWOPTIONS == 4 && DSICarKombi.ATTR_BCCOOLANTTEMPERATURE == 63
            && DSICarKombi.ATTR_BCOILTEMPERATUREVALUE == 64, "attribute ids");
        options();
        values();
        session(false);
        session(true);
        System.out.println("VehicleDataSurveyTest: off by default, read-only, options, ranges and gaps PASS");
    }
}
