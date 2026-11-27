package com.luka.carplay.input;

import com.luka.carplay.bus.CarplayBus;

/**
 * CarplayBus transport for the native C QNX Screen 60 Hz cursor overlay
 * (hook/touch_cursor/cursor_overlay.c) and Tier 2 CV UI-element targets
 * (hook/touch_cursor/cursor_magnet.c).  Java 1.4 / Foundation 1.1 compatible.
 */
final class NativeCursorTransport implements CarplayBus.Listener {
    static final int FLAG_VISIBLE = 0x01;
    static final int FLAG_PRESSED = 0x02;
    static final int FLAG_MOVING  = 0x04;
    static final int FLAG_MORPHED = 0x08;
    static final int FLAG_RHD     = 0x10;

    private static final int MAX_TARGETS = 24;
    private static final NativeCursorTransport INSTANCE = new NativeCursorTransport();
    private static boolean installed;

    private volatile boolean ready;
    private final Object targetsLock = new Object();
    private final int[] latestTargets = new int[MAX_TARGETS * 4];
    private final int[] syncScratch = new int[MAX_TARGETS * 4];
    private final byte[] stateBuf = new byte[10];
    private static final byte[] HIDE_BUF = new byte[10];
    private int latestTargetCount;
    private int targetsSeq;
    private boolean rightHandDrive;

    private boolean lastSentVisible;
    private int lastFlags, lastX, lastY, lastAlpha, lastMw, lastMh;

    void setRightHandDrive(boolean rhd) { rightHandDrive = rhd; }

    /** Locally invalidate cached CV targets on hide/teardown so stale targets cannot leak. */
    void clearTargets() {
        synchronized (targetsLock) {
            latestTargetCount = 0;
            targetsSeq++;
        }
    }

    static synchronized NativeCursorTransport get() {
        if (!installed) {
            CarplayBus bus = CarplayBus.getInstance();
            bus.on(CarplayBus.EVT_CURSOR_READY, INSTANCE);
            bus.on(CarplayBus.EVT_CURSOR_TARGETS, INSTANCE);
            installed = true;
        }
        return INSTANCE;
    }

    public void onFrame(int type, int flags, byte[] p, int len) {
        if (p == null || (flags & CarplayBus.FLAG_BINARY) == 0) return;
        if (type == CarplayBus.EVT_CURSOR_READY) {
            if (len >= 1) ready = (p[0] != 0);
        } else if (type == CarplayBus.EVT_CURSOR_TARGETS) {
            if (len < 2) return;
            int count = p[0] & 0xFF;
            if (count > MAX_TARGETS) count = MAX_TARGETS;
            int avail = (len - 2) / 8;
            if (count > avail) count = avail;
            synchronized (targetsLock) {
                for (int i = 0; i < count; i++) {
                    int off = 2 + i * 8;
                    int dst = i * 4;
                    latestTargets[dst]     = le16(p, off);
                    latestTargets[dst + 1] = le16(p, off + 2);
                    latestTargets[dst + 2] = le16(p, off + 4);
                    latestTargets[dst + 3] = le16(p, off + 6);
                }
                latestTargetCount = count;
                targetsSeq++;
            }
            com.luka.carplay.framework.Log.d("CursorPad", "EVT_CURSOR_TARGETS count=" + count);
        }
    }

    boolean available() {
        return ready && CarplayBus.getInstance().isConnected();
    }

    /** Copies latest CV targets into PadGestures if the sequence changed (zero allocation). */
    int syncTargets(PadGestures gestures, int lastSeq) {
        return syncTargets(gestures, lastSeq, -1L);
    }

    int syncTargets(PadGestures gestures, int lastSeq, long nowMs) {
        int curSeq;
        int count;
        synchronized (targetsLock) {
            curSeq = targetsSeq;
            if (curSeq == lastSeq) return lastSeq;
            count = latestTargetCount;
            if (count > 0) System.arraycopy(latestTargets, 0, syncScratch, 0, count * 4);
        }
        gestures.setDynamicTargets(syncScratch, count);
        if (nowMs >= 0L) PadTrace.targets(nowMs, syncScratch, count);
        return curSeq;
    }

    boolean show(int x, int y, boolean moving, boolean pressed, float opacity, int morphW, int morphH) {
        if (!available()) return false;
        int flags = FLAG_VISIBLE;
        if (pressed) flags |= FLAG_PRESSED;
        if (moving)  flags |= FLAG_MOVING;
        if (rightHandDrive) flags |= FLAG_RHD;
        int mw = 0, mh = 0;
        if (morphW >= 32 && morphH >= 32) {
            flags |= FLAG_MORPHED;
            mw = morphW; mh = morphH;
        }
        int alpha = (int)(opacity * 255.0F + 0.5F);
        if (alpha < 0) alpha = 0;
        else if (alpha > 255) alpha = 255;

        if (lastSentVisible && flags == lastFlags && x == lastX && y == lastY
                && alpha == lastAlpha && mw == lastMw && mh == lastMh) {
            return true;
        }
        byte[] p = stateBuf;
        p[0] = (byte)flags;
        put16(p, 1, x);
        put16(p, 3, y);
        p[5] = (byte)alpha;
        put16(p, 6, mw);
        put16(p, 8, mh);
        if (!CarplayBus.getInstance().sendBinary(CarplayBus.CMD_CURSOR_STATE, p)) {
            lastSentVisible = false;
            return false;
        }
        lastSentVisible = true;
        lastFlags = flags; lastX = x; lastY = y;
        lastAlpha = alpha; lastMw = mw; lastMh = mh;
        return true;
    }

    void hide() {
        if (!lastSentVisible) return;
        lastSentVisible = false;
        if (CarplayBus.getInstance().isConnected()) {
            CarplayBus.getInstance().sendBinary(CarplayBus.CMD_CURSOR_STATE, HIDE_BUF);
        }
    }

    private static void put16(byte[] p, int i, int v) {
        p[i] = (byte)v;
        p[i + 1] = (byte)(v >>> 8);
    }

    private static int le16(byte[] p, int i) {
        return (p[i] & 0xFF) | ((p[i + 1] & 0xFF) << 8);
    }
}
