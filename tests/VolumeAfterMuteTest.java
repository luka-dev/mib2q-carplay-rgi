package com.luka.carplay.tone;

import de.audi.audio.store.ConnectionStore;
import de.audi.audio.volume.OnOffVolumeRange;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import org.dsi.ifc.audio.DSISound;

/** The volume after a mute: the state machine, then the hooks in the patched stock OnOffVolumeRange. */
public final class VolumeAfterMuteTest {
    private static final int CARPLAY = 162, USB = 20, NAVI = 155;

    private static void eq(int expected, int actual, String what) {
        if (expected != actual) throw new AssertionError(what + ": expected " + expected + ", got " + actual);
    }

    private static VolumeAfterMute playing(int volume) {
        VolumeAfterMute v = new VolumeAfterMute();
        v.volume(CARPLAY, volume);
        return v;
    }

    private static int look(VolumeAfterMute v, int run, long ms) {
        return v.step(run, ms, CARPLAY, CARPLAY, false);
    }

    private static void state() {
        /* The complaint: 25 before, 12 after. */
        VolumeAfterMute v = playing(25);
        v.mute(CARPLAY);
        v.mute(CARPLAY);                            // the status that follows the key
        v.volume(CARPLAY, 0);
        int run = v.unmute();
        eq(0, look(v, run, 0), "nothing reported yet");
        v.volume(CARPLAY, 12);
        eq(25, look(v, run, 100), "restores");
        eq(0, look(v, run, 200), "gives it time");
        v.volume(CARPLAY, 14);
        eq(25, look(v, run, 700), "asks again");
        v.volume(CARPLAY, 25);
        eq(0, look(v, run, 1300), "satisfied");
        eq(-1, look(v, run, 5000), "ends");
        eq(0, v.unmute(), "second stop report");

        /* Never more than MAX_ASKS. */
        v = playing(25);
        v.mute(CARPLAY);
        v.volume(CARPLAY, 12);
        run = v.unmute();
        int asks = 0;
        for (long t = 0; t < 5000; t += 100) if (look(v, run, t) > 0) asks++;
        eq(3, asks, "asks");

        /* The same volume, or a higher one, is left alone. */
        v = playing(10);
        v.mute(CARPLAY);
        v.volume(CARPLAY, 13);
        eq(0, look(v, v.unmute(), 100), "higher");

        /* Turned down to 0. */
        v = playing(25);
        v.forget("turned");
        v.volume(CARPLAY, 0);
        v.mute(CARPLAY);
        eq(0, v.unmute(), "turned to 0");

        /* Turned while muted, and turned just after. */
        v = playing(25);
        v.mute(CARPLAY);
        v.forget("turned");
        eq(0, v.unmute(), "turned while muted");
        v = playing(25);
        v.mute(CARPLAY);
        run = v.unmute();
        v.forget("turned");
        v.volume(CARPLAY, 12);
        eq(-1, look(v, run, 100), "turned after");

        /* Muted since the start: nothing known. */
        v = new VolumeAfterMute();
        v.mute(CARPLAY);
        eq(0, v.unmute(), "muted at start");

        /* An announcement on top, another source, a locked volume. */
        v = playing(25);
        v.mute(CARPLAY);
        v.volume(CARPLAY, 12);
        run = v.unmute();
        eq(0, v.step(run, 100, NAVI, CARPLAY, false), "announcement");
        eq(0, v.step(run, 200, USB, USB, false), "other source");
        eq(0, v.step(run, 300, CARPLAY, CARPLAY, true), "locked");
        eq(25, look(v, run, 400), "after them");

        /* Muted again before the volume was back. */
        v.mute(CARPLAY);
        eq(-1, look(v, run, 500), "old run ends");
        eq(25, look(v, v.unmute(), 0), "old volume still counts");
    }

    private static Object allocate(Class type) throws Exception {
        Field f = sun.misc.Unsafe.class.getDeclaredField("theUnsafe");
        f.setAccessible(true);
        return ((sun.misc.Unsafe) f.get(null)).allocateInstance(type);
    }

    /** Only the hooks matter: the stock body may fail on the parts this test leaves out. */
    private static void call(OnOffVolumeRange range, String name, int[] args) throws Exception {
        Class[] types = new Class[args.length];
        Object[] values = new Object[args.length];
        for (int i = 0; i < args.length; i++) { types[i] = Integer.TYPE; values[i] = new Integer(args[i]); }
        Method m = OnOffVolumeRange.class.getDeclaredMethod(name, types);
        m.setAccessible(true);
        try { m.invoke(range, values); }
        catch (InvocationTargetException e) {
            if (!(e.getCause() instanceof NullPointerException)) throw e;
        }
    }

    private static void hooks() throws Exception {
        final List calls = Collections.synchronizedList(new ArrayList());
        DSISound sound = (DSISound) Proxy.newProxyInstance(DSISound.class.getClassLoader(),
            new Class[] { DSISound.class }, new InvocationHandler() {
                public Object invoke(Object p, Method m, Object[] a) {
                    calls.add(m.getName() + java.util.Arrays.asList(a));
                    return null;
                }
            });
        OnOffVolumeRange range = (OnOffVolumeRange) allocate(OnOffVolumeRange.class);
        Field f = OnOffVolumeRange.class.getDeclaredField("dsiSound");
        f.setAccessible(true);
        f.set(range, sound);
        ConnectionStore.INSTANCE.setActiveConnection(CARPLAY, 1);
        ConnectionStore.INSTANCE.setActiveEntertainmentConnection(CARPLAY, 1);

        call(range, "setVolume", new int[] { CARPLAY, 1, 25 });
        call(range, "mute", new int[0]);
        call(range, "updateConnStatus", new int[] { 8, 2, 0 });
        call(range, "updateConnStatus", new int[] { 8, 5, 0 });
        call(range, "setVolume", new int[] { CARPLAY, 1, 12 });
        for (int i = 0; i < 40 && calls.isEmpty(); i++) Thread.sleep(50L);
        call(range, "setVolume", new int[] { CARPLAY, 1, 25 });
        if (!calls.toString().equals("[setVolume[2, 1, 25]]")) throw new AssertionError("calls " + calls);

        /* The driver turns the volume while muted: no restore. */
        calls.clear();
        call(range, "mute", new int[0]);
        call(range, "decreaseVolume", new int[] { 2, 1 });
        call(range, "updateConnStatus", new int[] { 8, 5, 0 });
        call(range, "setVolume", new int[] { CARPLAY, 1, 12 });
        Thread.sleep(500L);
        if (!calls.isEmpty()) throw new AssertionError("calls after a turn " + calls);
    }

    public static void main(String[] args) throws Exception {
        state();
        hooks();
        System.out.println("VolumeAfterMuteTest: PASS");
    }
}
