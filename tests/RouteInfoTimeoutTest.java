package com.luka.carplay.rgd;

import com.luka.carplay.framework.Log;

/** Actual presentation worker: Time is temporary even without incoming RGI. */
public final class RouteInfoTimeoutTest {
    private static final String NEXT = "International Airport via Washington Boulevard and Main Street";
    private static void check(boolean ok, String why) { RgiDeliveryRecoveryTest.check(ok, why); }
    private static Object get(Object obj, String field) throws Exception { return RgiDeliveryRecoveryTest.get(obj, field); }
    private static void set(Object obj, String field, Object value) throws Exception { RgiDeliveryRecoveryTest.set(obj, field, value); }
    private static void ok(CurrentPositionDeliveryTest.Fixture f) throws Exception {
        RgiDeliveryRecoveryTest.method(RouteGuidance.class, "requestInfoModeToggle").invoke(f.rg);
    }
    private static long deadline(CurrentPositionDeliveryTest.Fixture f) throws Exception {
        synchronized (get(f.rg, "presentationLock")) { return (Long) get(f.rg, "infoReturnDeadline"); }
    }
    private static void waitFor(CurrentPositionDeliveryTest.Fixture f, boolean time) throws Exception {
        long until = System.nanoTime() + 1800000000L;
        while (System.nanoTime() < until) {
            synchronized (f.rg) {
                if (f.out.text.startsWith("◌ ") == time
                    && ((Integer) get(f.bridge, "infoPhase")) == (time ? 1 : 0)) return;
            }
            Thread.sleep(5);
        }
        throw new AssertionError("worker did not select " + (time ? "Time" : "road text"));
    }
    private static void shortenDeadline(CurrentPositionDeliveryTest.Fixture f) throws Exception {
        Object lock = get(f.rg, "presentationLock");
        synchronized (lock) {
            // Keep a real timed wait, without making each host test sleep 20 s.
            set(f.rg, "infoReturnDeadline", System.currentTimeMillis() + 100);
            set(f.rg, "presentationWake", true);
            lock.notifyAll();
        }
    }
    private static void autoReturn(boolean failReturn) throws Exception {
        CurrentPositionDeliveryTest.Fixture f = new CurrentPositionDeliveryTest.Fixture();
        f.feed("time_remaining_seconds:n:600\n");
        long before = System.currentTimeMillis();
        ok(f);
        CurrentPositionDeliveryTest.Worker worker = new CurrentPositionDeliveryTest.Worker(f);
        worker.start();
        try {
            waitFor(f, true);
            long expiry = deadline(f);
            check(expiry >= before + 20000 && expiry <= System.currentTimeMillis() + 20000,
                "Time hold is not 20 seconds after publication");
            // The latest exit is cached while Time is showing; it must be the
            // text restored later. Neither fresh ETA nor replay extends Time.
            synchronized (f.rg) {
                f.feed("current_road:s:" + NEXT + "\ntime_remaining_seconds:n:599\n");
                check(!f.replay(), "cached Time replay failed");
                check(deadline(f) == expiry, "route delta/replay extended Time");
                if (failReturn) f.out.failures = 1;
            }
            shortenDeadline(f);
            waitFor(f, false);
            synchronized (f.rg) {
                check(f.out.text.startsWith("International"), "timeout restored obsolete route text");
                check(deadline(f) == 0L && ((Integer) get(f.rg, "desiredInfoPhase")) == 0,
                    "timeout left Time selected/armed");
                check(f.deadline() >= System.currentTimeMillis() + 1000,
                    "automatic return did not restart scroll at its first hold");
            }
        } finally { worker.finish(); }
    }
    private static void manualReturnAndView() throws Exception {
        CurrentPositionDeliveryTest.Fixture f = new CurrentPositionDeliveryTest.Fixture();
        f.feed("time_remaining_seconds:n:600\n");
        CurrentPositionDeliveryTest.Worker worker = new CurrentPositionDeliveryTest.Worker(f);
        ok(f); worker.start();
        try {
            waitFor(f, true);
            ok(f); waitFor(f, false);
            check(deadline(f) == 0L, "manual OK return retained timeout");
            long before = System.currentTimeMillis();
            ok(f); waitFor(f, true);
            check(deadline(f) >= before + 20000, "second Time entry reused old timeout");
            RgiDeliveryRecoveryTest.method(RouteGuidance.class, "requestViewAreaRefresh", int.class).invoke(f.rg, 0);
            waitFor(f, false);
            check(deadline(f) == 0L, "View retained timeout");
        } finally { worker.finish(); }
    }
    private static void failedTimeEntry() throws Exception {
        CurrentPositionDeliveryTest.Fixture f = new CurrentPositionDeliveryTest.Fixture();
        f.feed("time_remaining_seconds:n:600\n");
        f.out.failures = 1;
        int attempts = f.out.attempts;
        ok(f);
        CurrentPositionDeliveryTest.Worker worker = new CurrentPositionDeliveryTest.Worker(f);
        worker.start();
        try {
            long until = System.nanoTime() + 1000000000L;
            while (f.out.attempts == attempts && System.nanoTime() < until) Thread.sleep(5);
            synchronized (f.rg) {
                check(f.out.attempts == attempts + 1 && deadline(f) == 0L,
                    "failed Time publication started its hold");
            }
            long beforeRetry = System.currentTimeMillis();
            waitFor(f, true);
            check(deadline(f) >= beforeRetry + 20000, "retry lost part of the Time hold");
        } finally { worker.finish(); }
    }
    private static void clockAndBoundary() throws Exception {
        CurrentPositionDeliveryTest.Fixture f = new CurrentPositionDeliveryTest.Fixture();
        java.lang.reflect.Method wait = RgiDeliveryRecoveryTest.method(RouteGuidance.class, "infoReturnWait", long.class);
        Object lock = get(f.rg, "presentationLock");
        synchronized (lock) {
            set(f.rg, "desiredInfoPhase", 1); set(f.rg, "infoReturnDeadline", 120000L);
            check((Long) wait.invoke(f.rg, 100000L) == 20000L, "full hold boundary");
            check((Long) wait.invoke(f.rg, 119999L) == 1L, "early auto-return");
            check((Long) wait.invoke(f.rg, 120000L) == 0L, "missed deadline");
            check((Long) wait.invoke(f.rg, 50000L) == 20000L, "clock correction stranded Time");
            set(f.rg, "desiredInfoPhase", 0);
            check((Long) wait.invoke(f.rg, 50000L) == -1L, "normal mode kept a timer");
        }
    }
    /* CarPlay settings: Default Route Info (Road Info | Arrival Time) and Route Info
     * Auto-Return (20 s | 60 s | Until OK). Static state, restored by every scenario. */
    private static final Class<?> UI = com.luka.carplay.connectivity.CarPlaySettingsUi.class;
    private static void settings(int view, int hold) throws Exception {
        java.lang.reflect.Field v = UI.getDeclaredField("currentRgiInfoView");
        java.lang.reflect.Field h = UI.getDeclaredField("currentRgiInfoHold");
        v.setAccessible(true); h.setAccessible(true);
        v.setInt(null, view); h.setInt(null, hold);
    }
    private static void defaults() throws Exception {
        settings(com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_VIEW_DEFAULT,
            com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_HOLD_DEFAULT);
    }
    private static int phase(CurrentPositionDeliveryTest.Fixture f) throws Exception {
        synchronized (get(f.rg, "presentationLock")) { return (Integer) get(f.rg, "desiredInfoPhase"); }
    }
    private static void stillShowing(CurrentPositionDeliveryTest.Fixture f, boolean time, String why) throws Exception {
        Thread.sleep(250);
        synchronized (f.rg) {
            check(f.out.text.startsWith("◌ ") == time && ((Integer) get(f.bridge, "infoPhase")) == (time ? 1 : 0)
                && deadline(f) == 0L, why);
        }
    }
    private static void longHold() throws Exception {
        settings(com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_VIEW_ROAD,
            com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_HOLD_LONG);
        CurrentPositionDeliveryTest.Fixture f = new CurrentPositionDeliveryTest.Fixture();
        f.feed("time_remaining_seconds:n:600\n");
        long before = System.currentTimeMillis();
        ok(f);
        CurrentPositionDeliveryTest.Worker worker = new CurrentPositionDeliveryTest.Worker(f);
        worker.start();
        try {
            waitFor(f, true);
            long expiry = deadline(f);
            check(expiry >= before + 60000 && expiry <= System.currentTimeMillis() + 60000,
                "60 s setting did not hold Time for 60 seconds");
            shortenDeadline(f);
            waitFor(f, false);
            check(deadline(f) == 0L && phase(f) == 0, "60 s hold did not return to road text");
        } finally { worker.finish(); defaults(); }
    }
    private static void untilOk() throws Exception {
        settings(com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_VIEW_ROAD,
            com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_HOLD_UNTIL_OK);
        CurrentPositionDeliveryTest.Fixture f = new CurrentPositionDeliveryTest.Fixture();
        f.feed("time_remaining_seconds:n:600\n");
        ok(f);
        CurrentPositionDeliveryTest.Worker worker = new CurrentPositionDeliveryTest.Worker(f);
        worker.start();
        try {
            waitFor(f, true);
            stillShowing(f, true, "Until OK armed a timeout or left Time");
            synchronized (f.rg) {
                f.feed("time_remaining_seconds:n:599\n");
                check(!f.replay(), "cached Time replay failed");
            }
            stillShowing(f, true, "route delta ended an Until OK hold");
            java.lang.reflect.Method wait = RgiDeliveryRecoveryTest.method(RouteGuidance.class, "infoReturnWait", long.class);
            synchronized (get(f.rg, "presentationLock")) {
                // A deadline left from a shorter setting is dropped, never fired.
                set(f.rg, "infoReturnDeadline", System.currentTimeMillis() - 1);
                check((Long) wait.invoke(f.rg, System.currentTimeMillis()) == -1L
                    && deadline(f) == 0L, "Until OK fired a stale deadline");
            }
            ok(f); waitFor(f, false);
            check(deadline(f) == 0L && phase(f) == 0, "second OK did not return to road text");
        } finally { worker.finish(); defaults(); }
    }
    private static void arrivalDefault() throws Exception {
        settings(com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_VIEW_ARRIVAL,
            com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_HOLD_SHORT);
        CurrentPositionDeliveryTest.Fixture f = new CurrentPositionDeliveryTest.Fixture();
        f.feed("time_remaining_seconds:n:600\n");
        CurrentPositionDeliveryTest.Worker worker = new CurrentPositionDeliveryTest.Worker(f);
        worker.start();
        try {
            // View is a presentation boundary: it selects the default, here Time.
            RgiDeliveryRecoveryTest.method(RouteGuidance.class, "requestViewAreaRefresh", int.class).invoke(f.rg, 0);
            waitFor(f, true);
            stillShowing(f, true, "default Time view auto-returned or armed a timeout");
            long before = System.currentTimeMillis();
            ok(f); waitFor(f, false);
            long expiry = deadline(f);
            check(expiry >= before + 20000 && expiry <= System.currentTimeMillis() + 20000,
                "road text picked with OK is not held for 20 seconds");
            shortenDeadline(f);
            waitFor(f, true);
            check(deadline(f) == 0L && phase(f) == 1, "auto-return did not go back to the Time default");
            ok(f); waitFor(f, false);
            ok(f); waitFor(f, true);
            check(deadline(f) == 0L, "manual return to the Time default kept a timeout");
            // Route end and a new route start over in the default view.
            synchronized (f.rg) {
                ok(f);
                RgiDeliveryRecoveryTest.method(RouteGuidance.class, "resetInfoPresentation").invoke(f.rg);
                check(phase(f) == 1 && deadline(f) == 0L, "route end did not restore the Time default");
            }
        } finally { worker.finish(); defaults(); }
    }
    private static void liveSettingsChange() throws Exception {
        defaults();
        CurrentPositionDeliveryTest.Fixture f = new CurrentPositionDeliveryTest.Fixture();
        f.feed("time_remaining_seconds:n:600\n");
        java.lang.reflect.Field active = RouteGuidance.class.getDeclaredField("activeInstance");
        active.setAccessible(true);
        active.set(null, f.rg);
        CurrentPositionDeliveryTest.Worker worker = new CurrentPositionDeliveryTest.Worker(f);
        worker.start();
        try {
            // The MMI rows act on the running route through RouteGuidance.
            com.luka.carplay.connectivity.CarPlaySettingsUi.selectRgiInfoView(
                com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_VIEW_ARRIVAL);
            waitFor(f, true);
            stillShowing(f, true, "new Time default did not show at once without a timeout");
            ok(f); waitFor(f, false);
            check(deadline(f) != 0L, "OK pick of road text was not timed");
            com.luka.carplay.connectivity.CarPlaySettingsUi.selectRgiInfoHold(
                com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_HOLD_UNTIL_OK);
            stillShowing(f, false, "switching to Until OK did not keep the OK pick");
            long before = System.currentTimeMillis();
            com.luka.carplay.connectivity.CarPlaySettingsUi.selectRgiInfoHold(
                com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_HOLD_LONG);
            long expiry = deadline(f);
            check(expiry >= before + 60000 && expiry <= System.currentTimeMillis() + 60000 && phase(f) == 0,
                "switching to 60 s did not re-time the OK pick");
            com.luka.carplay.connectivity.CarPlaySettingsUi.selectRgiInfoView(
                com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_VIEW_ROAD);
            stillShowing(f, false, "road default kept the old timeout");
            com.luka.carplay.connectivity.CarPlaySettingsUi.selectRgiInfoView(
                com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_VIEW_ARRIVAL);
            waitFor(f, true);
            com.luka.carplay.connectivity.CarPlaySettingsUi.selectRgiInfoView(
                com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_VIEW_ROAD);
            waitFor(f, false);
            check(deadline(f) == 0L && phase(f) == 0, "back to the road default left Time state");
        } finally {
            active.set(null, null);
            worker.finish();
            defaults();
        }
    }
    /** Real RouteGuidance + BAPBridge.onStart(); only the BAP endpoint, cluster and renderer are host doubles. */
    private static final class Rig {
        final RouteGuidance rg = new RouteGuidance();
        final BAPBridge bridge = new BAPBridge();
        final RgiDeliveryRecoveryTest.ColdRenderer renderer = new RgiDeliveryRecoveryTest.ColdRenderer();
        final CurrentPositionDeliveryTest.Output out = new CurrentPositionDeliveryTest.Output();
        final RgiDeliveryRecoveryTest.Cluster cluster;
        Rig() throws Exception {
            java.lang.reflect.Field unsafeField = sun.misc.Unsafe.class.getDeclaredField("theUnsafe");
            unsafeField.setAccessible(true);
            cluster = (RgiDeliveryRecoveryTest.Cluster)
                ((sun.misc.Unsafe) unsafeField.get(null)).allocateInstance(RgiDeliveryRecoveryTest.Cluster.class);
            set(bridge, "initialized", true);
            set(bridge, "nativeStopAttempted", true);
            set(bridge, "csRef", cluster);
            set(bridge, "rendererClient", renderer);
            set(bridge, "appConnectorNavi", java.lang.reflect.Proxy.newProxyInstance(RouteInfoTimeoutTest.class.getClassLoader(),
                new Class[]{de.audi.atip.interapp.combi.bap.navi.CombiBAPServiceNavi.class}, out));
            set(rg, "bap", bridge);
            set(rg, "running", true);
            feed("route_generation:n:100\nroute_state:n:0\ndisconnect_reason:s:new_identify\n");
            renderer.ready = true;
            renderer.frameReady = true;
            RgiDeliveryRecoveryTest.method(RouteGuidance.class, "driveCachedPresentation").invoke(rg);
        }
        void feed(String text) throws Exception { RgiDeliveryRecoveryTest.feed(rg, text); }
        boolean active() throws Exception { return ((Boolean) get(rg, "rgActive")).booleanValue(); }
        int bridgePhase() throws Exception { return ((Integer) get(bridge, "infoPhase")).intValue(); }
        /** Flush cached presentation and due text, then check what was written since mark. */
        void expectOnly(int mark, boolean time, String why) throws Exception {
            RgiDeliveryRecoveryTest.method(RouteGuidance.class, "driveCachedPresentation").invoke(rg);
            RgiDeliveryRecoveryTest.method(RouteGuidance.class, "drivePositionScroll").invoke(rg);
            expectNow(mark, time, why);
        }
        /** No replay: exactly what the live path itself wrote since mark. */
        void expectNow(int mark, boolean time, String why) throws Exception {
            java.util.List<String> written = out.texts.subList(mark, out.texts.size());
            boolean sawTime = false, sawRoad = false;
            for (int i = 0; i < written.size(); i++) {
                String t = written.get(i);
                if (t.startsWith("◌ ")) sawTime = true;
                else if (t.indexOf("Main") >= 0) sawRoad = true;
            }
            check(time ? sawTime && !sawRoad : sawRoad && !sawTime, why + ": " + written);
            check(out.text.startsWith("◌ ") == time, why + " (last text): " + out.text);
        }
        void close() throws Exception {
            feed("route_generation:n:199\nroute_state:n:0\ndisconnect_reason:s:disconnect\n");
        }
    }
    private static final String ROUTE = "route_generation:n:101\nroute_state:n:1\nsource_supports_rg:n:1\n"
        + "maneuver_count:n:1\nmaneuver_list:s:0\nm0_ver:n:1\nm0_type:n:2\nm0_junction_type:n:0\n"
        + "time_remaining_seconds:n:600\ncurrent_road:s:Main Street\n";
    /** A new route opens in the default view, with no flash of the other. */
    private static void routeStartView(boolean arrival) throws Exception {
        settings(arrival ? com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_VIEW_ARRIVAL
                         : com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_VIEW_ROAD,
            com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_HOLD_SHORT);
        Rig r = new Rig();
        try {
            check(phase(r.rg) == (arrival ? 1 : 0), "session reset did not select the default view");
            int mark = r.out.texts.size();
            r.feed(ROUTE + "dist_maneuver_m:n:500\n");
            check(r.cluster.active && r.bridgePhase() == (arrival ? 1 : 0), "route did not start in the default view");
            r.expectOnly(mark, arrival, "route start flashed the other view");
            check(deadline(r.rg) == 0L, "the default view armed a timeout at route start");
        } finally { r.close(); defaults(); }
    }
    /** Hidden: the overlay reopens on a distance-only delta. The trip times are not resent then,
     *  yet the Time default must show at once (onStart wiped the bridge's copy of them). */
    private static void hiddenReopenView(boolean arrival) throws Exception {
        settings(arrival ? com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_VIEW_ARRIVAL
                         : com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_VIEW_ROAD,
            com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_HOLD_SHORT);
        java.lang.reflect.Field far = UI.getDeclaredField("currentRgiFar");
        far.setAccessible(true);
        int savedFar = far.getInt(null);
        far.setInt(null, com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_HIDDEN);
        Rig r = new Rig();
        try {
            int mark = r.out.texts.size();
            r.feed(ROUTE + "dist_maneuver_m:n:5000\n");
            check(!r.active() && ((Boolean) get(r.rg, "closedByFarGate")).booleanValue(),
                "far maneuver did not keep the overlay closed");
            r.expectOnly(mark, arrival, "Hidden status text did not use the default view");
            mark = r.out.texts.size();
            r.feed("dist_maneuver_m:n:300\n");
            check(r.active() && r.cluster.active && r.bridgePhase() == (arrival ? 1 : 0)
                && ((Boolean) get(r.rg, "presentationConfirmed")).booleanValue(),
                "near maneuver did not reopen in the default view");
            // Confirmed at once, so no cached replay follows that could repair the text.
            r.expectNow(mark, arrival, "reopen showed the other view");
            if (!arrival) {
                // Road default: OK right after the reopen finds the trip times too.
                mark = r.out.texts.size();
                RgiDeliveryRecoveryTest.method(RouteGuidance.class, "requestInfoModeToggle").invoke(r.rg);
                check(((Boolean) RgiDeliveryRecoveryTest.method(RouteGuidance.class, "driveInfoPresentation", int.class)
                    .invoke(r.rg, 1)).booleanValue(), "OK after reopen was not applied");
                r.expectNow(mark, true, "OK after reopen did not show Time");
            }
        } finally { r.close(); far.setInt(null, savedFar); defaults(); }
    }
    private static int phase(RouteGuidance rg) throws Exception {
        synchronized (get(rg, "presentationLock")) { return (Integer) get(rg, "desiredInfoPhase"); }
    }
    private static long deadline(RouteGuidance rg) throws Exception {
        synchronized (get(rg, "presentationLock")) { return (Long) get(rg, "infoReturnDeadline"); }
    }
    public static void main(String[] args) throws Exception {
        Log.setLevel(-1);
        autoReturn(false); autoReturn(true); manualReturnAndView(); failedTimeEntry(); clockAndBoundary();
        longHold(); untilOk(); arrivalDefault(); liveSettingsChange();
        routeStartView(false); routeStartView(true); hiddenReopenView(false); hiddenReopenView(true);
        System.out.println("RouteInfoTimeoutTest: 20/60-second and Until OK holds, Road/Arrival default view, live settings,"
            + " route-start and Hidden-reopen view, idle-worker auto-return, latest route, scroll restart, failures, OK/View cancellation"
            + " and clock correction PASS");
    }
}
