package com.luka.carplay.input;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.framework.Log;

/** Only two-contact frames use this endpoint. One-contact taps and swipes use Audi's DSI. */
final class PinchTransport implements CarplayBus.Listener {
    private static final int READY = 0x0042;
    private static final int INPUT = 0x011c;
    private static final PinchTransport INSTANCE = new PinchTransport();
    private static boolean installed;
    private int token, readyGeneration;
    private int gestureToken;
    private byte[] heartbeat;
    private boolean missingReadyLogged, sentSinceTick, contactActive, suppressedUntilRelease;

    static synchronized PinchTransport get() {
        if (!installed) {
            /* Do NOT register on EVT_HELLO: CarplayBus has a single listener slot per frame type,
             * and AltScreenModule owns EVT_HELLO. pinch.c publishes sticky PINCH_READY=0 on every
             * fresh hook init, so onFrame(READY) always sees token changes on hook restart. */
            CarplayBus.getInstance().on(READY, INSTANCE);
            installed = true;
        }
        return INSTANCE;
    }

    public synchronized void onFrame(int type, int flags, byte[] p, int len) {
        if (len == 4 && p != null && p.length >= 4 && (flags & CarplayBus.FLAG_BINARY) != 0) {
            int generation = CarplayBus.getInstance().getDispatchGeneration();
            int next = (p[0] & 255) << 24 | (p[1] & 255) << 16 | (p[2] & 255) << 8 | p[3] & 255;
            if (next != token || generation != readyGeneration) {
                /* Do not synthesize a fresh press on a replacement phone from a
                 * physical two-finger gesture that was already in flight (even if
                 * its initial press failed to enqueue). */
                if (contactActive || heartbeat != null) suppressedUntilRelease = true;
                readyGeneration = generation;
                token = next;
                gestureToken = 0;
                heartbeat = null;
                sentSinceTick = false;
                CarplayBus.getInstance().dropStalePinchInputs(generation, next);
                Log.i("CursorPad", "Pinch HID ready token=0x" + Integer.toHexString(next));
            }
        }
    }

    synchronized boolean available() {
        CarplayBus bus = CarplayBus.getInstance();
        return token != 0 && bus.isConnected() && readyGeneration == bus.getConnectionGeneration();
    }

    private boolean send(byte[] payload) {
        return CarplayBus.getInstance().sendBinaryForGeneration(readyGeneration, INPUT, payload);
    }

    synchronized void touch(int count, int x, int y, int bx, int by) {
        if (count == 0) { release(); return; }
        contactActive = true;
        if (suppressedUntilRelease) return;
        boolean begin = heartbeat == null;
        if (begin) gestureToken = token;
        if (gestureToken == 0 || token != gestureToken) {
            if (!missingReadyLogged) Log.w("CursorPad", "Pinch selected without a current HID token");
            missingReadyLogged = true;
            return;
        }
        missingReadyLogged = false;
        byte[] p = new byte[13];
        p[0] = (byte)(gestureToken >>> 24); p[1] = (byte)(gestureToken >>> 16);
        p[2] = (byte)(gestureToken >>> 8); p[3] = (byte)gestureToken;
        p[4] = (byte)(begin ? 1 : 2);
        put16(p,5,x); put16(p,7,y); put16(p,9,bx); put16(p,11,by);
        if (send(p)) {
            if (begin) Log.i("CursorPad", "Two-contact press queued for registered HID");
            p[4] = 3;
            heartbeat = p;
            sentSinceTick = true;
        }
    }
    private static void put16(byte[] p,int i,int n) {
        p[i] = (byte)n; p[i+1] = (byte)(n >>> 8);
    }
    synchronized void renew() {
        if (!sentSinceTick && heartbeat != null && gestureToken == token)
            send(heartbeat);
        sentSinceTick = false;
    }
    synchronized void release() {
        if (heartbeat != null) {
            heartbeat[4] = 0;
            send(heartbeat);
        }
        heartbeat = null; gestureToken = 0; sentSinceTick = false; contactActive = false; suppressedUntilRelease = false;
    }
}
