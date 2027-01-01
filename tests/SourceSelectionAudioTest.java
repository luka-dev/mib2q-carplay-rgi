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

    /** The audio application after the call; 48 is CarPlay's. */
    private static int run(boolean requested) throws Exception {
        final Object lm = make("LastmodeHandler"), st = make("StartupState"), sm = make("StartupManager");
        Object app = make("AppStateManager");
        Field[] all = sm.getClass().getDeclaredFields();
        for (int i = 0; i < all.length; i++) if (all[i].getType() == LogChannel.class) {
            all[i].setAccessible(true); if (!Modifier.isStatic(all[i].getModifiers())) all[i].set(sm, LOG);
        }
        field(sm, "appStateManager").set(sm, app);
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
        int[] apps = new int[8];
        apps[0] = 48;
        field(lm, "audioFocusApps").set(lm, apps);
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
        System.out.println("SourceSelectionAudioTest PASS");
    }
}
