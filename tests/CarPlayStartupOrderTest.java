package de.audi.atip.startup;

import de.audi.atip.log.LogChannel;
import de.esolutions.fw.util.commons.job.Job;
import java.lang.reflect.*;
import java.util.*;
import org.osgi.framework.Bundle;

/** Runs the real (patched) StartupManager.initQueuesForLastmode and the real queue, and reads the
 *  order in which it hands out the components. */
public final class CarPlayStartupOrderTest {
    static sun.misc.Unsafe unsafe;
    static final LogChannel LOG = new LogChannel() {
        public void log(int a, String b, Object c, Object d, Object e, Object f, long g, long h, long i, int j, Throwable k) { }
        public void log(int a, int b, Object c, Object d, Object e, Object f, long g, long h, long i, int j, Throwable k) { }
    };

    static Object make(Class c) throws Exception { return unsafe.allocateInstance(c); }
    static void set(Object o, String name, Object v) throws Exception {
        Field f = o.getClass().getDeclaredField(name);
        long at = unsafe.objectFieldOffset(f);
        if (f.getType() == int.class) unsafe.putInt(o, at, ((Integer) v).intValue());
        else if (f.getType() == boolean.class) unsafe.putBoolean(o, at, ((Boolean) v).booleanValue());
        else unsafe.putObject(o, at, v);
    }
    static Object proxy(Class c, final String name) {
        return Proxy.newProxyInstance(c.getClassLoader(), new Class[]{c}, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                Class t = m.getReturnType();
                if (m.getName().equals("getSymbolicName") || m.getName().equals("toString")) return name;
                if (m.getName().equals("getHeaders")) {
                    Hashtable h = new Hashtable(); h.put("Bundle-Name", name); return h;
                }
                if (t == boolean.class) return Boolean.FALSE;
                if (t == int.class) return new Integer(0);
                if (t == long.class) return new Long(0);
                return t.isInterface() && t.getName().startsWith("de.") ? proxy(t, name) : null;
            }
        });
    }
    static ComponentState component(AppStateManager app, String name, int id, ComponentState[] subs) throws Exception {
        ComponentState c = (ComponentState) make(ComponentState.class);
        set(c, "appStateManager", app); set(c, "componentName", name); set(c, "id", new Integer(id));
        set(c, "enabled", Boolean.TRUE); set(c, "guideModuleState", new NullModuleState());
        set(c, "bundles", subs == null ? new Bundle[]{(Bundle) proxy(Bundle.class, name)} : null);
        set(c, "subComponentStates", subs);
        return c;
    }

    static String order(int lastmode, boolean carplayPresent) throws Exception {
        StartupManager m = (StartupManager) make(StartupManager.class);
        AppStateManager app = (AppStateManager) make(AppStateManager.class);
        LastmodeHandler lm = (LastmodeHandler) make(LastmodeHandler.class);
        StartupState st = (StartupState) make(StartupState.class);
        String[] logs = {"logChStartup", "logChStartupEvent", "logExtStartup"};
        for (int i = 0; i < logs.length; i++) set(m, logs[i], LOG);
        String[] lists = {"beforeAudioQueue", "beforeAppQueue", "shutdownQueue", "delayedQueue", "backgroundQueue"};
        for (int i = 0; i < lists.length; i++) set(m, lists[i], new ArrayList());
        set(m, "appStateManager", app); set(m, "lastmodeHandler", lm);
        BundleHandler bh = (BundleHandler) make(BundleHandler.class);
        Field[] bf = BundleHandler.class.getDeclaredFields();
        for (int i = 0; i < bf.length; i++) if (bf[i].getType() == LogChannel.class) set(bh, bf[i].getName(), LOG);
        set(m, "bundleHandler", bh);
        StartupQueue q = new StartupQueue((de.audi.atip.base.IFrameworkAccess) proxy(de.audi.atip.base.IFrameworkAccess.class, "fw"), LOG) ;
        set(m, "startupQueue", q);
        set(lm, "logChannel", LOG); set(lm, "startupManager", m);
        set(lm, "availableTerminalIDs", new int[]{0}); set(lm, "startupTerminalStates", new StartupState[]{st});
        set(st, "logStartup", LOG); set(st, "lastmodeApp", new Integer(lastmode));
        set(st, "lastmodeAudioQueue", new ArrayList()); set(st, "lastmodeAppQueue", new ArrayList());
        set(app, "lc", LOG); set(app, "startupManager", m);
        ComponentState media = component(app, "Media", 2, null), nav = component(app, "Nav", 5, null);
        ComponentState tm = component(app, "TerminalMode", 43, null);
        HashMap ids = new HashMap(); ids.put(new Integer(2), media); ids.put(new Integer(5), nav);
        if (carplayPresent) ids.put(new Integer(43), tm);
        set(app, "lastmodeAppIdMap", ids);
        final Object other = component(app, "Other", -1, new ComponentState[0]);
        set(app, "compStateMap", new HashMap() { public Object get(Object k) { return other; } });
        set(app, "lastmodeOrder", component(app, "Order", -1, new ComponentState[]{media, nav, tm}));
        Method init = StartupManager.class.getDeclaredMethod("initQueuesForLastmode", new Class[0]);
        init.setAccessible(true);
        init.invoke(m, new Object[0]);
        StringBuffer out = new StringBuffer();
        while (q.peek() != null) {
            String s = String.valueOf(((Job) q.getNextJob()).getPayload());
            String[] known = {"Media", "Nav", "TerminalMode", "FullFrameworkStart", "StartupFinished"};
            for (int i = 0; i < known.length; i++) if (s.indexOf(known[i]) >= 0) { out.append(known[i]).append(' '); break; }
        }
        return out.toString().trim();
    }

    static void check(String want, String got, String what) {
        if (!want.equals(got)) throw new AssertionError(what + ": want [" + want + "] got [" + got + "]");
        System.out.println("ok " + what + ": " + got);
    }
    public static void main(String[] a) throws Exception {
        Field f = sun.misc.Unsafe.class.getDeclaredField("theUnsafe"); f.setAccessible(true);
        unsafe = (sun.misc.Unsafe) f.get(null);
        String stock = "FullFrameworkStart Media Nav TerminalMode StartupFinished";
        check("FullFrameworkStart TerminalMode Media Nav TerminalMode StartupFinished", order(2, true), "USB last: CarPlay first");
        check("FullFrameworkStart TerminalMode Media Nav TerminalMode StartupFinished", order(5, true), "Nav last: CarPlay first");
        check(stock, order(43, true), "CarPlay last: stock order");
        check(stock, order(2, false), "no CarPlay component: stock order");
        System.out.println("PASS");
    }
}
