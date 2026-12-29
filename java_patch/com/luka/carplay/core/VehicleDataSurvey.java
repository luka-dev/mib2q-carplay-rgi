/*
 * VehicleDataSurvey -- reports which vehicle data this car really delivers over DSI.
 *
 * The DSI structs have a field for boost, oil and gearbox temperature, acceleration, torque and
 * more on every car, but a field says nothing about whether the car fills it.  This class listens
 * and writes to /tmp/carplay_java.log:
 *
 *   - what the car offers: one line per view-options update that changes something
 *   - every REPORT_TICKS and at stop: one line per data stream with its update rate, its longest
 *     gap and, per field, the range seen and how often the value changed.  A field that keeps one
 *     value for a whole drive is one the car does not fill.
 *
 * It only subscribes; it calls no setter.  It runs only while carplay_verbose is on, owned by
 * VehicleDataModule.  VIN, key data and mileage are not subscribed, so they cannot reach the log.
 *
 * Fields are found by reflection: the structs differ between firmwares, and a direct reference to
 * a field that one of them lacks would be a link error there.
 */
package com.luka.carplay.core;

import com.luka.carplay.framework.Log;

import java.lang.reflect.Field;
import java.lang.reflect.Modifier;
import java.util.ArrayList;

import org.dsi.ifc.carkombi.BCViewOptions;
import org.dsi.ifc.carkombi.DSICarKombi;
import org.dsi.ifc.carkombi.DSICarKombiListener;
import org.dsi.ifc.carvehiclestates.DSICarVehicleStates;
import org.dsi.ifc.carvehiclestates.DSICarVehicleStatesListener;
import org.dsi.ifc.carvehiclestates.DynamicVehicleInfoHighFrequent;
import org.dsi.ifc.carvehiclestates.DynamicVehicleInfoHighFrequentViewOptions;
import org.dsi.ifc.carvehiclestates.DynamicVehicleInfoMidFrequent;
import org.dsi.ifc.carvehiclestates.DynamicVehicleInfoMidFrequentViewOptions;
import org.dsi.ifc.carvehiclestates.DynamicVehicleInfoSCR;
import org.dsi.ifc.carvehiclestates.KeyData;
import org.dsi.ifc.carvehiclestates.OilLevelData;
import org.dsi.ifc.carvehiclestates.SemiStaticDataViewOptions;
import org.dsi.ifc.carvehiclestates.SemiStaticVehicleData;
import org.dsi.ifc.carvehiclestates.VehicleInfoViewOptions;
import org.dsi.ifc.global.CarBCTemperature;
import org.dsi.ifc.global.CarViewOption;

final class VehicleDataSurvey {
    private static final String TAG = "VehicleSurvey";
    static final int REPORT_TICKS = 600;                    /* 2 min of VehicleDataModule's 200 ms */
    private static final int ATTR_VALID = 1;
    /* CarConstants.VIEWOPTIONSTATE_* */
    private static final int OPTION_NOT_ACCESSIBLE = 1, OPTION_NORMAL_OPERATION = 2;

    /* Stock attribute ids: the three view options (12, 13, 16) and the data they describe. */
    static final int[] VEHICLE_ATTRS = { 12, 13, 14, 15, 16, 17 };
    /* BCViewOptions, BCCoolantTemperature, BCOilTemperatureValue. */
    static final int[] KOMBI_ATTRS = { 4, 63, 64 };
    private static final String[] KOMBI_OPTIONS = { "oilTemperatureValue", "coolantTemperature" };

    private final Stream high = new Stream("high frequent"), mid = new Stream("mid frequent"),
        limits = new Stream("engine limits"), oil = new Stream("oil temperature"),
        coolant = new Stream("coolant temperature");
    private final Stream[] streams = { high, mid, limits, oil, coolant };
    private final Options highOptions = new Options("high frequent"), midOptions = new Options("mid frequent"),
        limitOptions = new Options("engine limits"), kombiOptions = new Options("kombi");
    private final VehicleDataModule.Binding vehicle, kombi;

    VehicleDataSurvey() {
        vehicle = new VehicleDataModule.Binding("survey DSICarVehicleStates", DSICarVehicleStates.class,
            DSICarVehicleStatesListener.class, new VehicleListener(), VEHICLE_ATTRS);
        kombi = new VehicleDataModule.Binding("survey DSICarKombi", DSICarKombi.class,
            DSICarKombiListener.class, new KombiListener(), KOMBI_ATTRS);
    }

    /** Idempotent: a service that is not up yet is picked up by a later call. */
    void bind(FrameworkRef fw) {
        vehicle.bind(fw);
        kombi.bind(fw);
    }

    void report() {
        for (int i = 0; i < streams.length; i++) Log.i(TAG, streams[i].describe());
    }

    void stop() {
        vehicle.release();
        kombi.release();
        report();
    }

    /* ---------------- what the car offers ---------------- */

    static final class Options {
        private final String name;
        private String last;

        Options(String name) { this.name = name; }

        void update(Object options, String[] only) {
            String now;
            try { now = describe(options, only); }
            catch (Throwable t) { now = "unreadable: " + t; }
            synchronized (this) {
                if (now.equals(last)) return;
                last = now;
            }
            Log.i(TAG, name + " " + now);
        }

        static String describe(Object options, String[] only) throws IllegalAccessException {
            StringBuffer offered = new StringBuffer(), blocked = new StringBuffer(), absent = new StringBuffer();
            Field[] fields = options.getClass().getFields();
            for (int i = 0; i < fields.length; i++) {
                if (fields[i].getType() != CarViewOption.class) continue;
                String field = fields[i].getName();
                if (only != null && !contains(only, field)) continue;
                CarViewOption o = (CarViewOption)fields[i].get(options);
                if (o != null && o.state == OPTION_NORMAL_OPERATION) offered.append(' ').append(field);
                else if (o != null && o.state == OPTION_NOT_ACCESSIBLE)
                    blocked.append(' ').append(field).append("(reason ").append(o.reason).append(')');
                else absent.append(' ').append(field);
            }
            return "offered:" + orNone(offered) + "; not accessible:" + orNone(blocked)
                + "; not in this car:" + orNone(absent);
        }

        private static String orNone(StringBuffer b) { return b.length() == 0 ? " none" : b.toString(); }

        private static boolean contains(String[] names, String name) {
            for (int i = 0; i < names.length; i++) if (names[i].equals(name)) return true;
            return false;
        }
    }

    /* ---------------- what the car sends ---------------- */

    static final class Stream {
        private final String name;
        private Value[] values;                             /* built from the first valid update */
        private int updates, invalid, intervals;
        private long lastAt = -1L, intervalSum, longestGap;
        private String error;

        Stream(String name) { this.name = name; }

        synchronized void update(Object data, int valid, long now) {
            if (valid != ATTR_VALID || data == null) { invalid++; lastAt = -1L; return; }
            updates++;
            /* The unit sets its clock while driving: a step back starts a new interval. */
            if (lastAt >= 0L && now >= lastAt) {
                long gap = now - lastAt;
                intervals++;
                intervalSum += gap;
                if (gap > longestGap) longestGap = gap;
            }
            lastAt = now;
            try {
                if (values == null) values = valuesOf(data.getClass());
                for (int i = 0; i < values.length; i++) values[i].read(data);
            } catch (Throwable t) { error = t.toString(); }  /* never into the DSI thread */
        }

        synchronized String describe() {
            StringBuffer b = new StringBuffer(name);
            b.append(": ").append(updates).append(" valid, ").append(invalid).append(" invalid");
            if (intervals > 0) b.append(", every ").append(intervalSum / intervals)
                .append(" ms, longest gap ").append(longestGap).append(" ms");
            if (values != null) for (int i = 0; i < values.length; i++) values[i].describe(b);
            if (error != null) b.append(" error=").append(error);
            return b.toString();
        }

        /* Numbers and booleans, and those of a nested org.dsi.ifc.global value (speed, temperature).
         * Strings and arrays are left out. */
        private static Value[] valuesOf(Class type) {
            ArrayList found = new ArrayList();
            Field[] fields = type.getFields();
            for (int i = 0; i < fields.length; i++) {
                if (Modifier.isStatic(fields[i].getModifiers())) continue;
                Class t = fields[i].getType();
                if (t.isPrimitive()) found.add(new Value(null, fields[i]));
                else if (t.getName().startsWith("org.dsi.ifc.global.")) {
                    Field[] nested = t.getFields();
                    for (int j = 0; j < nested.length; j++)
                        if (!Modifier.isStatic(nested[j].getModifiers()) && nested[j].getType().isPrimitive())
                            found.add(new Value(fields[i], nested[j]));
                }
            }
            return (Value[])found.toArray(new Value[found.size()]);
        }
    }

    private static final class Value {
        private final Field parent, field;
        private boolean seen;
        private double min, max, last;
        private int changes;

        Value(Field parent, Field field) { this.parent = parent; this.field = field; }

        void read(Object data) throws IllegalAccessException {
            Object holder = parent == null ? data : parent.get(data);
            if (holder == null) return;
            double v = field.getType() == Boolean.TYPE ? (field.getBoolean(holder) ? 1.0 : 0.0)
                : field.getDouble(holder);
            if (v != v) return;                             /* NaN */
            if (!seen) { seen = true; min = max = last = v; return; }
            if (v != last) { changes++; last = v; }
            if (v < min) min = v;
            if (v > max) max = v;
        }

        void describe(StringBuffer b) {
            b.append(' ');
            if (parent != null) b.append(parent.getName()).append('.');
            b.append(field.getName()).append('=');
            if (!seen) { b.append('-'); return; }
            number(b, min);
            if (changes == 0) return;
            b.append("..");
            number(b, max);
            b.append('(').append(changes).append(')');
        }

        private static void number(StringBuffer b, double v) {
            double r = Math.rint(v * 1000.0) / 1000.0;
            if (r == Math.rint(r) && Math.abs(r) < 1e15) b.append((long)r);
            else b.append(r);
        }
    }

    /* ---------------- listeners ---------------- */

    private final class KombiListener extends KombiListenerBase {
        public void updateBCViewOptions(BCViewOptions o, int valid) {
            if (valid == ATTR_VALID && o != null) kombiOptions.update(o, KOMBI_OPTIONS);
        }
        public void updateBCOilTemperatureValue(CarBCTemperature t, int valid) {
            oil.update(t, valid, System.currentTimeMillis());
        }
        public void updateBCCoolantTemperature(CarBCTemperature t, int valid) {
            coolant.update(t, valid, System.currentTimeMillis());
        }
    }

    private final class VehicleListener implements DSICarVehicleStatesListener {
        public void updateDynamicVehicleInfoHighFrequentViewOptions(DynamicVehicleInfoHighFrequentViewOptions o, int valid) {
            if (valid == ATTR_VALID && o != null) highOptions.update(o, null);
        }
        public void updateDynamicVehicleInfoMidFrequentViewOptions(DynamicVehicleInfoMidFrequentViewOptions o, int valid) {
            if (valid == ATTR_VALID && o != null) midOptions.update(o, null);
        }
        public void updateSemiStaticVehicleDataViewOptions(SemiStaticDataViewOptions o, int valid) {
            if (valid == ATTR_VALID && o != null) limitOptions.update(o, null);
        }
        public void updateDynamicVehicleInfoHighFrequent(DynamicVehicleInfoHighFrequent d, int valid) {
            high.update(d, valid, System.currentTimeMillis());
        }
        public void updateDynamicVehicleInfoMidFrequent(DynamicVehicleInfoMidFrequent d, int valid) {
            mid.update(d, valid, System.currentTimeMillis());
        }
        public void updateSemiStaticVehicleData(SemiStaticVehicleData d, int valid) {
            limits.update(d, valid, System.currentTimeMillis());
        }

        public void asyncException(int errorCode, String errorString, int requestType) { }
        public void updateDynamicVehicleInfoSCR(DynamicVehicleInfoSCR d, int v) { }
        public void updateDrvSchoolSystem(boolean on, int v) { }
        public void updateKeyData(KeyData d, int v) { }
        public void updateKeyViewOption(CarViewOption o, int v) { }
        public void updateOilLevelData(OilLevelData d, int v) { }
        public void updateOilLevelViewOption(CarViewOption o, int v) { }
        public void updateVINData(String vin, int v) { }
        public void updateVINViewOption(CarViewOption o, int v) { }
        public void updateVehicleInfoViewOptions(VehicleInfoViewOptions o, int v) { }
    }
}
