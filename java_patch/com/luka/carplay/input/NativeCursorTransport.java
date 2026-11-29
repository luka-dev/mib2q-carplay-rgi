package com.luka.carplay.input;

import com.luka.carplay.bus.CarplayBus;

/**
 * CarplayBus transport for the native C QNX Screen 60 Hz cursor overlay
 * (hook/touch_cursor/cursor_overlay.c).  Java 1.4 / Foundation 1.1 compatible.
 */
final class NativeCursorTransport implements CarplayBus.Listener {
    static final int FLAG_VISIBLE = 0x01;
    static final int FLAG_PRESSED = 0x02;
    static final int FLAG_MOVING  = 0x04;
    /** Keepalive period while visible (must stay well under CURSOR_WATCHDOG_MS = 4000 ms). */
    private static final long KEEPALIVE_MS = 2000L;

    private static final NativeCursorTransport INSTANCE = new NativeCursorTransport();
    private static boolean installed;

    private volatile boolean ready;
    private int readyGeneration;
    private final byte[] stateBuf = new byte[10];
    private static final byte[] HIDE_BUF = new byte[10];

    private boolean desiredVisible;
    private boolean lastSentVisible;
    private int lastFlags, lastX, lastY, lastAlpha;
    private long lastSendMs;

    static synchronized NativeCursorTransport get() {
        if (!installed) {
            CarplayBus bus = CarplayBus.getInstance();
            bus.on(CarplayBus.EVT_CURSOR_READY, INSTANCE);
            installed = true;
        }
        return INSTANCE;
    }

    public void onFrame(int type, int flags, byte[] p, int len) {
        if (p == null || (flags & CarplayBus.FLAG_BINARY) == 0) return;
        if (type == CarplayBus.EVT_CURSOR_READY && len >= 1) {
            int gen = CarplayBus.getInstance().getConnectionGeneration();
            synchronized (this) {
                ready = (p[0] != 0);
                readyGeneration = gen;
                /* Any ready transition or sticky replay invalidates native-side cached visibility
                 * without dropping desiredVisible, so the next show()/renew() resyncs cleanly. */
                lastSentVisible = false;
                lastSendMs = 0L;
            }
        }
    }

    synchronized boolean available() {
        CarplayBus bus = CarplayBus.getInstance();
        return ready && bus.isConnected() && readyGeneration == bus.getConnectionGeneration();
    }

    synchronized boolean show(int x, int y, boolean moving, boolean pressed, float opacity, long now) {
        if (!available()) {
            desiredVisible = false;
            lastSentVisible = false;
            return false;
        }
        int flags = FLAG_VISIBLE;
        if (pressed) flags |= FLAG_PRESSED;
        if (moving)  flags |= FLAG_MOVING;
        int alpha = (int)(opacity * 255.0F + 0.5F);
        if (alpha < 0) alpha = 0;
        else if (alpha > 255) alpha = 255;

        if (desiredVisible && lastSentVisible && flags == lastFlags && x == lastX && y == lastY
                && alpha == lastAlpha) {
            return true;
        }
        byte[] p = stateBuf;
        p[0] = (byte)flags;
        put16(p, 1, x);
        put16(p, 3, y);
        p[5] = (byte)alpha;
        p[6] = 0; p[7] = 0; p[8] = 0; p[9] = 0;
        if (!CarplayBus.getInstance().sendBinary(CarplayBus.CMD_CURSOR_STATE, p)) {
            lastSentVisible = false;
            return false;
        }
        desiredVisible = true;
        lastSentVisible = true;
        lastFlags = flags; lastX = x; lastY = y; lastAlpha = alpha;
        lastSendMs = now;
        return true;
    }

    /** Refreshes the native 4 s watchdog (or resyncs after a sticky READY replay) while visible. */
    synchronized boolean renew(long now) {
        if (!desiredVisible) return true;
        if (!available()) {
            desiredVisible = false;
            lastSentVisible = false;
            return false;
        }
        if (lastSentVisible && now >= lastSendMs && (now - lastSendMs) < KEEPALIVE_MS) return true;
        if (!CarplayBus.getInstance().sendBinary(CarplayBus.CMD_CURSOR_STATE, stateBuf)) {
            lastSentVisible = false;
            return false;
        }
        lastSentVisible = true;
        lastSendMs = now;
        return true;
    }

    synchronized void hide() {
        if (!desiredVisible && !lastSentVisible) return;
        desiredVisible = false;
        lastSentVisible = false;
        lastSendMs = 0L;
        if (CarplayBus.getInstance().isConnected()) {
            CarplayBus.getInstance().sendBinary(CarplayBus.CMD_CURSOR_STATE, HIDE_BUF);
        }
    }

    private static void put16(byte[] p, int i, int v) {
        p[i] = (byte)v;
        p[i + 1] = (byte)(v >>> 8);
    }
}
