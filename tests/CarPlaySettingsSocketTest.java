package com.luka.carplay.bus;

import com.luka.carplay.connectivity.CarPlaySettingsServer;
import com.luka.carplay.connectivity.CarPlaySettingsUi;

import java.io.BufferedReader;
import java.io.DataInputStream;
import java.io.InputStreamReader;
import java.net.Socket;

/** Verifies socket-based settings delivery (zero /tmp/carplay_settings files):
 *  1) CarplayBus.sendStickyBinary replays CMD_UPMIX/CMD_SPATIAL/CMD_ALT_CFG on every hook connect.
 *  2) CarPlaySettingsServer pushes initial snapshot on connect, live updates (incl. HFP),
 *     and preempts stale clients with fresh state. */
public final class CarPlaySettingsSocketTest {

    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    private static int readFrame(DataInputStream in, byte[] outPayload, int expectedLen) throws Exception {
        for (int i = 0; i < outPayload.length; i++) outPayload[i] = 0;
        int magic = in.readInt();
        check(magic == CarplayBus.MAGIC, "bad magic 0x" + Integer.toHexString(magic));
        in.readInt(); // seq
        int type = in.readUnsignedShort();
        int flags = in.readUnsignedByte();
        in.readUnsignedByte(); // rsvd
        int len = in.readInt();
        check(len == expectedLen && len >= 0 && len <= outPayload.length,
              "bad len " + len + " want " + expectedLen);
        if (len > 0) in.readFully(outPayload, 0, len);
        check((flags & CarplayBus.FLAG_BINARY) != 0, "expected FLAG_BINARY on 0x" + Integer.toHexString(type));
        return type;
    }

    private static String readSnapshot(BufferedReader r) throws Exception {
        StringBuffer sb = new StringBuffer();
        String line;
        while ((line = r.readLine()) != null) {
            if ("---".equals(line.trim())) return sb.toString();
            sb.append(line).append('\n');
        }
        throw new AssertionError("unexpected EOF before ---");
    }

    private static void testBusStickyReplay() throws Exception {
        CarplayBus bus = new CarplayBus(0);
        // Queue sticky settings BEFORE start/connect (same order as boot/startup race)
        check(!bus.sendStickyBinary(CarplayBus.CMD_UPMIX, new byte[]{ 2 }), "offline sendSticky returns false");
        check(!bus.sendStickyBinary(CarplayBus.CMD_SPATIAL, new byte[]{ 0 }), "offline sendSticky returns false");
        check(!bus.sendStickyBinary(CarplayBus.CMD_ALT_CFG, new byte[]{ 1, 1, 0, 1, 2 }), "offline sendSticky returns false");

        // Use a dedicated port so we know where to connect
        int port = 19891;
        bus = new CarplayBus(port);
        bus.sendStickyBinary(CarplayBus.CMD_UPMIX, new byte[]{ 2 });
        bus.sendStickyBinary(CarplayBus.CMD_SPATIAL, new byte[]{ 0 });
        bus.sendStickyBinary(CarplayBus.CMD_ALT_CFG, new byte[]{ 1, 1, 0, 1, 2 });
        bus.start();
        try {
            Socket c1 = null;
            for (int i = 0; i < 40 && c1 == null; i++) {
                try { c1 = new Socket("127.0.0.1", port); } catch (Exception e) { Thread.sleep(25); }
            }
            check(c1 != null, "client1 connect");
            c1.setSoTimeout(3000);
            DataInputStream in1 = new DataInputStream(c1.getInputStream());
            byte[] buf = new byte[16];
            check(readFrame(in1, buf, 1) == CarplayBus.CMD_UPMIX && buf[0] == 2, "replay CMD_UPMIX");
            check(readFrame(in1, buf, 1) == CarplayBus.CMD_SPATIAL && buf[0] == 0, "replay CMD_SPATIAL");
            check(readFrame(in1, buf, 5) == CarplayBus.CMD_ALT_CFG && buf[0] == 1 && buf[1] == 1 && buf[2] == 0 && buf[3] == 1 && buf[4] == 2, "replay CMD_ALT_CFG");

            // Live update while connected
            check(bus.sendStickyBinary(CarplayBus.CMD_UPMIX, new byte[]{ 0 }), "live sendSticky returns true");
            check(readFrame(in1, buf, 1) == CarplayBus.CMD_UPMIX && buf[0] == 0, "live CMD_UPMIX=0");
            c1.close();

            // Reconnect: second client sees updated CMD_UPMIX=0 + existing SPATIAL/ALT_CFG
            Socket c2 = new Socket("127.0.0.1", port);
            c2.setSoTimeout(3000);
            DataInputStream in2 = new DataInputStream(c2.getInputStream());
            check(readFrame(in2, buf, 1) == CarplayBus.CMD_UPMIX && buf[0] == 0, "reconnect CMD_UPMIX=0");
            check(readFrame(in2, buf, 1) == CarplayBus.CMD_SPATIAL && buf[0] == 0, "reconnect CMD_SPATIAL=0");
            check(readFrame(in2, buf, 5) == CarplayBus.CMD_ALT_CFG && buf[0] == 1 && buf[1] == 1 && buf[2] == 0 && buf[3] == 1 && buf[4] == 2, "reconnect CMD_ALT_CFG");
            c2.close();
        } finally {
            bus.stop();
        }
    }

    private static void testSettingsServerPush() throws Exception {
        CarPlaySettingsServer srv = new CarPlaySettingsServer(0);
        srv.publish(CarPlaySettingsUi.formatDaemonSettings(1, 1, 0, 1, 0));
        srv.start();
        try {
            int port = -1;
            for (int i = 0; i < 40 && port <= 0; i++) {
                port = srv.getBoundPort();
                if (port <= 0) Thread.sleep(25);
            }
            check(port > 0, "settings server bound");

            Socket s1 = new Socket("127.0.0.1", port);
            s1.setSoTimeout(3000);
            BufferedReader r1 = new BufferedReader(new InputStreamReader(s1.getInputStream(), "UTF-8"));
            String snap1 = readSnapshot(r1);
            check(snap1.indexOf("wireless_carplay=1") >= 0 && snap1.indexOf("hfp_active=0") >= 0, "initial snap: " + snap1);

            srv.publish(CarPlaySettingsUi.formatDaemonSettings(0, 1, 1, 1, 1));
            String snap2 = readSnapshot(r1);
            check(snap2.indexOf("wireless_carplay=0") >= 0
                    && snap2.indexOf("wifi_internet=1") >= 0
                    && snap2.indexOf("hfp_active=1") >= 0, "live snap: " + snap2);

            // Second client preempts first and immediately gets latest snapshot
            Socket s2 = new Socket("127.0.0.1", port);
            s2.setSoTimeout(3000);
            BufferedReader r2 = new BufferedReader(new InputStreamReader(s2.getInputStream(), "UTF-8"));
            String snap3 = readSnapshot(r2);
            check(snap3.indexOf("wireless_carplay=0") >= 0
                    && snap3.indexOf("wifi_internet=1") >= 0
                    && snap3.indexOf("hfp_active=1") >= 0, "reconnect snap: " + snap3);

            // One-shot FIFO event is delivered live without overwriting latest snapshot
            srv.sendEvent("forget_peer=bt:11:22:33:44:55:66\n---\n");
            String ev = readSnapshot(r2);
            check(ev.trim().equals("forget_peer=bt:11:22:33:44:55:66"), "expected forget_peer event, got: " + ev);

            // Third client reconnecting does not receive replayed one-shot event, only snapshot
            Socket s3 = new Socket("127.0.0.1", port);
            s3.setSoTimeout(3000);
            BufferedReader r3 = new BufferedReader(new InputStreamReader(s3.getInputStream(), "UTF-8"));
            String snap4 = readSnapshot(r3);
            check(snap4.indexOf("forget_peer=") < 0
                    && snap4.indexOf("wireless_carplay=0") >= 0
                    && snap4.indexOf("wifi_internet=1") >= 0, "reconnect after event snap: " + snap4);

            // One-shot wake event is delivered live without replaying to future reconnects
            srv.sendEvent("wake=power\n---\n");
            String wakeEv = readSnapshot(r3);
            check(wakeEv.trim().equals("wake=power"), "expected wake=power event, got: " + wakeEv);
            Socket s4 = new Socket("127.0.0.1", port);
            s4.setSoTimeout(3000);
            BufferedReader r4 = new BufferedReader(new InputStreamReader(s4.getInputStream(), "UTF-8"));
            String snap5 = readSnapshot(r4);
            check(snap5.indexOf("wake=") < 0
                    && snap5.indexOf("wireless_carplay=0") >= 0, "reconnect after wake event snap: " + snap5);
            s1.close();
            s2.close();
            s3.close();
            s4.close();
        } finally {
            srv.stop();
        }
    }

    private static void testSettingsServerTransientBindRetry() throws Exception {
        java.net.ServerSocket blocker = new java.net.ServerSocket();
        blocker.setReuseAddress(true);
        blocker.bind(new java.net.InetSocketAddress("127.0.0.1", 0));
        int port = blocker.getLocalPort();
        CarPlaySettingsServer srv = new CarPlaySettingsServer(port);
        try {
            srv.publish("wireless_carplay=1\n---\n");
            srv.start();
            // Repeated publishes during bind backoff must not spin or break retry
            for (int i = 0; i < 6; i++) {
                Thread.sleep(25);
                srv.publish("wireless_carplay=1\nseq=" + i + "\n---\n");
            }
            check(srv.getBoundPort() == -1, "server must not report bound while port is occupied");
            blocker.close();
            long deadline = System.currentTimeMillis() + 4000;
            while (srv.getBoundPort() != port && System.currentTimeMillis() < deadline) {
                Thread.sleep(25);
            }
            check(srv.getBoundPort() == port, "server must auto-bind after transient port conflict clears");
            Socket c = new Socket("127.0.0.1", port);
            c.setSoTimeout(3000);
            BufferedReader r = new BufferedReader(new InputStreamReader(c.getInputStream(), "UTF-8"));
            String snap = readSnapshot(r);
            check(snap.indexOf("wireless_carplay=1") >= 0 && snap.indexOf("seq=5") >= 0,
                "expected latest snapshot after retry bind: " + snap);
            c.close();
        } finally {
            try { blocker.close(); } catch (Exception ignored) {}
            srv.stop();
        }

        // stop() while waiting in bind backoff must return promptly without hanging
        java.net.ServerSocket blocker2 = new java.net.ServerSocket();
        blocker2.setReuseAddress(true);
        blocker2.bind(new java.net.InetSocketAddress("127.0.0.1", 0));
        CarPlaySettingsServer srv2 = new CarPlaySettingsServer(blocker2.getLocalPort());
        try {
            srv2.start();
            Thread.sleep(80);
            long t0 = System.currentTimeMillis();
            srv2.stop();
            long dt = System.currentTimeMillis() - t0;
            check(dt < 800, "stop() during bind backoff must return promptly, took " + dt + "ms");
        } finally {
            try { blocker2.close(); } catch (Exception ignored) {}
            srv2.stop();
        }
    }

    private static void testSettingsServerCloseOutsideLock() throws Exception {
        final CarPlaySettingsServer srv = new CarPlaySettingsServer(0);
        final java.util.concurrent.CountDownLatch enteredClose = new java.util.concurrent.CountDownLatch(1);
        final java.util.concurrent.CountDownLatch releaseClose = new java.util.concurrent.CountDownLatch(1);
        final boolean[] closeReturned = { false };
        Socket slowSocket = new Socket() {
            public void close() {
                enteredClose.countDown();
                try { releaseClose.await(5, java.util.concurrent.TimeUnit.SECONDS); }
                catch (InterruptedException ignored) {}
                closeReturned[0] = true;
            }
        };
        java.lang.reflect.Field fSock = CarPlaySettingsServer.class.getDeclaredField("clientSocket");
        fSock.setAccessible(true);
        fSock.set(srv, slowSocket);
        Thread stopper = new Thread(new Runnable() {
            public void run() { srv.stop(); }
        });
        stopper.start();
        check(enteredClose.await(2, java.util.concurrent.TimeUnit.SECONDS), "stop() must invoke close()");
        final java.util.concurrent.CountDownLatch published = new java.util.concurrent.CountDownLatch(1);
        final boolean[] publishedBeforeCloseEnded = { false };
        Thread pub = new Thread(new Runnable() {
            public void run() {
                srv.publish("wireless_carplay=1\n---\n");
                publishedBeforeCloseEnded[0] = !closeReturned[0];
                published.countDown();
            }
        });
        pub.start();
        try {
            check(published.await(1, java.util.concurrent.TimeUnit.SECONDS) && publishedBeforeCloseEnded[0],
                "publish() must complete before blocked socket.close() returns");
        } finally {
            releaseClose.countDown();
            stopper.join(3000);
            pub.join(3000);
        }
    }

    public static void main(String[] args) throws Exception {
        testBusStickyReplay();
        testSettingsServerPush();
        testSettingsServerTransientBindRetry();
        testSettingsServerCloseOutsideLock();
        System.out.println("CarPlaySettingsSocketTest: CarplayBus sticky replay + SettingsServer :19811 push, bind-retry & lock-free close PASS");
    }
}
