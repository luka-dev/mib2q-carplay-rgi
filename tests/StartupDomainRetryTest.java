package com.luka.carplay.core;

import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.log.LogChannel;
import de.audi.atip.startup.DomainHandler;
import java.lang.reflect.*;
import org.dsi.ifc.startup.DSIStartup;

/** Runs the real (patched) stock DomainHandler against a media launcher that behaves as in the
 *  car log: the first 0xd00 request settles on 0x4500, a later identical one gives 0x4d00. */
public final class StartupDomainRetryTest {
    static int requests;

    static Object value(Class t) {
        if (t == boolean.class) return Boolean.FALSE;
        if (t == int.class) return new Integer(0);
        if (t == long.class) return new Long(0);
        return null;
    }
    static Object proxy(Class c, InvocationHandler h) {
        return Proxy.newProxyInstance(c.getClassLoader(), new Class[]{c}, h);
    }

    static long run(final int domain, final int state, final int grantOn, final boolean ownReport)
            throws Exception {
        requests = 0;
        final LogChannel log = new LogChannel() {
            public void log(int a, String b, Object c, Object d, Object e, Object f, long g, long h, long i, int j, Throwable k) { }
            public void log(int a, int b, Object c, Object d, Object e, Object f, long g, long h, long i, int j, Throwable k) { }
        };
        final InvocationHandler none = new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) { return value(m.getReturnType()); }
        };
        IFrameworkAccess fw = (IFrameworkAccess) proxy(IFrameworkAccess.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                if (m.getName().equals("getLogChannel")) return log;
                if (m.getName().equals("getMonotonicTime")) return new Long(System.nanoTime() / 1000000L);
                if (m.getReturnType().isInterface()) return proxy(m.getReturnType(), none);
                return value(m.getReturnType());
            }
        });
        final DomainHandler h = new DomainHandler(fw);
        DSIStartup dsi = (DSIStartup) proxy(DSIStartup.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                if (m.getName().equals("startDomain")) {
                    final int n = ++requests;
                    new Thread() { public void run() {
                        try { Thread.sleep(20); } catch (InterruptedException e) { }
                        boolean ok = n >= grantOn || ownReport;
                        if (domain == 3) h.updateDomainStatusMedia(ok ? state | 0x4000 : 0x4500, 1);
                        else h.updateDomainStatusNav(ok ? state : 0x100, 1);
                    } }.start();
                }
                return value(m.getReturnType());
            }
        });
        h.initDSI(dsi);
        long t = System.nanoTime();
        h.doStartDomain(domain, state);
        long ms = (System.nanoTime() - t) / 1000000L;
        Thread.sleep(400);
        return ms;
    }
    static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
        System.out.println("ok " + what);
    }

    /* startup.max.domain.wait is set to 1500 by the runner so the timeout cases stay short. */
    public static void main(String[] a) throws Exception {
        long[] d = { 200L, 200L, 200L };
        StartupDomainRetry.resetForTest(d);
        long ms = run(3, 0xd00, 2, false);
        check(ms >= 180 && ms < 700 && requests == 2, "repeat ends the wait, " + ms + " ms, requests=" + requests);
        ms = run(3, 0xd00, 2, false);
        check(ms >= 1400 && requests == 1, "only the first wait of a boot is helped, " + ms + " ms");
        StartupDomainRetry.resetForTest(d);
        ms = run(3, 0xd00, 99, false);
        check(ms >= 1400 && ms < 2500 && requests == 4, "ignored repeats: stock timeout, " + ms + " ms, requests=" + requests);
        StartupDomainRetry.resetForTest(d);
        ms = run(3, 0xd00, 1, true);
        check(ms < 180 && requests == 1, "prompt answer: no repeat, " + ms + " ms");
        StartupDomainRetry.resetForTest(d);
        ms = run(3, 0x3f77f700, 99, false);
        check(ms >= 1400 && requests == 1, "other media requests untouched");
        ms = run(6, 0x700, 99, false);
        check(ms >= 1400 && requests == 1, "other domains untouched");
        System.out.println("PASS");
    }
}
