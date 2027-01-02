package com.luka.carplay.input;

import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.core.CarPlayAutoPlay;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.HMIService;
import de.audi.atip.hmi.event.EventDispatcherAdmin;
import de.audi.atip.hmi.event.KeyEvent;
import de.audi.atip.hmi.event.RunnableEvent;
import de.audi.atip.hmi.model.ButtonListener;
import de.audi.atip.log.LogChannel;
import de.audi.atip.startup.StartupManager;
import de.esolutions.fw.util.commons.job.IJobFilter;
import de.esolutions.fw.util.commons.job.Job;
import de.esolutions.fw.util.commons.job.JobQueue;
import de.esolutions.fw.util.commons.timeout.ITimeSource;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.List;

/* MEDIA / RADIO taps while the MMI is still starting, with the stock job queue and the stock
 * StartupManager$StartupFilter: a tap on a key mapped to CarPlay must not change the last mode,
 * because that gives the audio focus to the key's application. */
public final class StartupKeyFilterTest {
    private static final int P = KeyEvent.KEY_PRESSED, R = KeyEvent.KEY_RELEASED, MED = 2, TUN = 1, NAV = 5;
    private static final long HELD = ConsoleKeyCarPlay.HOLD_MS + 60L;

    private static String lastmodes = "", stockLog = "", urls = "";
    private static ConsoleKeyCarPlay.Wrapper media, radio;
    private static JobQueue queue;
    private static IJobFilter stock;

    /** CarPlayApp.WirelessState of a wireless session. */
    private static Object wirelessState(Boolean established) throws Exception {
        java.lang.reflect.Constructor c = Class.forName("com.luka.carplay.core.CarPlayApp$WirelessState")
            .getDeclaredConstructor(new Class[]{ boolean.class, boolean.class, String.class });
        c.setAccessible(true);
        return c.newInstance(new Object[]{ Boolean.TRUE, established, null });
    }

    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what + " [lastmodes=" + lastmodes + " stock=" + stockLog + " urls=" + urls + "]");
    }

    private static void set(Class c, Object target, String field, Object value) throws Exception {
        Field f = c.getDeclaredField(field);
        f.setAccessible(true);
        f.set(target, value);
    }

    private static Object proxy(Class type, InvocationHandler h) {
        return Proxy.newProxyInstance(type.getClassLoader(), new Class[]{ type }, h);
    }

    private static Object allocate(Class c) throws Exception {
        Field f = Class.forName("sun.misc.Unsafe").getDeclaredField("theUnsafe");
        f.setAccessible(true);
        return ((sun.misc.Unsafe) f.get(null)).allocateInstance(c);
    }

    private static void reset() { lastmodes = ""; stockLog = ""; urls = ""; }

    private static void key(int id, int code) { queue.enqueue(new Job(new KeyEvent(null, id, code, 0))); }

    private static void press(int code, long heldMs) throws Exception {
        key(P, code);
        if (heldMs > 0L) Thread.sleep(heldMs);
        key(R, code);
    }

    /** The HMI thread: runs what came through the filters. */
    private static void dispatch() throws Exception {
        Method m = JobQueue.class.getDeclaredMethod("getJobs", new Class[0]);
        m.setAccessible(true);
        List jobs = (List) m.invoke(queue, new Object[0]);
        while (!jobs.isEmpty()) {
            Object payload = ((Job) jobs.remove(0)).getPayload();
            if (payload instanceof RunnableEvent) { ((RunnableEvent) payload).getRunnable().run(); continue; }
            KeyEvent e = (KeyEvent) payload;
            ButtonListener w = e.getKeyCode() == MED ? media : e.getKeyCode() == TUN ? radio : null;
            if (w == null) { stockLog += "n"; continue; }
            if (e.getID() == P) { w.keyPressed(0, e.getKeyCode(), 0); w.keyTyped(0, e.getKeyCode(), 0); }
            else w.keyReleased(0, e.getKeyCode(), 0);
        }
    }

    private static void session(boolean active, long edgeAgeMs) throws Exception {
        set(CarPlayApp.class, null, "active", Boolean.valueOf(active));
        set(CarPlayApp.class, null, "wirelessState", wirelessState(Boolean.valueOf(active)));
        set(CarPlayApp.class, null, "sessionEdgeMs", Long.valueOf(System.currentTimeMillis() - edgeAgeMs));
    }

    private static void actions(int mediaAction, int radioAction) throws Exception {
        set(CarPlaySettingsUi.class, null, "currentKeyActions", new int[]{ 0, 0, 2, mediaAction, 5, radioAction });
    }

    public static void main(String[] args) throws Exception {
        final StartupManager manager = (StartupManager) allocate(StartupManager.class);
        LogChannel quiet = (LogChannel) allocate(de.audi.atip.log.NullLogChannel.class);
        set(StartupManager.class, manager, "logChStartupEvent", quiet);
        set(StartupManager.class, manager, "processHKs", Boolean.TRUE);
        set(StartupManager.class, manager, "smRunning", Boolean.TRUE);
        Field lm = StartupManager.class.getDeclaredField("lastmodeHandler");
        set(StartupManager.class, manager, "lastmodeHandler", proxy(lm.getType(), new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                if ("isValidLastmode".equals(m.getName())) return Boolean.TRUE;
                if ("checkLastmodeChange".equals(m.getName())) {
                    lastmodes += ((KeyEvent) a[0]).getKeyCode();
                    return Boolean.TRUE;
                }
                return null;
            }
        }));
        Constructor make = Class.forName("de.audi.atip.startup.StartupManager$StartupFilter")
            .getDeclaredConstructor(new Class[]{ StartupManager.class });
        make.setAccessible(true);
        stock = (IJobFilter) make.newInstance(new Object[]{ manager });
        queue = new JobQueue(new ITimeSource() {
            public long getCurrentTime() { return System.currentTimeMillis(); }
        });
        queue.addFilter(stock);

        final Object admin = proxy(EventDispatcherAdmin.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                if ("addEventFilter".equals(m.getName())) queue.addFilter((IJobFilter) a[0]);
                if ("removeEventFilter".equals(m.getName())) queue.removeFilter((IJobFilter) a[0]);
                return null;
            }
        });
        final Object hmi = proxy(HMIService.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                return "getEventDispatcherAdmin".equals(m.getName()) ? admin : null;
            }
        });
        IFrameworkAccess fw = (IFrameworkAccess) proxy(IFrameworkAccess.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                return "getHMIService".equals(m.getName()) ? hmi : null;
            }
        });
        ButtonListener car = new ButtonListener() {
            public void keyPressed(int id, int code, int terminal) { stockLog += "P"; }
            public void keyReleased(int id, int code, int terminal) { stockLog += "R"; }
            public void keyTyped(int id, int code, int terminal) { stockLog += "T"; }
            public void keyLongTyped(int id, int code, int terminal) { stockLog += "L"; }
        };
        media = new ConsoleKeyCarPlay.Wrapper(car, ConsoleKeyCarPlay.KEY_MEDIA, null);
        radio = new ConsoleKeyCarPlay.Wrapper(car, ConsoleKeyCarPlay.KEY_RADIO, null);
        ConsoleKeyCarPlay.setUrlRequester(new ConsoleKeyCarPlay.UrlRequester() {
            public void open(String url) { urls += url; }
        });
        set(CarPlaySettingsUi.class, null, "currentKeyHold", Integer.valueOf(1));
        actions(ConsoleKeyCarPlay.ACTION_MEDIA, ConsoleKeyCarPlay.ACTION_NOWPLAYING);
        session(true, 60000L);

        /* What the car did: the player opens, but the last mode moved to MEDIA first. */
        press(MED, 0L); dispatch();
        check("2".equals(lastmodes) && "media:".equals(urls), "stock filter alone changes the last mode");

        ConsoleKeyCarPlay.install(fw);
        ConsoleKeyCarPlay.install(fw);
        check(stock.getNext() != null && queueHas(1), "installed once, in front of the stock filter");
        Field wrappers = ConsoleKeyCarPlay.class.getDeclaredField("installed");
        wrappers.setAccessible(true);
        ConsoleKeyCarPlay.Wrapper[] w = (ConsoleKeyCarPlay.Wrapper[]) wrappers.get(null);
        w[ConsoleKeyCarPlay.KEY_MEDIA] = media;
        w[ConsoleKeyCarPlay.KEY_RADIO] = radio;

        CarPlayAutoPlay auto = new CarPlayAutoPlay();
        int gen = auto.arm(1000L);
        reset(); press(MED, 0L);
        check("".equals(urls), "nothing runs on the posting thread");
        dispatch();
        check("".equals(lastmodes) && "media:".equals(urls) && "".equals(stockLog), "MEDIA tap");
        reset(); press(TUN, 0L); dispatch();
        check("".equals(lastmodes) && "nowplaying:".equals(urls) && "".equals(stockLog), "RADIO tap");
        check(auto.poll(gen, 1000L, true, false) == CarPlayAutoPlay.WAIT, "taps keep auto-play");

        reset(); press(NAV, 0L); dispatch();
        check("5".equals(lastmodes) && "nn".equals(stockLog), "other keys are stock");

        /* Held for the car: stock last mode change and stock listener, no CarPlay screen. */
        reset(); press(MED, HELD); dispatch();
        check("2".equals(lastmodes) && "PTR".equals(stockLog) && "".equals(urls), "held MEDIA");
        check(auto.poll(gen, 1000L, true, false) == CarPlayAutoPlay.DONE, "held MEDIA ends auto-play");
        reset(); press(MED, 0L); dispatch();
        check("2".equals(lastmodes) && "PTR".equals(stockLog) && "".equals(urls), "tap while the car's Media opens");
        Thread.sleep(1600L);
        reset(); press(MED, 0L); dispatch();
        check("".equals(lastmodes) && "media:".equals(urls), "tap after a hold");

        /* CarPlay itself starting: the same, timed by when the key went down and up. */
        session(true, 1000L);
        reset(); press(MED, 0L); Thread.sleep(HELD); dispatch();
        check("media:".equals(urls) && "".equals(lastmodes) && "".equals(stockLog), "tap handed out late is no hold");
        reset(); press(MED, HELD); dispatch();
        check("2".equals(lastmodes) && "PTR".equals(stockLog) && "".equals(urls), "held MEDIA while CarPlay starts");
        Thread.sleep(1600L);
        session(true, 60000L);

        reset(); key(R, MED); dispatch();
        check("".equals(lastmodes) && "media:".equals(urls), "release of a press from before the filter");

        actions(ConsoleKeyCarPlay.ACTION_OFF, ConsoleKeyCarPlay.ACTION_NOWPLAYING);
        reset(); press(MED, 0L); dispatch();
        check("2".equals(lastmodes) && "PTR".equals(stockLog) && "".equals(urls), "MEDIA set to Off");
        actions(ConsoleKeyCarPlay.ACTION_MEDIA, ConsoleKeyCarPlay.ACTION_NOWPLAYING);
        session(false, 60000L);
        reset(); press(MED, 0L); dispatch();
        check("2".equals(lastmodes) && "PTR".equals(stockLog) && "".equals(urls), "no CarPlay session");
        session(true, 60000L);

        /* Startup completes between press and release, then the stock filter is gone. */
        reset(); key(P, MED); queue.removeFilter(stock); key(R, MED); dispatch();
        check("media:".equals(urls) && "".equals(stockLog), "startup completes during the tap");
        reset(); press(MED, 0L); dispatch();
        check("media:".equals(urls) && "PR".equals(stockLog), "after startup the wrapper decides as before");
        reset(); press(MED, 0L); Thread.sleep(HELD); dispatch();
        check("media:".equals(urls) && "PR".equals(stockLog), "after startup a tap handed out late is no hold");
        reset(); press(MED, 0L); key(P, NAV);
        dispatch();
        check(stockLog.endsWith("n"), "other events pass");

        queue.addFilter(stock);
        ConsoleKeyCarPlay.uninstall(fw);
        reset(); press(NAV, 0L); press(MED, 0L);
        check("52".equals(lastmodes), "uninstalled: all stock");
        System.out.println("StartupKeyFilterTest PASS");
    }

    private static boolean queueHas(int expected) throws Exception {
        Field f = JobQueue.class.getDeclaredField("filterchain");
        f.setAccessible(true);
        int n = 0;
        for (IJobFilter i = (IJobFilter) f.get(queue); i != null; i = i.getNext()) {
            if (i instanceof StartupKeyFilter) n++;
        }
        return n == expected && f.get(queue) instanceof StartupKeyFilter;
    }
}
