/*
 * CompanionServer - localhost line protocol (127.0.0.1:19812) with carplay-companion, the native
 * program that does what the HMI's Java cannot do itself (wireless/companion).
 *
 *   to the companion     report\n         save the logs on the SD card
 *   from the companion   report=WORD\n    busy, saved, no_card or failed
 *
 * One client at a time: a second one waits until the first is gone. The HMI thread never writes to
 * the socket, a timer thread does.
 *
 * Java 1.4 / Foundation 1.1: no generics, autoboxing, or enhanced-for.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.connectivity;

import com.luka.carplay.framework.Log;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.util.Timer;
import java.util.TimerTask;

public final class CompanionServer {

    private static final String TAG = "Companion";

    public static final String HOST = "127.0.0.1";
    public static final int    PORT = 19812;
    /** Installed with the wireless stack. Without it there is no row in the menu. */
    private static String program = "/mnt/app/root/hooks/carplay-companion";

    public static final int REPORT_IDLE    = 0;
    public static final int REPORT_BUSY    = 1;
    public static final int REPORT_SAVED   = 2;
    public static final int REPORT_NO_CARD = 3;
    public static final int REPORT_FAILED  = 4;

    private static final long BIND_RETRY_MS = 1000L;

    private static final CompanionServer INSTANCE = new CompanionServer(PORT, new Runnable() {
        public void run() { CarPlaySettingsUi.requestReportSync(); }
    });

    public static CompanionServer getInstance() { return INSTANCE; }

    private final int port;
    private final Runnable onChange;
    private final Object lock = new Object();
    private Timer writer;
    private ServerSocket serverSocket;
    private Socket client;
    private boolean started = false;
    private volatile int report = REPORT_IDLE;

    public CompanionServer(int port, Runnable onChange) {
        this.port = port;
        this.onChange = onChange;
    }

    public static boolean isInstalled() {
        try {
            return new File(program).isFile();
        } catch (Throwable t) {
            return false;
        }
    }

    public int reportState() { return report; }

    public int getBoundPort() {
        synchronized (lock) {
            return serverSocket != null ? serverSocket.getLocalPort() : -1;
        }
    }

    public void start() {
        synchronized (lock) {
            if (started) return;
            started = true;
            writer = new Timer(true);
        }
        Thread t = new Thread(new Runnable() {
            public void run() { serve(); }
        }, "carplay-companion-srv");
        t.setDaemon(true);
        t.start();
    }

    /** "Save a bug report" pressed. Never blocks. */
    public void requestReport() {
        if (report == REPORT_BUSY) return;
        setReport(REPORT_BUSY);
        send("report", new Runnable() {
            public void run() { setReport(REPORT_FAILED); }
        });
    }

    private void send(final String line, final Runnable onError) {
        try {
            writer.schedule(new TimerTask() {
                public void run() {
                    try {
                        OutputStream out;
                        synchronized (lock) {
                            if (client == null) throw new IOException("companion not running");
                            out = client.getOutputStream();
                        }
                        out.write((line + "\n").getBytes("UTF-8"));
                        out.flush();
                    } catch (Throwable t) {
                        Log.w(TAG, line + ": " + t);
                        onError.run();
                    }
                }
            }, 0L);
        } catch (Throwable t) {
            Log.w(TAG, line + ": " + t);
            onError.run();
        }
    }

    private void setReport(int state) {
        report = state;
        try {
            onChange.run();
        } catch (Throwable t) { /* the menu may be gone */ }
    }

    private void serve() {
        ServerSocket server = bind();
        Log.i(TAG, "listening on " + HOST + ":" + server.getLocalPort());
        while (true) {
            Socket s = null;
            try {
                s = server.accept();
                s.setTcpNoDelay(true);
                synchronized (lock) { client = s; }
                Log.i(TAG, "connected");
                BufferedReader in = new BufferedReader(new InputStreamReader(s.getInputStream(), "UTF-8"));
                String line;
                while ((line = in.readLine()) != null) received(line.trim());
            } catch (Throwable t) {
                Log.w(TAG, "connection: " + t);
                pause(200L);
            }
            synchronized (lock) { client = null; }
            try { if (s != null) s.close(); } catch (IOException ignored) { }
            /* It can only answer over a connection: whatever ran is lost to the menu. */
            if (report == REPORT_BUSY) setReport(REPORT_FAILED);
        }
    }

    private ServerSocket bind() {
        boolean logged = false;
        while (true) {
            ServerSocket s = null;
            try {
                s = new ServerSocket();
                s.setReuseAddress(true);
                s.bind(new InetSocketAddress(InetAddress.getByName(HOST), port));
                synchronized (lock) { serverSocket = s; }
                return s;
            } catch (IOException e) {
                try { if (s != null) s.close(); } catch (IOException ignored) { }
                if (!logged) Log.e(TAG, "bind " + HOST + ":" + port + " failed: " + e.getMessage());
                logged = true;
                pause(BIND_RETRY_MS);
            }
        }
    }

    private void received(String line) {
        if (line.startsWith("report=")) {
            String word = line.substring("report=".length());
            Log.i(TAG, line);
            setReport("busy".equals(word) ? REPORT_BUSY
                : "saved".equals(word) ? REPORT_SAVED
                : "no_card".equals(word) ? REPORT_NO_CARD : REPORT_FAILED);
        }
    }

    private static void pause(long ms) {
        try { Thread.sleep(ms); } catch (InterruptedException ignored) { }
    }
}
