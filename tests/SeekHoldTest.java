import com.luka.carplay.core.CarPlayAutoPlay;
import com.luka.carplay.input.SeekHold;
import de.audi.app.terminalmode.IContext;
import de.audi.app.terminalmode.dsi.carplay.CarplayDSILifecycleController;
import de.audi.app.terminalmode.dsi.carplay.DSICarplaySafe;
import de.audi.app.terminalmode.smartphone.HardKeyDSIListener;
import de.audi.app.terminalmode.smartphone.IPlayerModificationListener;
import de.audi.app.terminalmode.smartphone.carplay.CarPlayDSIManager;
import de.audi.atip.log.LogChannel;
import de.audi.atip.utils.dispatching.IDispatcher;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Modifier;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.List;
import sun.misc.Unsafe;

/**
 * Drives the stock key listener and the stock CarPlayDSIManager into the shipping
 * controller: the button events reach DSI exactly as stock sends them (a held PREV
 * releases 11, not 12), except near the end of a track, where a held key becomes a pause,
 * position jumps and a play.  A held key ends a pending Auto-Play Music job.
 */
public final class SeekHoldTest {
    private static final int NEXT = 3200031, PREV = 3200039;
    private static final Unsafe U;
    static {
        try {
            Field f = Unsafe.class.getDeclaredField("theUnsafe");
            f.setAccessible(true);
            U = (Unsafe)f.get(null);
        } catch (Exception e) { throw new AssertionError(e); }
    }
    private static final LogChannel LOG = new LogChannel() {
        public void log(int a,String b,Object c,Object d,Object e,Object f,long g,long h,long i,int j,Throwable k) { }
        public void log(int a,int b,Object c,Object d,Object e,Object f,long g,long h,long i,int j,Throwable k) { }
    };

    private static final List<String> sent = new ArrayList<String>();
    private static CarPlayAutoPlay autoPlay;
    private static final class Hold extends SeekHold {
        volatile long clock = 1000000L;
        volatile boolean connected = true;
        protected long now() { return clock; }
        protected boolean send(int ms) {
            if (connected) synchronized (sent) { sent.add("to" + ms / 1000); sent.notifyAll(); }
            return connected;
        }
    }
    private static final Hold seek = new Hold();
    private static volatile boolean pauses = true;
    private static volatile int deafPlays;
    /* A phone that answers from its own thread. */
    private static final SeekHold.Keys PHONE = new SeekHold.Keys() {
        public void press(int button) {
            final boolean play = button == SeekHold.BUTTON_PLAY;
            synchronized (sent) { sent.add(play ? "play" : "pause"); sent.notifyAll(); }
            if (!play && !pauses || play && deafPlays-- > 0) return;
            new Thread(() -> seek.onPlayback(play ? "PLAYING" : "PAUSED", play)).start();
        }
    };
    private static final List<Runnable> delayed = new ArrayList<Runnable>();

    private static void set(Object target, String name, Object value) throws Exception {
        for (Class<?> c = target.getClass(); c != null; c = c.getSuperclass()) {
            try {
                U.putObject(target, U.objectFieldOffset(c.getDeclaredField(name)), value);
                return;
            } catch (NoSuchFieldException e) { /* look in the superclass */ }
        }
        throw new NoSuchFieldException(name);
    }

    /* Answers from the handler where it has one, else a deep stub. */
    private static Object stub(Class<?> type, final InvocationHandler h) {
        return Proxy.newProxyInstance(type.getClassLoader(), new Class<?>[]{type}, (p, m, a) -> {
            Object r = h == null ? null : h.invoke(p, m, a);
            Class<?> t = m.getReturnType();
            if (r != null || t == void.class) return r;
            if (t == LogChannel.class) return LOG;
            if (t == boolean.class) return Boolean.FALSE;
            if (t == int.class) return Integer.valueOf(0);
            if (t == long.class) return Long.valueOf(0L);
            return t.isInterface() ? stub(t, h) : null;
        });
    }

    private static void expect(String name, String want) {
        if (!sent.toString().equals(want))
            throw new AssertionError(name + ": sent " + sent + ", want " + want);
        sent.clear();
    }

    private static void fire() {
        List<Runnable> due = new ArrayList<Runnable>(delayed);
        delayed.clear();
        for (Runnable r : due) r.run();
    }

    private static HardKeyDSIListener keys() throws Exception {
        DSICarplaySafe dsi = (DSICarplaySafe)stub(DSICarplaySafe.class, (p, m, a) -> {
            if ("postButtonEvent".equals(m.getName())) sent.add(a[0] + (a[1].equals(0) ? "down" : "up"));
            return null;
        });
        CarplayDSILifecycleController outer = (CarplayDSILifecycleController)
            U.allocateInstance(CarplayDSILifecycleController.class);
        set(outer, "dsiCarplaySafe", dsi);
        for (Class<?> c = CarplayDSILifecycleController.class; c != null; c = c.getSuperclass())
            for (Field f : c.getDeclaredFields())
                if (f.getType() == LogChannel.class && !Modifier.isStatic(f.getModifiers()))
                    U.putObject(outer, U.objectFieldOffset(f), LOG);
        set(outer, "seekHold", seek);
        set(seek, "keys", PHONE);
        Object listener = U.allocateInstance(CarplayDSILifecycleController.DSICarplayListenerImpl.class);
        autoPlay = new CarPlayAutoPlay();
        set(listener, "autoPlay", autoPlay);
        set(outer, "dsiCarPlayListener", listener);
        Object controller = U.allocateInstance(Class.forName(
            CarplayDSILifecycleController.class.getName() + "$CarplayDSIController"));
        set(controller, "this$0", outer);
        final CarPlayDSIManager manager = (CarPlayDSIManager)U.allocateInstance(CarPlayDSIManager.class);
        set(manager, "carPlayDSIController", controller);
        IContext context = (IContext)stub(IContext.class, (p, m, a) -> {
            if (m.getReturnType() == IPlayerModificationListener.class) return manager;
            return "hasAudioFocus".equals(m.getName()) ? Boolean.TRUE : null;
        });
        IDispatcher dispatcher = (IDispatcher)stub(IDispatcher.class, (p, m, a) -> {
            if (!"execute".equals(m.getName())) return null;
            final Runnable r = (Runnable)a[0];
            if (a.length == 1) { r.run(); return null; }
            delayed.add(r);
            return new IDispatcher.ICancelable() { public void cancel() { delayed.remove(r); } };
        });
        return new HardKeyDSIListener(context, dispatcher);
    }

    private static void hold(HardKeyDSIListener k, int key) {
        k.keyPressed(key, 0, 0);
        fire();
        k.keyReleased(key, 0, 0);
    }

    private static void tap(HardKeyDSIListener k, int key) {
        k.keyPressed(key, 0, 0);
        k.keyReleased(key, 0, 0);
        fire();
    }

    /* Starts a track and reports a position, as the phone does. */
    private static void play(String title, int total, int at) {
        seek.onTrack(title, total * 1000);
        seek.onPosition(at * 1000);
        seek.onPlayback("PLAYING", true);
    }

    private static void ready(int value) {
        seek.onFrame(com.luka.carplay.bus.CarplayBus.EVT_SEEK_READY, 0, new byte[] { (byte)value }, 1);
    }

    private static void jumps(HardKeyDSIListener k) throws Exception {
        sent.clear();
        play("a", 330, 300);
        hold(k, PREV); expect("phone takes no position", "[12down, 11up]");
        ready(1);
        hold(k, PREV); expect("position unknown after a stock seek", "[12down, 11up]");
        seek.onPosition(300000);
        near(k, PREV, "held PREV near the end", "[pause, to290, play]");
        seek.onPosition(300000);
        near(k, NEXT, "held NEXT near the end", "[pause, to310, play]");
        seek.onPosition(300000);
        tap(k, PREV); expect("tapped PREV near the end", "[10down, 10up]");
        seek.onPosition(219000);
        hold(k, PREV); expect("held PREV earlier", "[12down, 11up]");
        seek.onPosition(219000); seek.clock += 2000L;
        near(k, PREV, "counts on from the last report", "[pause, to211, play]");
        seek.onPosition(300000); seek.onPlayback("PAUSED", false);
        hold(k, PREV); expect("held PREV while paused", "[12down, 11up]");
        play("b", 200, 4);
        seek.onPosition(0); seek.onTrack("c", 60000);
        near(k, NEXT, "short track, first position kept", "[pause, to10, play]");
        seek.onPosition(50000); seek.onTrack("d", 60000);
        hold(k, PREV); expect("position of the old track", "[12down, 11up]");
        seek.onPosition(52000);
        near(k, NEXT, "stops short of the end", "[pause, to55, play]");
        seek.onPosition(57000);
        near(k, NEXT, "nowhere to go", "[pause, play]");
        seek.onPosition(50000); seek.connected = false;
        near(k, PREV, "hook gone", "[pause, play]");
        seek.connected = true;
        seek.onPosition(50000); deafPlays = 1;
        near(k, PREV, "play lost once", "[pause, to40, play, play]");
        seek.onPosition(50000); pauses = false;
        near(k, PREV, "phone does not pause", "[pause, play]");
        pauses = true;

        /* Right after connecting, with a phone slow to pause: auto-play stays out until the hold is done. */
        long t = System.currentTimeMillis();
        int gen = autoPlay.arm(t);
        autoPlay.poll(gen, t, true, false);
        seek.onPosition(50000); pauses = false;
        k.keyPressed(PREV, 0, 0); fire();
        await(1);
        autoPlay.onPlayback(true, t); autoPlay.onPlayback(false, t + 100L);
        k.keyReleased(PREV, 0, 0);
        if (!seek.isBusy() || autoPlay.poll(gen, t + 3000L, true, false) != CarPlayAutoPlay.WAIT)
            throw new AssertionError("auto-play pressed Play in the middle of a hold");
        seek.onPlayback("PAUSED", false);
        pauses = true;
        idle(); expect("slow pause", "[pause, to40, play]");
        if (seek.isBusy()) throw new AssertionError("still busy after the hold");
        autoPlay.onSeek(false, t + 4000L);
        if (autoPlay.poll(gen, t + 4900L, true, false) != CarPlayAutoPlay.WAIT
            || autoPlay.poll(gen, t + 5100L, true, false) != CarPlayAutoPlay.PLAY)
            throw new AssertionError("auto-play does not take over after a hold that stays paused");
        autoPlay.cancel("test");

        /* Repeats while held, stops on release. */
        seek.onPosition(50000);
        k.keyPressed(PREV, 0, 0); fire();
        await(3);
        k.keyReleased(PREV, 0, 0);
        idle(); expect("repeats", "[pause, to40, to30, play]");
        /* A new track ends the jumps, and the release stays here. */
        seek.onPosition(50000);
        k.keyPressed(PREV, 0, 0); fire();
        await(2);
        seek.onTrack("e", 60000);
        idle(); expect("stops on a new track", "[pause, to40, play]");
        k.keyReleased(PREV, 0, 0); expect("release after that", "[]");
        /* The end of the session ends it without a play. */
        play("f", 60, 50);
        k.keyPressed(PREV, 0, 0); fire();
        await(2);
        seek.reset();
        Thread.sleep(1500L);
        expect("session over", "[pause, to40]");
        k.keyReleased(PREV, 0, 0); sent.clear();
        ready(0);
    }

    private static void near(HardKeyDSIListener k, int key, String name, String want) throws Exception {
        hold(k, key);
        idle();
        expect(name, want);
    }

    private static void await(int events) throws Exception {
        long end = System.currentTimeMillis() + 10000L;
        synchronized (sent) {
            while (sent.size() < events && System.currentTimeMillis() < end) sent.wait(100L);
        }
    }

    private static void idle() throws Exception {
        Field f = SeekHold.class.getDeclaredField("job");
        f.setAccessible(true);
        for (int i = 0; i < 500; i++) {
            synchronized (seek) { if (f.get(seek) == null) return; }
            Thread.sleep(20L);
        }
        throw new AssertionError("the hold never ended");
    }

    public static void main(String[] args) throws Exception {
        HardKeyDSIListener k = keys();
        hold(k, NEXT); expect("held NEXT", "[11down, 11up]");
        tap(k, NEXT);  expect("tapped NEXT", "[9down, 9up]");
        tap(k, PREV);  expect("tapped PREV", "[10down, 10up]");
        hold(k, PREV); expect("held PREV", "[12down, 11up]");
        hold(k, NEXT); expect("held NEXT after PREV", "[11down, 11up]");
        hold(k, PREV); tap(k, PREV);
        expect("held then tapped PREV", "[12down, 11up, 10down, 10up]");

        long now = System.currentTimeMillis();
        int gen = autoPlay.arm(now);
        tap(k, PREV);
        if (autoPlay.poll(gen, now, true, false) != CarPlayAutoPlay.WAIT)
            throw new AssertionError("a tapped key ended auto-play");
        hold(k, PREV);
        Field end = CarPlayAutoPlay.class.getDeclaredField("seekEndMs");
        end.setAccessible(true);
        if (end.getLong(autoPlay) < now)
            throw new AssertionError("auto-play was not told about the hold");
        if (autoPlay.poll(gen, now + 5000L, true, false) != CarPlayAutoPlay.PLAY)
            throw new AssertionError("no Play for music still silent after a hold");
        jumps(k);
        System.out.println("SeekHoldTest passed");
    }
}
