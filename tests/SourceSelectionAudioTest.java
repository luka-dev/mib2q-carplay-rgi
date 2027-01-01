package com.luka.carplay.input;

import de.audi.atip.log.LogChannel;
import java.lang.reflect.*;

/** The real (patched) LastmodeHandler and StartupState of each firmware: who gets the audio when
 *  Media becomes the last used application. */
public final class SourceSelectionAudioTest {
    private static final String P = "de.audi.atip.startup.";
    private static final LogChannel LOG = new LogChannel() {
        public void log(int a, String b, Object c, Object d, Object e, Object f, long g, long h, long i, int j, Throwable k) { }
        public void log(int a, int b, Object c, Object d, Object e, Object f, long g, long h, long i, int j, Throwable k) { }
    };
    private static sun.misc.Unsafe unsafe;

    private static void check(boolean ok, String what) { if (!ok) throw new AssertionError(what); }
    private static Object make(String c) throws Exception { return unsafe.allocateInstance(Class.forName(P + c)); }
    private static Field field(Object o, String name) throws Exception {
        Field f = o.getClass().getDeclaredField(name);
        f.setAccessible(true);
        return f;
    }

    private static int[] apps;

    /** A LastmodeHandler with CarPlay (48) as the audio application. */
    private static Object handler() throws Exception {
        final Object lm = make("LastmodeHandler"), st = make("StartupState"), sm = make("StartupManager");
        Object app = make("AppStateManager");
        Field[] all = sm.getClass().getDeclaredFields();
        for (int i = 0; i < all.length; i++) if (all[i].getType() == LogChannel.class) {
            all[i].setAccessible(true); if (!Modifier.isStatic(all[i].getModifiers())) all[i].set(sm, LOG);
        }
        field(sm, "appStateManager").set(sm, app);
        field(st, "logStartup").set(st, LOG);
        field(st, "startup").set(st, sm);
        field(st, "lastmodeHandler").set(st, lm);
        all = app.getClass().getDeclaredFields();
        for (int i = 0; i < all.length; i++) {
            all[i].setAccessible(true);
            if (Modifier.isStatic(all[i].getModifiers())) continue;
            if (all[i].getType() == LogChannel.class) all[i].set(app, LOG);
            if (java.util.Map.class.isAssignableFrom(all[i].getType())) all[i].set(app, new java.util.HashMap());
        }
        field(lm, "logChannel").set(lm, LOG);
        field(lm, "lcAudioDSI").set(lm, LOG);
        field(lm, "startupManager").set(lm, sm);
        field(lm, "availableTerminalIDs").set(lm, new int[]{ 0 });
        Object states = Array.newInstance(st.getClass(), 1);
        Array.set(states, 0, st);
        field(lm, "startupTerminalStates").set(lm, states);
        field(lm, "isAudioManagementInitialized").set(lm, Boolean.TRUE);
        unsafe.putObject(lm, unsafe.objectFieldOffset(field(lm, "mutexClientTracking")), new Object());
        field(lm, "clients").set(lm, Array.newInstance(field(lm, "clients").getType().getComponentType(), 0));
        apps = new int[8];
        apps[0] = 48;
        field(lm, "audioFocusApps").set(lm, apps);
        /* The applications the MMI can start with (hmi_startup.json): Radio, Media, CarPlay and its audio. */
        java.util.Map ids = new java.util.HashMap();
        int[] known = { 1, 2, 43, 48 };
        for (int i = 0; i < known.length; i++) {
            Object cs = make("ComponentState");
            put(cs, "lastmode"); put(cs, "enabled");
            field(cs, "appStateManager").set(cs, app);
            if (known[i] != 43) put(cs, "lastmodeAudio");
            ids.put(new Integer(known[i]), cs);
        }
        Field f = field(app, "lastmodeAppIdMap");
        if (f.getType().isInstance(ids)) f.set(app, ids);
        return lm;
    }

    private static void put(Object o, String name) throws Exception {
        unsafe.putBoolean(o, unsafe.objectFieldOffset(field(o, name)), true);
    }

    private static void call(Object o, String name, Class[] types, Object[] args) throws Exception {
        Method m = o.getClass().getDeclaredMethod(name, types);
        m.setAccessible(true);
        try { m.invoke(o, args); }
        catch (InvocationTargetException noFramework) { last = noFramework.getTargetException(); }
    }
    private static Throwable last;

    /** What the MMI stores after the last mode was CarPlay with this audio in its state. */
    private static String stored(int app, int audio) throws Exception {
        Object lm = handler(), storage = make("LastmodeStorage");
        Object st = Array.get(field(lm, "startupTerminalStates").get(lm), 0);
        field(st, "persistentLastmodeApp").set(st, Integer.valueOf(app));
        field(st, "lastmodeAudio").set(st, Integer.valueOf(audio));
        field(lm, "lastmodeStorage").set(lm, storage);
        last = null;
        call(lm, "writePersistentLastMode", new Class[0], new Object[0]);
        check(field(storage, "lastmodeApp").getInt(storage) != 0, "nothing stored: " + last);
        return field(storage, "lastmodeApp").getInt(storage) + "/" + field(storage, "lastmodeAudio").getInt(storage);
    }

    private static void carPlayLast(boolean on) throws Exception {
        Method m = Class.forName("com.luka.carplay.core.CarPlayLastSource")
            .getDeclaredMethod("set", new Class[]{ boolean.class });
        m.setAccessible(true);
        m.invoke(null, new Object[]{ Boolean.valueOf(on) });
    }

    /** The audio application after the call; 48 is CarPlay's. */
    private static int run(boolean requested) throws Exception {
        Object lm = handler();
        try {
            Method m = lm.getClass().getDeclaredMethod("setAudioFocusApp",
                new Class[]{ int.class, int.class, boolean.class });
            m.setAccessible(true);
            m.invoke(lm, new Object[]{ Integer.valueOf(0), Integer.valueOf(2), Boolean.valueOf(requested) });
        } catch (InvocationTargetException afterTheSwitch) {
            /* No framework here to tell the clients: the owner is set before that. */
            check(apps[0] == 2, "failed before the switch: " + afterTheSwitch.getTargetException());
        }
        return apps[0];
    }

    public static void main(String[] args) throws Exception {
        Field f = sun.misc.Unsafe.class.getDeclaredField("theUnsafe");
        f.setAccessible(true);
        unsafe = (sun.misc.Unsafe) f.get(null);
        check(run(false) == 2, "stock: Media gets the audio with the screen");
        SourceSelectionAudio.begin();
        check(run(false) == 48, "CarPlay keeps it while a source is chosen");
        check(run(true) == 2, "a source that asks for it gets it");
        SourceSelectionAudio.end();
        check(run(false) == 2, "stock again afterwards");

        /* The source popup over CarPlay leaves Media as the last audio; so does a phone that left. */
        carPlayLast(false);
        check("43/2".equals(stored(43, 2)), "stock: USB plays first at the next start, then CarPlay opens");
        check("2/2".equals(stored(2, 48)), "stock: the audio follows the application");
        carPlayLast(true);
        check("43/48".equals(stored(43, 2)), "CarPlay was last after the popup");
        check("43/48".equals(stored(2, 2)), "CarPlay was last although the MMI fell back to USB");
        check("43/48".equals(stored(1, 1)), "CarPlay was last although the MMI fell back to the radio");
        carPlayLast(false);
        check("2/2".equals(stored(2, 2)), "USB last starts USB");
        check("1/1".equals(stored(1, 1)), "radio last starts the radio");
        System.out.println("SourceSelectionAudioTest PASS");
    }
}
