import com.luka.carplay.applinks.AppLinksManager;
import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.framework.Log;
import de.audi.app.terminalmode.SmartphoneManager;
import de.audi.app.terminalmode.device.TMDevice;
import de.audi.app.terminalmode.device.TMDeviceID;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.PipedInputStream;
import java.io.PipedOutputStream;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.net.Socket;
import java.security.Permission;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/** Host-only JDK 8 instrumentation. Exercise the real bus reader and phones.dat writer. */
public final class AppLinksPersistenceTest implements CarplayBus.Listener {
    private static final String A = "AA_00_00_00_00_01";
    private static final String B = "BB_00_00_00_00_02";
    private static final String BUNDLE = "org.example.maps";
    private static final AppLinksManager manager = AppLinksManager.getInstance();
    private static final CarplayBus bus = CarplayBus.getInstance();
    private static String root;
    private DataOutputStream wire;
    private DataInputStream outWire;
    private int sequence;
    private final CountDownLatch first = new CountDownLatch(1);
    private final CountDownLatch last = new CountDownLatch(1);
    private volatile long firstNs;

    private static void check(boolean ok, String why) {
        if (!ok) throw new AssertionError(why);
    }

    /** Block only the actual opening of phones.dat.tmp. renameTo checks write access too. */
    private static final class Gate extends SecurityManager {
        final String path = new File(root, "phones.dat.tmp").getPath();
        final String dataPath = new File(root, "phones.dat").getPath();
        final CountDownLatch opened = new CountDownLatch(1);
        final CountDownLatch release = new CountDownLatch(1);
        final CountDownLatch denied = new CountDownLatch(1);
        final CountDownLatch readEntered = new CountDownLatch(1);
        final CountDownLatch readRelease = new CountDownLatch(1);
        volatile boolean pauseReaderRead;
        volatile boolean fail;
        volatile int attempts;

        public void checkPermission(Permission permission) {}
        public void checkRead(String file) {
            if (!pauseReaderRead || !dataPath.equals(file)) return;
            if (!"test-carplay-bus-reader".equals(Thread.currentThread().getName())) return;
            pauseReaderRead = false;
            readEntered.countDown();
            try {
                if (!readRelease.await(10, TimeUnit.SECONDS)) throw new SecurityException("read gate timeout");
            } catch (InterruptedException e) {
                throw new SecurityException("interrupted");
            }
        }
        public void checkWrite(String file) {
            if (!path.equals(file)) return;
            Class[] stack = getClassContext();
            for (int i = 0; i < stack.length; i++) {
                if (stack[i] != FileOutputStream.class) continue;
                attempts++;
                opened.countDown();
                try {
                    if (!release.await(10, TimeUnit.SECONDS)) throw new SecurityException("gate timeout");
                } catch (InterruptedException e) {
                    throw new SecurityException("interrupted");
                }
                if (fail) {
                    denied.countDown();
                    throw new SecurityException("injected first write failure");
                }
                return;
            }
        }
    }

    private static Field busField(String name) throws Exception {
        Field field = bus.getClass().getDeclaredField(name);
        field.setAccessible(true);
        return field;
    }

    private void startReader() throws Exception {
        PipedInputStream input = new PipedInputStream(65536);
        wire = new DataOutputStream(new PipedOutputStream(input));
        PipedInputStream outIn = new PipedInputStream(65536);
        PipedOutputStream outOut = new PipedOutputStream(outIn);
        outWire = new DataInputStream(outIn);
        busField("running").setBoolean(bus, true);
        busField("sock").set(bus, new Socket());
        busField("in").set(bus, input);
        busField("out").set(bus, outOut);
        busField("connectionGeneration").setInt(bus, 1);
        bus.on(CarplayBus.EVT_APPLINKS_CATALOG, manager);
        bus.on(CarplayBus.EVT_AUDIO_FORMAT, this);
        final Method reader = bus.getClass().getDeclaredMethod("readerLoop", new Class[] { Integer.TYPE });
        reader.setAccessible(true);
        Thread thread = new Thread(new Runnable() {
            public void run() {
                try { reader.invoke(bus, new Object[] { new Integer(0) }); }
                catch (Exception e) { throw new RuntimeException(e); }
            }
        }, "test-carplay-bus-reader");
        thread.setDaemon(true);
        thread.start();
        final Method writer = bus.getClass().getDeclaredMethod("writerLoop", new Class[] { Integer.TYPE });
        writer.setAccessible(true);
        Thread writerThread = new Thread(new Runnable() {
            public void run() {
                try { writer.invoke(bus, new Object[] { new Integer(0) }); }
                catch (Exception e) { throw new RuntimeException(e); }
            }
        }, "test-carplay-bus-writer");
        writerThread.setDaemon(true);
        writerThread.start();
    }

    private void frame(int type, int flags, byte[] payload) throws Exception {
        wire.writeInt(CarplayBus.MAGIC);
        wire.writeInt(++sequence);
        wire.writeShort(type);
        wire.writeByte(flags);
        wire.writeByte(0);
        wire.writeInt(payload.length);
        wire.write(payload);
        wire.flush();
    }

    private void catalog(String name) throws Exception {
        String text = "state:i:2\ngen:i:" + sequence + "\npart:i:0\nparts:i:1\nn:i:1\na.0:s:2|ab12|"
            + BUNDLE + "||" + name + "\n";
        frame(CarplayBus.EVT_APPLINKS_CATALOG, CarplayBus.FLAG_STICKY, text.getBytes("UTF-8"));
    }

    private void marker(int id) throws Exception {
        frame(CarplayBus.EVT_AUDIO_FORMAT, CarplayBus.FLAG_BINARY, new byte[] { (byte)id });
    }

    public void onFrame(int type, int flags, byte[] data, int length) {
        if (length == 1 && data[0] == 1) {
            firstNs = System.nanoTime();
            first.countDown();
        }
        if (length == 1 && data[0] == 2) last.countDown();
    }

    private static void select(String phone) {
        TMDeviceID id = new TMDeviceID(phone.replace('_', ':'), SmartphoneManager.SmartphoneType.CARPLAY);
        manager.onDeviceChanged(new TMDevice(id), true);
        check(phone.equals(manager.getActivePhoneKey()), "wrong active phone");
    }

    private static boolean stored(String a, String b) throws Exception {
        // A new instance reads the actual file without flushing or touching the live manager.
        Constructor ctor = AppLinksManager.class.getDeclaredConstructor(new Class[0]);
        ctor.setAccessible(true);
        AppLinksManager fresh = (AppLinksManager)ctor.newInstance(new Object[0]);
        fresh.setStorageRootForTest(root);
        AppLinksManager.PhoneProfile[] phones = fresh.getPhones();
        if (phones.length != (b == null ? 1 : 2)) return false;
        boolean foundA = false, foundB = false;
        for (int i = 0; i < phones.length; i++) {
            AppLinksManager.PhoneProfile p = phones[i];
            if (p.apps.length != 1 || !BUNDLE.equals(p.apps[0].bundleId)) return false;
            if (A.equals(p.phoneKey)) foundA = a.equals(p.apps[0].displayName);
            if (B.equals(p.phoneKey)) foundB = b != null && b.equals(p.apps[0].displayName);
        }
        return foundA && (b == null || foundB);
    }

    private static void awaitStored(String a, String b) throws Exception {
        long end = System.nanoTime() + TimeUnit.SECONDS.toNanos(6);
        while (!stored(a, b)) {
            check(System.nanoTime() < end, "disk did not converge to " + a + "/" + b);
            Thread.sleep(10);
        }
    }

    private void run(String mode, Gate gate) throws Exception {
        if ("handover".equals(mode)) {
            gate.release.countDown();
            select(A);
            startReader();
            Field loadedField = AppLinksManager.class.getDeclaredField("loaded");
            loadedField.setAccessible(true);
            loadedField.setBoolean(manager, false);
            gate.pauseReaderRead = true;
            catalog("discarded");
            check(gate.readEntered.await(5, TimeUnit.SECONDS), "reader never entered loadFromDisk");
            /* Flip loaded=true so select(B) skips the monitor held by loadFromDisk() and
             * switches A -> B right before handleCatalogFrame re-checks deviceGeneration. */
            loadedField.setBoolean(manager, true);
            select(B);
            gate.readRelease.countDown();
            /* Expect one CMD_APPLINKS_REFRESH {2} replay request scoped to connection gen 1. */
            long replayDeadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(5);
            while (outWire.available() < 17) {
                check(System.nanoTime() < replayDeadline, "handover replay request not sent");
                Thread.sleep(10);
            }
            int magic = outWire.readInt();
            outWire.readInt(); /* seq */
            int type = outWire.readUnsignedShort();
            int flags = outWire.readUnsignedByte();
            outWire.readUnsignedByte(); /* reserved */
            int plen = outWire.readInt();
            byte[] payload = new byte[plen];
            outWire.readFully(payload);
            check(magic == CarplayBus.MAGIC, "bad replay frame magic");
            check(type == CarplayBus.CMD_APPLINKS_REFRESH, "expected CMD_APPLINKS_REFRESH");
            check((flags & CarplayBus.FLAG_BINARY) != 0, "expected binary refresh command");
            check(plen == 1 && payload[0] == 2, "expected cached catalog replay payload {2}");
            check(manager.getPhoneCount() == 0, "discarded A->B frame must not be assigned to B");
            catalog("replayed-B");
            long end = System.nanoTime() + TimeUnit.SECONDS.toNanos(6);
            while (true) {
                Constructor ctor = AppLinksManager.class.getDeclaredConstructor(new Class[0]);
                ctor.setAccessible(true);
                AppLinksManager fresh = (AppLinksManager)ctor.newInstance(new Object[0]);
                fresh.setStorageRootForTest(root);
                AppLinksManager.PhoneProfile[] phones = fresh.getPhones();
                if (phones.length == 1 && B.equals(phones[0].phoneKey)
                        && phones[0].apps.length == 1 && "replayed-B".equals(phones[0].apps[0].displayName)) {
                    break;
                }
                check(System.nanoTime() < end, "replayed catalog for B did not persist");
                Thread.sleep(10);
            }
            System.out.println("handover replay_requested=true persisted=replayed-B");
            return;
        }
        boolean slow = "slow".equals(mode);
        boolean retry = "retry".equals(mode);
        if (!slow) gate.release.countDown();
        select(A);
        startReader();
        long start = System.nanoTime();
        catalog("initial");
        marker(1);
        check(gate.opened.await(5, TimeUnit.SECONDS), "write never started");
        if (retry) {
            awaitStored("initial", null);
            gate.fail = true;
            catalog("retried");
            check(gate.denied.await(5, TimeUnit.SECONDS), "fault not exercised");
            check(stored("initial", null), "previous catalog lost after failed write");
            gate.fail = false;
            /* Must converge from the delayed retry alone without any new event or flush. */
            awaitStored("retried", null);
        }
        // Repeat the same catalog, then supersede it while the initial save is blocked.
        if (!retry) {
            catalog("initial");
            catalog("middle");
        }
        catalog("latest");
        marker(2);
        // Keep the same injected stall even when the reader completes early.
        gate.release.await(500, TimeUnit.MILLISECONDS);
        boolean beforeRelease = last.getCount() == 0;
        int blockedWriters = slow ? gate.attempts : 0;
        gate.release.countDown();
        check(first.await(5, TimeUnit.SECONDS) && last.await(5, TimeUnit.SECONDS), "missing bus marker");
        long elapsedUs = (firstNs - start) / 1000;
        System.out.println(mode + " first_marker_us=" + elapsedUs + " blocked_writers=" + blockedWriters
            + " blocked=" + slow + " delivered_before_unblock=" + (slow ? String.valueOf(beforeRelease) : "n/a")
            + " injected_failure=" + (gate.denied.getCount() == 0));
        check("latest".equals(manager.getActiveOrFirstPhone().apps[0].displayName), "stale live state");
        awaitStored("latest", null); // Neither disconnect nor the next phone should be needed to save A.
        manager.onDeviceChanged(null, false);
        select(B);
        catalog("second");
        awaitStored("latest", "second");
        System.out.println(mode + " persisted=latest/second attempts=" + gate.attempts);
        check(!slow || blockedWriters == 1, "concurrent writes to the same temporary file");
        check(!slow || beforeRelease, "bus waited behind a blocked catalog write");
    }

    public static void main(String[] args) throws Exception {
        Log.setLevel(-1);
        root = args[0];
        manager.setStorageRootForTest(root);
        manager.setTempDirForTest(root);
        if ("restart".equals(args[1])) {
            check(stored("latest", "second"), "wrong catalog on restart");
            System.out.println("restart persisted=latest/second");
            return;
        }
        check(System.getSecurityManager() == null, "requires a standalone test JVM");
        Gate gate = new Gate();
        System.setSecurityManager(gate);
        try {
            new AppLinksPersistenceTest().run(args[1], gate);
        } finally {
            gate.release.countDown();
            gate.readRelease.countDown();
            bus.stop();
            System.setSecurityManager(null);
        }
    }
}
