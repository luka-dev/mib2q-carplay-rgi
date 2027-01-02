package com.luka.carplay.core;

import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.log.LogChannel;
import de.audi.atip.startup.DomainHandler;
import java.lang.reflect.*;
import java.net.URL;
import org.dsi.ifc.startup.DSIStartup;

/**
 * Tests the real patched DomainHandler + DomainHandler$Domain + StartupDomainRetry.
 * Uses -Dstartup.max.domain.wait=1500 in the default suite and --prod-timeout under 200 ms.
 */
public final class StartupDomainRetryTest {
    private static final Object LOCK = new Object();
    private static int requests;

    static Object defaultValue(Class t) {
        if (t == boolean.class) return Boolean.FALSE;
        if (t == int.class) return new Integer(0);
        if (t == long.class) return new Long(0);
        return null;
    }

    static Object proxy(Class c, InvocationHandler h) {
        return Proxy.newProxyInstance(c.getClassLoader(), new Class[] { c }, h);
    }

    static DomainHandler newHandler() {
        final LogChannel log = new LogChannel() {
            public void log(int a, String b, Object c, Object d, Object e, Object f, long g, long h, long i, int j, Throwable k) { }
            public void log(int a, int b, Object c, Object d, Object e, Object f, long g, long h, long i, int j, Throwable k) { }
        };
        final InvocationHandler none = new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) { return defaultValue(m.getReturnType()); }
        };
        IFrameworkAccess fw = (IFrameworkAccess) proxy(IFrameworkAccess.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                if (m.getName().equals("getLogChannel")) return log;
                if (m.getName().equals("getMonotonicTime")) return new Long(System.nanoTime() / 1000000L);
                if (m.getReturnType().isInterface()) return proxy(m.getReturnType(), none);
                return defaultValue(m.getReturnType());
            }
        });
        return new DomainHandler(fw);
    }

    static int getRequests() {
        synchronized (LOCK) { return requests; }
    }

    static int incRequests() {
        synchronized (LOCK) { return ++requests; }
    }

    static void resetRequests() {
        synchronized (LOCK) { requests = 0; }
    }

    static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
        System.out.println("ok " + what);
    }

    static void checkClassOrigin(String expectedMarker) throws Exception {
        Class outer = DomainHandler.class;
        Class inner = Class.forName("de.audi.atip.startup.DomainHandler$Domain");
        URL u1 = outer.getResource("DomainHandler.class");
        URL u2 = inner.getResource("DomainHandler$Domain.class");
        check(u1 != null && u2 != null, "class resources present");
        if (expectedMarker != null && expectedMarker.length() > 0) {
            check(u1.toString().indexOf(expectedMarker) >= 0, "outer loaded from " + expectedMarker + " (" + u1 + ")");
            check(u2.toString().indexOf(expectedMarker) >= 0, "inner loaded from " + expectedMarker + " (" + u2 + ")");
        }
        // Verify cloned overload exists alongside untouched stock waitForStartFinished(int).
        Method orig = inner.getDeclaredMethod("waitForStartFinished", new Class[] { Integer.TYPE });
        Method overloaded = inner.getDeclaredMethod("waitForStartFinished",
            new Class[] { Integer.TYPE, StartupDomainRetry.class });
        check(orig != null && overloaded != null, "both waitForStartFinished overloads present");
    }

    static long runBasic(final int domain, final int state, final int grantOn,
                         final boolean ownReport, final int[] outResult) throws Exception {
        resetRequests();
        final DomainHandler h = newHandler();
        DSIStartup dsi = (DSIStartup) proxy(DSIStartup.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                if (m.getName().equals("startDomain")) {
                    final int n = incRequests();
                    new Thread() { public void run() {
                        try { Thread.sleep(20); } catch (InterruptedException e) { }
                        boolean ok = n >= grantOn || ownReport;
                        if (domain == 3) h.updateDomainStatusMedia(ok ? (state | 0x4000) : 0x4500, 1);
                        else h.updateDomainStatusNav(ok ? state : 0x100, 1);
                    } }.start();
                }
                return defaultValue(m.getReturnType());
            }
        });
        h.initDSI(dsi);
        long t = System.nanoTime();
        int res = h.doStartDomain(domain, state);
        long ms = (System.nanoTime() - t) / 1000000L;
        if (outResult != null) outResult[0] = res;
        return ms;
    }

    static void testSuite(String expectedOrigin) throws Exception {
        checkClassOrigin(expectedOrigin);
        int[] res = new int[1];
        long[] targets = { 180L, 380L, 620L };

        // 1. Repeat ends the wait; no trailing requests after return.
        StartupDomainRetry.resetForTest(targets);
        long ms = runBasic(3, 0xd00, 2, false, res);
        int afterReturn = getRequests();
        Thread.sleep(300);
        check(ms >= 150 && ms < 800 && afterReturn == 2 && getRequests() == 2 && res[0] == 0x4d00,
            "repeat ends the wait, " + ms + " ms, requests=" + afterReturn);

        // 2. Only the first wait of a boot is helped (without reset).
        ms = runBasic(3, 0xd00, 2, false, res);
        check(ms >= 1400 && getRequests() == 1 && res[0] == 0x4500,
            "only first wait of boot helped, " + ms + " ms, requests=" + getRequests());

        // 3. Inline/synchronous state update inside repeat is observed immediately.
        StartupDomainRetry.resetForTest(targets);
        resetRequests();
        {
            final DomainHandler h = newHandler();
            DSIStartup dsi = (DSIStartup) proxy(DSIStartup.class, new InvocationHandler() {
                public Object invoke(Object p, Method m, Object[] a) {
                    if (m.getName().equals("startDomain")) {
                        int n = incRequests();
                        if (n == 1) h.updateDomainStatusMedia(0x4500, 1);
                        else h.updateDomainStatusMedia(0x4d00, 1);
                    }
                    return defaultValue(m.getReturnType());
                }
            });
            h.initDSI(dsi);
            long t = System.nanoTime();
            int r = h.doStartDomain(3, 0xd00);
            ms = (System.nanoTime() - t) / 1000000L;
            check(ms >= 150 && ms < 500 && getRequests() == 2 && r == 0x4d00,
                "inline repeat success, " + ms + " ms, requests=" + getRequests());
        }

        // 4. Repeated partial notifications do not reset target schedule.
        StartupDomainRetry.resetForTest(targets);
        resetRequests();
        {
            final DomainHandler h = newHandler();
            DSIStartup dsi = (DSIStartup) proxy(DSIStartup.class, new InvocationHandler() {
                public Object invoke(Object p, Method m, Object[] a) {
                    if (m.getName().equals("startDomain")) {
                        final int n = incRequests();
                        if (n == 1) {
                            new Thread() { public void run() {
                                try {
                                    for (int i = 0; i < 4; i++) {
                                        Thread.sleep(30);
                                        h.updateDomainStatusMedia(0x4500, 1);
                                    }
                                } catch (InterruptedException e) { }
                            } }.start();
                        } else {
                            h.updateDomainStatusMedia(0x4d00, 1);
                        }
                    }
                    return defaultValue(m.getReturnType());
                }
            });
            h.initDSI(dsi);
            long t = System.nanoTime();
            int r = h.doStartDomain(3, 0xd00);
            ms = (System.nanoTime() - t) / 1000000L;
            check(ms >= 150 && ms < 500 && getRequests() == 2 && r == 0x4d00,
                "partial notifications keep cumulative target, " + ms + " ms");
        }

        // 5. Failure (alone and with ready bits) stops wait immediately with no repeats.
        int[] failStates = { 0x10, 0x4d10 };
        for (int f = 0; f < failStates.length; f++) {
            final int failBits = failStates[f];
            StartupDomainRetry.resetForTest(targets);
            resetRequests();
            final DomainHandler h = newHandler();
            DSIStartup dsi = (DSIStartup) proxy(DSIStartup.class, new InvocationHandler() {
                public Object invoke(Object p, Method m, Object[] a) {
                    if (m.getName().equals("startDomain")) {
                        incRequests();
                        new Thread() { public void run() {
                            try { Thread.sleep(25); } catch (InterruptedException e) { }
                            h.updateDomainStatusMedia(failBits, 1);
                        } }.start();
                    }
                    return defaultValue(m.getReturnType());
                }
            });
            h.initDSI(dsi);
            long t = System.nanoTime();
            int r = h.doStartDomain(3, 0xd00);
            ms = (System.nanoTime() - t) / 1000000L;
            Thread.sleep(260);
            check(ms < 250 && getRequests() == 1 && r == failBits,
                "failure 0x" + Integer.toHexString(failBits) + " exits without repeat, " + ms + " ms");
        }

        // 6. Ignored repeats exhaust cleanly and stock timeout wins.
        StartupDomainRetry.resetForTest(targets);
        ms = runBasic(3, 0xd00, 99, false, res);
        int atTimeout = getRequests();
        Thread.sleep(250);
        check(ms >= 1400 && ms < 2500 && atTimeout == 4 && getRequests() == 4,
            "ignored repeats: stock timeout, " + ms + " ms, requests=" + atTimeout);

        // 7. Prompt answer: no repeat.
        StartupDomainRetry.resetForTest(targets);
        ms = runBasic(3, 0xd00, 1, true, res);
        Thread.sleep(250);
        check(ms < 200 && getRequests() == 1 && res[0] == 0x4d00,
            "prompt answer: no repeat, " + ms + " ms");

        // 8. Retry throws: stops retrying gracefully, stock wait still succeeds on later update.
        StartupDomainRetry.resetForTest(targets);
        resetRequests();
        {
            final DomainHandler h = newHandler();
            DSIStartup dsi = (DSIStartup) proxy(DSIStartup.class, new InvocationHandler() {
                public Object invoke(Object p, Method m, Object[] a) {
                    if (m.getName().equals("startDomain")) {
                        int n = incRequests();
                        if (n == 1) {
                            new Thread() { public void run() {
                                try {
                                    Thread.sleep(20);
                                    h.updateDomainStatusMedia(0x4500, 1);
                                    Thread.sleep(450);
                                    h.updateDomainStatusMedia(0x4d00, 1);
                                } catch (InterruptedException e) { }
                            } }.start();
                        } else {
                            throw new RuntimeException("simulated retry fault");
                        }
                    }
                    return defaultValue(m.getReturnType());
                }
            });
            h.initDSI(dsi);
            long t = System.nanoTime();
            int r = h.doStartDomain(3, 0xd00);
            ms = (System.nanoTime() - t) / 1000000L;
            check(ms >= 400 && ms < 1200 && getRequests() == 2 && r == 0x4d00,
                "retry throw degrades to stock wait, " + ms + " ms, requests=" + getRequests());
        }

        // 9. Original startDomain throws: propagates exception AND does not claim once-per-boot latch.
        StartupDomainRetry.resetForTest(targets);
        resetRequests();
        {
            final DomainHandler h = newHandler();
            DSIStartup bad = (DSIStartup) proxy(DSIStartup.class, new InvocationHandler() {
                public Object invoke(Object p, Method m, Object[] a) {
                    if (m.getName().equals("startDomain")) {
                        incRequests();
                        throw new RuntimeException("initial fault");
                    }
                    return defaultValue(m.getReturnType());
                }
            });
            h.initDSI(bad);
            boolean threw = false;
            try {
                h.doStartDomain(3, 0xd00);
            } catch (RuntimeException e) {
                threw = "initial fault".equals(e.getMessage());
            }
            check(threw && getRequests() == 1, "original startDomain throw propagated");
            // Next call must still get retry help.
            ms = runBasic(3, 0xd00, 2, false, res);
            check(ms >= 150 && ms < 800 && getRequests() == 2 && res[0] == 0x4d00,
                "latch unclaimed after original throw, " + ms + " ms");
        }

        // 10. Provider replacement stops retries.
        StartupDomainRetry.resetForTest(targets);
        resetRequests();
        {
            final DomainHandler h = newHandler();
            final DSIStartup other = (DSIStartup) proxy(DSIStartup.class, new InvocationHandler() {
                public Object invoke(Object p, Method m, Object[] a) { return defaultValue(m.getReturnType()); }
            });
            DSIStartup dsi = (DSIStartup) proxy(DSIStartup.class, new InvocationHandler() {
                public Object invoke(Object p, Method m, Object[] a) {
                    if (m.getName().equals("startDomain")) {
                        incRequests();
                        new Thread() { public void run() {
                            try { Thread.sleep(50); } catch (InterruptedException e) { }
                            h.initDSI(other);
                        } }.start();
                    }
                    return defaultValue(m.getReturnType());
                }
            });
            h.initDSI(dsi);
            ms = System.nanoTime();
            h.doStartDomain(3, 0xd00);
            ms = (System.nanoTime() - ms) / 1000000L;
            check(ms >= 1400 && getRequests() == 1,
                "provider replacement stops retries, " + ms + " ms, requests=" + getRequests());
        }

        // 11. Domain disabled mid-wait stops retries.
        StartupDomainRetry.resetForTest(targets);
        resetRequests();
        {
            final DomainHandler h = newHandler();
            DSIStartup dsi = (DSIStartup) proxy(DSIStartup.class, new InvocationHandler() {
                public Object invoke(Object p, Method m, Object[] a) {
                    if (m.getName().equals("startDomain")) {
                        incRequests();
                        new Thread() { public void run() {
                            try { Thread.sleep(50); } catch (InterruptedException e) { }
                            h.disableDomain(3);
                        } }.start();
                    }
                    return defaultValue(m.getReturnType());
                }
            });
            h.initDSI(dsi);
            long t = System.nanoTime();
            h.doStartDomain(3, 0xd00);
            ms = (System.nanoTime() - t) / 1000000L;
            check(ms >= 1400 && getRequests() == 1,
                "disabled domain stops retries, " + ms + " ms, requests=" + getRequests());
        }

        // 12. Null provider, async path, other media state, other domain: untouched & do not claim latch.
        StartupDomainRetry.resetForTest(targets);
        {
            final DomainHandler hNull = newHandler();
            long t = System.nanoTime();
            hNull.doStartDomain(3, 0xd00);
            ms = (System.nanoTime() - t) / 1000000L;
            check(ms >= 1400, "null provider takes stock wait, " + ms + " ms");

            resetRequests();
            final DomainHandler hAsync = newHandler();
            DSIStartup asyncDsi = (DSIStartup) proxy(DSIStartup.class, new InvocationHandler() {
                public Object invoke(Object p, Method m, Object[] a) {
                    if (m.getName().equals("startDomain")) incRequests();
                    return defaultValue(m.getReturnType());
                }
            });
            hAsync.initDSI(asyncDsi);
            hAsync.doStartDomainAsync(3, 0xd00);
            Thread.sleep(250);
            check(getRequests() == 1, "async startDomain untouched");

            ms = runBasic(3, 0x3f77f700, 99, false, res);
            check(ms >= 1400 && getRequests() == 1, "other media state untouched");

            ms = runBasic(6, 0x700, 99, false, res);
            check(ms >= 1400 && getRequests() == 1, "other domain untouched");

            // Confirm none of the above claimed the once-per-boot latch.
            ms = runBasic(3, 0xd00, 2, false, res);
            check(ms >= 150 && ms < 800 && getRequests() == 2 && res[0] == 0x4d00,
                "non-matching paths did not claim latch, " + ms + " ms");
        }
    }

    static void testProdTimeoutBeforeFirstTarget() throws Exception {
        // Uses production DEFAULT_TARGETS_MS ({4000, 6000, 9000, 13000}) with short stock wait (200 ms).
        int[] res = new int[1];
        long ms = runBasic(3, 0xd00, 99, false, res);
        Thread.sleep(100);
        check(ms >= 180 && ms < 700 && getRequests() == 1,
            "prod schedule timeout before first target: 0 repeats, " + ms + " ms");
    }

    public static void main(String[] args) throws Exception {
        if (args.length > 0 && "--prod-timeout".equals(args[0])) {
            testProdTimeoutBeforeFirstTarget();
        } else {
            testSuite(args.length > 0 ? args[0] : "");
        }
        System.out.println("PASS");
    }
}
