/*
 * CarPlaySettingsServer — localhost TCP push server (127.0.0.1:19811) for
 * non-dio_manager native consumers (wireless-daemon, which forwards policy
 * flags + HFP state to libsi_adapter.so over /tmp/carplay_si_control.sock and
 * applies wifi_internet locally with persistent caching in /mnt/persist/carplay).
 *
 * Replaces /tmp/carplay_settings and /tmp/carplay_hfp_active polling with
 * immediate socket push while keeping HMI threads strictly non-blocking:
 * publish() only updates a single coalescing snapshot slot and wakes the
 * dedicated writer thread.  Every new client connection immediately receives
 * the latest snapshot and preempts any stale socket.
 *
 * Wire format (UTF-8 lines terminated by "---\n"):
 *   wireless_carplay=0|1\n
 *   usb_carplay=0|1\n
 *   wifi_internet=0|1\n
 *   auto_connect=0|1\n
 *   hfp_active=0|1\n
 *   ---\n
 *
 * Java 1.4 / Foundation 1.1: no generics, autoboxing, or enhanced-for.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.connectivity;

import com.luka.carplay.framework.Log;

import java.io.IOException;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.util.LinkedList;

public final class CarPlaySettingsServer {

    private static final String TAG = "SettingsSrv";

    public static final String HOST = "127.0.0.1";
    public static final int    PORT = 19811;

    private static final CarPlaySettingsServer INSTANCE = new CarPlaySettingsServer(PORT);

    public static CarPlaySettingsServer getInstance() { return INSTANCE; }

    /* Package-local / test constructor for ephemeral port testing. */
    public CarPlaySettingsServer(int port) { this.port = port; }

    private final int port;
    private final Object lock = new Object();

    private volatile boolean running = false;
    private int lifecycleGeneration = 0;
    private Thread acceptThread;
    private Thread writerThread;
    private ServerSocket serverSocket;
    private Socket clientSocket;
    private OutputStream clientOut;
    private byte[] latestPayload;
    private int snapshotSeq = 0;
    private int sentSeq = 0;
    private final LinkedList pendingEvents = new LinkedList();

    public int getBoundPort() {
        synchronized (lock) {
            return serverSocket != null ? serverSocket.getLocalPort() : -1;
        }
    }

    public void start() {
        synchronized (lock) {
            if (running) return;
            final int lifecycle = ++lifecycleGeneration;
            running = true;
            acceptThread = new Thread(new Runnable() {
                public void run() { acceptLoop(lifecycle); }
            }, "carplay-settings-srv");
            acceptThread.setDaemon(true);
            acceptThread.start();
        }
    }

    public void stop() {
        Thread a, w;
        synchronized (lock) {
            running = false;
            ++lifecycleGeneration;
            closeClientLocked();
            if (serverSocket != null) {
                try { serverSocket.close(); } catch (IOException ignored) { }
                serverSocket = null;
            }
            lock.notifyAll();
            a = acceptThread; acceptThread = null;
            w = writerThread; writerThread = null;
        }
        joinOther(a);
        joinOther(w);
    }

    /** Record the latest UTF-8 snapshot and wake the writer thread (non-blocking). */
    public void publish(String snapshot) {
        if (snapshot == null) return;
        byte[] bytes;
        try {
            bytes = snapshot.getBytes("UTF-8");
        } catch (Throwable t) {
            Log.w(TAG, "encode failed: " + t);
            return;
        }
        synchronized (lock) {
            latestPayload = bytes;
            snapshotSeq++;
            lock.notifyAll();
        }
    }

    /** Enqueue a one-shot UTF-8 control event (e.g. forget_peer=...) in FIFO order. */
    public void sendEvent(String eventPayload) {
        if (eventPayload == null || eventPayload.length() == 0) return;
        byte[] bytes;
        try {
            bytes = eventPayload.getBytes("UTF-8");
        } catch (Throwable t) {
            Log.w(TAG, "encode event failed: " + t);
            return;
        }
        synchronized (lock) {
            if (pendingEvents.size() >= 64) {
                pendingEvents.removeFirst();
            }
            pendingEvents.addLast(bytes);
            lock.notifyAll();
        }
    }

    private boolean isCurrentRun(int lifecycle) {
        return running && lifecycleGeneration == lifecycle;
    }

    private void acceptLoop(final int lifecycle) {
        ServerSocket ss = null;
        try {
            ss = new ServerSocket();
            ss.setReuseAddress(true);
            ss.bind(new InetSocketAddress(InetAddress.getByName(HOST), port));
        } catch (IOException e) {
            if (ss != null) try { ss.close(); } catch (IOException ignored) { }
            Log.e(TAG, "bind " + HOST + ":" + port + " failed: " + e.getMessage());
            synchronized (lock) {
                if (lifecycleGeneration == lifecycle) running = false;
            }
            return;
        }
        synchronized (lock) {
            if (!isCurrentRun(lifecycle)) {
                try { ss.close(); } catch (IOException ignored) { }
                return;
            }
            serverSocket = ss;
            writerThread = new Thread(new Runnable() {
                public void run() { writerLoop(lifecycle); }
            }, "carplay-settings-writer");
            writerThread.setDaemon(true);
            writerThread.start();
        }
        Log.i(TAG, "listening on " + HOST + ":" + ss.getLocalPort());
        while (isCurrentRun(lifecycle)) {
            Socket s = null;
            try {
                s = ss.accept();
                s.setTcpNoDelay(true);
                s.setKeepAlive(true);
                OutputStream o = s.getOutputStream();
                synchronized (lock) {
                    if (!isCurrentRun(lifecycle) || serverSocket != ss) {
                        s.close();
                        continue;
                    }
                    closeClientLocked();
                    clientSocket = s;
                    clientOut = o;
                    sentSeq = 0; /* force immediate snapshot push to new client */
                    lock.notifyAll();
                }
                Log.i(TAG, "settings client connected");
            } catch (IOException e) {
                if (s != null) try { s.close(); } catch (IOException ignored) { }
                if (isCurrentRun(lifecycle)) {
                    Log.w(TAG, "accept error: " + e.getMessage());
                    sleep(200);
                }
            }
        }
    }

    private void writerLoop(int lifecycle) {
        while (true) {
            OutputStream out;
            byte[] payload;
            int seq;
            synchronized (lock) {
                while (isCurrentRun(lifecycle)
                        && (clientOut == null
                            || (pendingEvents.isEmpty()
                                && (latestPayload == null || sentSeq == snapshotSeq)))) {
                    try { lock.wait(); } catch (InterruptedException ignored) { }
                }
                if (!isCurrentRun(lifecycle)) return;
                out = clientOut;
                if (!pendingEvents.isEmpty()) {
                    payload = (byte[]) pendingEvents.removeFirst();
                    seq = -1;
                } else {
                    payload = latestPayload;
                    seq = snapshotSeq;
                }
            }
            try {
                out.write(payload);
                out.flush();
                if (seq >= 0) {
                    synchronized (lock) {
                        if (clientOut == out && snapshotSeq == seq) {
                            sentSeq = seq;
                        }
                    }
                }
            } catch (IOException e) {
                Log.w(TAG, "write failed: " + e.getMessage());
                synchronized (lock) {
                    if (seq < 0 && pendingEvents.size() < 64) {
                        pendingEvents.addFirst(payload);
                    }
                    if (clientOut == out) closeClientLocked();
                }
            }
        }
    }

    private void closeClientLocked() {
        if (clientOut != null) {
            try { clientOut.close(); } catch (IOException ignored) { }
            clientOut = null;
        }
        if (clientSocket != null) {
            try { clientSocket.close(); } catch (IOException ignored) { }
            clientSocket = null;
        }
    }

    private static void joinOther(Thread t) {
        if (t != null && t != Thread.currentThread()) {
            try { t.join(1000); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
        }
    }

    private static void sleep(long ms) {
        try { Thread.sleep(ms); } catch (InterruptedException ignored) { }
    }
}
