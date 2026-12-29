package com.luka.carplay.core;

import com.luka.carplay.input.ConsoleKeyCarPlay;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import de.audi.app.terminalmode.IContext;

public final class CarPlayAppLifecycleTest {
    static Object stateLock;
    private static Object value(String name) throws Exception {
        Field f = CarPlayApp.class.getDeclaredField(name);
        f.setAccessible(true);
        return f.get(null);
    }
    private static void set(String name, Object value) throws Exception {
        Field f = CarPlayApp.class.getDeclaredField(name);
        f.setAccessible(true);
        f.set(null, value);
    }
    private static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
    }
    private static void settled() throws Exception {
        long deadline = System.currentTimeMillis() + 5000;
        do {
            synchronized (stateLock) {
                if (value("lifecycleGeneration").equals(value("lifecycleAppliedGeneration"))) return;
            }
            Thread.sleep(5);
        } while (System.currentTimeMillis() < deadline);
        throw new AssertionError("lifecycle did not settle");
    }
    private static Thread rebindThread() {
        for (Thread t : Thread.getAllStackTraces().keySet())
            if (t.isAlive() && t.getName().equals("carplay-rgd-rebind")) return t;
        return null;
    }
    private static void awaitRebind(boolean blocked) throws Exception {
        long deadline = System.currentTimeMillis() + 5000;
        do {
            Thread t = rebindThread();
            if (blocked ? t != null && t.getState() == Thread.State.BLOCKED : t == null) return;
            Thread.sleep(5);
        } while (System.currentTimeMillis() < deadline);
        throw new AssertionError("rebind did not reach expected state blocked=" + blocked);
    }
    private static void blockLastModule(IContext context) throws Exception {
        synchronized (LifecycleTestModule.gate) {
            LifecycleTestModule.blockIndex = 2;
            LifecycleTestModule.entered = -1;
            LifecycleTestModule.released = false;
        }
        CarPlayApp.onActivate(context);
        long deadline = System.currentTimeMillis() + 5000;
        synchronized (LifecycleTestModule.gate) {
            while (LifecycleTestModule.entered != 2) {
                long remaining = deadline - System.currentTimeMillis();
                check(remaining > 0, "lifecycle worker did not enter last module");
                LifecycleTestModule.gate.wait(remaining);
            }
        }
    }
    private static void releaseModule() {
        synchronized (LifecycleTestModule.gate) {
            LifecycleTestModule.released = true;
            LifecycleTestModule.gate.notifyAll();
        }
    }
    private static void modules(int alt, int rgd, int others, String what) {
        int[] want = {alt, rgd, others, others, others};
        for (int i = 0; i < want.length; ++i)
            check(LifecycleTestModule.count(i) == want[i], what + ": module " + i + " starts");
    }
    public static void main(String[] args) throws Exception {
        stateLock = value("lock");
        IContext context = new IContext() { };
        String scenario = args[0];
        if (scenario.equals("publication")) {
            /* Exercise the release/publication boundary directly. With the old
             * split publication, this exact Navigation edge is discarded. */
            synchronized (stateLock) {
                set("active", Boolean.TRUE); set("desiredContext", context);
                set("lifecycleGeneration", Integer.valueOf(1));
            }
            Method apply = CarPlayApp.class.getDeclaredMethod("applyLifecycle",
                int.class, boolean.class, IContext.class);
            apply.setAccessible(true);
            apply.invoke(null, Integer.valueOf(1), Boolean.TRUE, context);
            CarPlayApp.onNavigationServiceChanged();
            awaitRebind(false);
            check(LifecycleTestModule.count(1) == 2, "Navigation edge lost after lifecycle release");
        } else if (scenario.equals("during-start") || scenario.equals("replug")) {
            blockLastModule(context);
            CarPlayApp.onNavigationServiceChanged();
            awaitRebind(true); /* real worker waits on real lifecycle monitor */
            if (scenario.equals("replug")) {
                CarPlayApp.onDeactivate();
                CarPlayApp.onActivate(new IContext() { });
            }
            releaseModule(); settled(); awaitRebind(false);
            int expectedOther = scenario.equals("replug") ? 2 : 1;
            check(LifecycleTestModule.count(0) == expectedOther, "unexpected altScreen restart");
            check(LifecycleTestModule.count(1) == 2, "missing rebind or stale generation rebind");
            check(LifecycleTestModule.count(2) == expectedOther, "unexpected input restart");
        } else if (scenario.equals("failure")) {
            FrameworkRef.failNext = true;
            CarPlayApp.onActivate(context); settled();
            check(LifecycleTestModule.count(0) == 0, "injected constructor failure ignored");
            CarPlayApp.onDeactivateAndWait();
            CarPlayApp.onActivate(context); settled();
            check(LifecycleTestModule.count(1) == 1, "worker failed to recover after exception");
        } else if (scenario.equals("bounce")) {
            CarPlayApp.onActivate(context); settled();
            CarPlayApp.onDeactivate(); Thread.sleep(25); CarPlayApp.onActivate(context); settled();
            for (int i = 0; i < LifecycleTestModule.starts.length; ++i)
                check(LifecycleTestModule.count(i) == 2, "existing debounce restart behavior changed");
        } else if (scenario.equals("android-auto")) {
            CarPlayApp.onActivateAndroidAuto(context); settled();
            check(CarPlayApp.isAndroidAutoActive() && !CarPlayApp.isActive(), "Android Auto seen as CarPlay");
            modules(1, 1, 0, "Android Auto modules");
            CarPlayApp.onDeactivate(); settled();   /* stock reports "no CarPlay phone" */
            check(CarPlayApp.isAndroidAutoActive(), "CarPlay departure ended Android Auto");
            CarPlayApp.onDeactivateAndroidAuto(); settled();
            check(!CarPlayApp.isAndroidAutoActive(), "Android Auto remained active");
            check(LifecycleTestModule.stops[0] > 0 && LifecycleTestModule.stops[1] > 0, "modules left running");
            check(ConsoleKeyCarPlay.installs == 0 && ConsoleKeyCarPlay.uninstalls == 0,
                "CarPlay keys touched by Android Auto");
        } else if (scenario.equals("handover")) {
            CarPlayApp.onActivate(context); settled();
            check(CarPlayApp.isActive(), "CarPlay not active");
            check(ConsoleKeyCarPlay.installs == 1, "CarPlay keys not installed");
            CarPlayApp.onActivateAndroidAuto(context); settled();
            check(!CarPlayApp.isActive() && CarPlayApp.isAndroidAutoActive(), "Android Auto did not take over");
            check(ConsoleKeyCarPlay.uninstalls == 1, "CarPlay keys kept under Android Auto");
            modules(2, 2, 1, "takeover by Android Auto");
            CarPlayApp.onActivate(context); settled();
            check(CarPlayApp.isActive() && !CarPlayApp.isAndroidAutoActive(), "CarPlay did not take over");
            check(ConsoleKeyCarPlay.installs == 2, "CarPlay keys not reinstalled");
            modules(3, 3, 2, "takeover by CarPlay");
            CarPlayApp.onDeactivateAndroidAuto(); settled();   /* late departure of the old phone */
            check(CarPlayApp.isActive(), "Android Auto departure ended CarPlay");
        } else throw new AssertionError("unknown scenario");
        CarPlayApp.onDeactivateAndWait(); settled();
        check(!CarPlayApp.isActive(), "disconnect remained active");
        check(!LifecycleTestModule.badLockOrder, "module ran under small state lock");
        System.out.println("CarPlayAppLifecycleTest: " + scenario + " PASS");
    }
}
