/*
 * CarplayBus — bidirectional localhost link to the C hook (libcarplay_hook.so).
 *
 * Topology: Java is the long-lived TCP SERVER on 127.0.0.1:19810; the hook is the
 * client and (re)connects once per CarPlay session.  This half both RECEIVES hook
 * events (EVT_*) and SENDS commands (CMD_*, e.g. the altScreen CMD_ALT_* path).
 *
 * Wire frame (matches hook/framework/bus.c, all multi-byte big-endian):
 *   [u32 MAGIC][u32 seq][u16 type][u8 flags][u8 reserved][u32 len][payload]
 *
 * Java 1.4 / Foundation 1.1: no generics/autoboxing/enhanced-for.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.bus;

import com.luka.carplay.framework.Log;

import java.io.DataInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;

public final class CarplayBus {

    private static final String TAG = "Bus";

    public static final String HOST = "127.0.0.1";
    public static final int    PORT = 19810;
    public static final int    MAGIC = 0x43504842;   /* "CPHB" */
    public static final int    HEADER_SIZE = 16;
    public static final int    MAX_PAYLOAD = 128 * 1024;
    public static final int    MAX_TYPES = 0x0128;

    /* flags */
    public static final int FLAG_STICKY = 0x01;
    public static final int FLAG_BINARY = 0x02;
    public static final int FLAG_REPLAY = 0x04;

    /* events hook -> Java */
    public static final int EVT_HELLO       = 0x0001;
    public static final int EVT_SYNC_BEGIN  = 0x0002;
    public static final int EVT_SYNC_END    = 0x0003;
    public static final int EVT_COVERART    = 0x0010;
    public static final int EVT_RGD_UPDATE  = 0x0020;
    public static final int EVT_TEL_LISTS   = 0x0040;   /* sticky text: r.* recents, f.* favorites */
    public static final int EVT_TEL_COMM    = 0x0041;   /* sticky text: signal, registration, airplane, carrier */
    public static final int EVT_PINCH_READY = 0x0042;   /* sticky binary: [u32 BE token] */
    public static final int EVT_CURSOR_READY   = 0x0043; /* sticky binary: [u8 0=off 1=ready] */
    /* 0x0044 reserved (formerly EVT_CURSOR_TARGETS). */
    public static final int EVT_TEL_CALLS      = 0x0045; /* sticky text: c.n / c.<i>.{id,num,name,st,dir} */
    public static final int EVT_VEHICLE_STATUS_SUB = 0x0046; /* sticky binary: [u8 want_mask] */
    public static final int EVT_APPLINKS_CATALOG   = 0x0047; /* sticky text: state, n, a.<i> */
    public static final int EVT_APPLINKS_ICON      = 0x0048; /* text: bundle, hash, path */
    public static final int EVT_AUDIO_FORMAT       = 0x0049; /* sticky binary: [u8 fmt 0=none 1=2.0 2=5.1 3=5.1.2] */
    public static final int EVT_DESTINATION        = 0x004A; /* non-sticky text: uid, name, lat, lon */

    /* commands Java -> hook (mirror bus_protocol.h) */
    public static final int CMD_SYNC_REQ       = 0x0100;   /* replay all sticky state       */
    public static final int CMD_ALT_ZOOM       = 0x0110;   /* [i8 signed MapScale step]     */
    public static final int CMD_ALT_ZONE       = 0x0111;   /* [u8 0=full/1=sport/2=classic][u16 LE durationMs] */
    public static final int CMD_ALT_ZONE_ACK   = 0x0112;   /* hook->Java [u8 mode][i32 LE status]       */
    public static final int CMD_ALT_RGI        = 0x0116;   /* [u8 0=off 1=on] confirmed RGI presentation */
    public static final int CMD_TEL            = 0x0117;   /* [u8 action][u8 on]: 1 = mute, 2 = hold */
    public static final int CMD_VEHICLE        = 0x0118;   /* LE [u8 ver=1][u8 valid][u16 speed cm/s][u8 gear][u16 range km][i16 temp 0.1C][u8 warn][u32 ms] */
    public static final int CMD_UPMIX          = 0x0119;   /* [u8 level 0 off..4 aggressive], MMI CarPlay settings "UpMix" */
    public static final int CMD_SPATIAL        = 0x011A;   /* [u8 enable 0=off 1=on], MMI "Spatial Audio" */
    public static final int CMD_ALT_CFG        = 0x011B;   /* [u8 altscreen 0/1][u8 url_mode 0/1][u8 layout 0..2][u8 map_view 0/1][u8 scale 0..2] */
    public static final int CMD_PINCH_INPUT    = 0x011C;   /* binary: [u32 BE tok][u8 op][4*u16 LE] */
    public static final int CMD_CURSOR_STATE   = 0x011D;   /* binary: [u8 flags][u16 LE x][u16 LE y][u8 alpha][4B rsvd=0] */
    public static final int CMD_AUDIO_CFG      = 0x011E;   /* binary: [u8 h20 0/1][u8 h51 0/1][u8 hbm512 0/1][s8 c20 r20 c51 r51 c512 r512 dB][u8 cm51][u8 cm512] */
    public static final int CMD_APPLINKS_REFRESH = 0x011F; /* [u8 1] or ASCII bundleID */
    public static final int CMD_AUDIO_TYPE_ACK   = 0x0120; /* [u8 audioType] responseUpdateMainAudioType ACK */

    public interface Listener {
        void onFrame(int type, int flags, byte[] payload, int len);
    }

    private static final CarplayBus INSTANCE = new CarplayBus();
    public static CarplayBus getInstance() { return INSTANCE; }
    private CarplayBus() { this(PORT); }
    /* Package-local endpoint override keeps host lifecycle tests off the HU port. */
    CarplayBus(int port) { this.port = port; }
    private final int port;

    private final Object lock = new Object();
    private final Object writeLock = new Object();
    /* Serialize callbacks across reader incarnations without blocking accept
     * or holding the connection lock while calling a module. */
    private final Object dispatchLock = new Object();
    private final Listener[] listeners = new Listener[MAX_TYPES];
    /* Last sticky frame of a type nobody listened to yet: the hook replays its sticky
     * state once per connection, and on a connected-phone cold boot that can come
     * before a late listener registers (GatedPhoneService wraps the stock phone
     * service long after the bus is up), so on() hands it over.  [flags, payload].
     * Valid only for the connection it came on (a new hook = a new session). */
    private final Object[][] unheard = new Object[MAX_TYPES][];
    /* unheard[] entries from injectLocal(): they belong to no hook connection. */
    private final boolean[] unheardLocal = new boolean[MAX_TYPES];
    /* Latest payload for server-to-hook sticky commands (CMD_UPMIX, CMD_SPATIAL,
     * CMD_ALT_CFG): replayed automatically to every new hook connection in acceptOne
     * so libcarplay_hook.so never reads /tmp/carplay_settings. */
    private final byte[][] stickyOutbound = new byte[MAX_TYPES][];
    private static final int WRITE_QUEUE_CAPACITY = 32;

    private volatile boolean running = false;
    private volatile int lifecycleGeneration;
    private int retiringListeners = 0;
    private Thread ioThread;
    private Thread writerThread;
    private ServerSocket serverSocket;
    private Socket sock;
    private InputStream in;
    private OutputStream out;
    private int txSeq = 1;
    private int connectionGeneration;

    private static final class PendingWrite {
        byte[] packet;
        int generation;
        int type;
    }
    private final PendingWrite[] writeQueue = new PendingWrite[WRITE_QUEUE_CAPACITY];
    private int writeHead;
    private int writeTail;
    private int writeCount;

    /* ---- lifecycle ---- */
    public void start() {
        synchronized (lock) {
            if (running) return;
            final int lifecycle = ++lifecycleGeneration;
            running = true;
            ioThread = new Thread(new Runnable() { public void run() { ioLoop(lifecycle); } }, "carplay-bus");
            ioThread.setDaemon(true);
            ioThread.start();
        }
        Log.i(TAG, "started (server " + HOST + ":" + port + ")");
    }

    public void stop() {
        Thread t, r, w;
        DetachedConnection oldConn;
        ServerSocket oldServer;
        synchronized (lock) {
            running = false;
            ++lifecycleGeneration;
            oldConn = detachConnectionLocked("stop");
            oldServer = serverSocket; serverSocket = null;
            if (oldServer != null) retiringListeners++;
            lock.notifyAll();                 /* wake the reader thread out of its wait() */
            synchronized (writeLock) { clearWriteQueueLocked(); writeLock.notifyAll(); }
            t = ioThread; ioThread = null;
            r = readerThread; readerThread = null;
            w = writerThread; writerThread = null;
        }
        if (oldServer != null) {
            try {
                oldServer.close();
            } catch (IOException e) {
            } finally {
                synchronized (lock) {
                    retiringListeners--;
                    lock.notifyAll();
                }
            }
        }
        closeDetached(oldConn);
        joinOther(t); joinOther(r); joinOther(w);
    }

    private static void joinOther(Thread t) {
        if (t != null && t != Thread.currentThread()) {
            try { t.join(1000); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
        }
    }

    private boolean isCurrentRun(int lifecycle) {
        return running && lifecycleGeneration == lifecycle;
    }

    private Thread readerThread;   /* dedicated reader — decoupled from accept (see ioLoop) */

    public boolean isConnected() {
        synchronized (lock) { return sock != null; }
    }

    public int getConnectionGeneration() {
        synchronized (lock) { return connectionGeneration; }
    }

    /** Generation of the connection whose frame is currently being dispatched on
     *  the listener callback (or current connectionGeneration outside dispatch). */
    public int getDispatchGeneration() {
        int g = dispatchGeneration;
        return g > 0 ? g : getConnectionGeneration();
    }

    private volatile int dispatchGeneration;

    /* ---- listeners ---- */
    public void on(final int type, final Listener l) {
        if (type < 0 || type >= MAX_TYPES) return;
        final Object[] held;
        synchronized (lock) { listeners[type] = l; held = l != null ? unheard[type] : null; }
        if (held == null) return;
        /* Deliver on our own thread under dispatchLock: callers register while holding
         * their own monitor (CoverArt.start), which a listener running on the reader
         * thread may need, so on() itself must never wait for dispatchLock.  A live
         * frame of this type dispatched first clears unheard[type] and wins. */
        Thread t = new Thread(new Runnable() {
            public void run() {
                synchronized (dispatchLock) {
                    int heldGen;
                    synchronized (lock) {
                        if (unheard[type] != held || listeners[type] != l) return;
                        unheard[type] = null;
                        heldGen = ((Integer) held[2]).intValue();
                    }
                    byte[] payload = (byte[]) held[1];
                    dispatchGeneration = heldGen;
                    try { l.onFrame(type, ((Integer) held[0]).intValue(), payload, payload.length); }
                    catch (Throwable e) { Log.w(TAG, "listener 0x" + Integer.toHexString(type) + " threw: " + e); }
                    finally { dispatchGeneration = 0; }
                }
            }
        }, "carplay-bus-late-" + Integer.toHexString(type));
        t.setDaemon(true);
        t.start();
    }
    public void off(int type) {
        if (type < 0 || type >= MAX_TYPES) return;
        synchronized (lock) { listeners[type] = null; }
    }

    private static boolean isProtectedStateCommand(int type, byte[] payload, int off, int len) {
        if (type == CMD_CURSOR_STATE) return len >= 1 && (payload[off] & 0x01) == 0; /* HIDE */
        return type == CMD_ALT_ZONE || type == CMD_ALT_RGI || type == CMD_ALT_CFG
            || type == CMD_UPMIX || type == CMD_SPATIAL || type == CMD_AUDIO_CFG
            || type == CMD_TEL;
    }

    /** Purge queued CMD_PINCH_INPUT frames from the current connection whose 4-byte
     *  HID token no longer matches activeToken so obsolete gestures cannot starve a
     *  replacement phone on the same socket. */
    public void dropStalePinchInputs(int generation, int activeToken) {
        if (generation == 0) return;
        synchronized (writeLock) {
            int kept = 0;
            for (int i = 0; i < writeCount; i++) {
                int idx = (writeHead + i) % WRITE_QUEUE_CAPACITY;
                PendingWrite p = writeQueue[idx];
                writeQueue[idx] = null;
                if (p != null && p.generation == generation && p.type == CMD_PINCH_INPUT
                        && p.packet.length == HEADER_SIZE + 13) {
                    int tok = getBE32(p.packet, HEADER_SIZE);
                    if (tok != activeToken) continue;
                }
                writeQueue[(writeHead + kept) % WRITE_QUEUE_CAPACITY] = p;
                kept++;
            }
            writeCount = kept;
            writeTail = (writeHead + kept) % WRITE_QUEUE_CAPACITY;
        }
    }

    /* Called only on a full ring under writeLock. A move without its press
     * is ignored by pinch.c. Prefer losing a keepalive, obsolete-token pinch,
     * intermediate position, or replaceable traffic over breaking a gesture or
     * dropping one-shot state commands (cursor HIDE, ALT_ZONE, ALT_RGI).
     * Audio ACKs still take highest precedence. */
    private int evictionIndex(int type, byte[] payload, int len) {
        int move = -1, replaceable = -1, protectedState = -1, press = -1, pressEdge = -1, edge = -1;
        int previousMove = -1, superseded = -1, stalePinch = -1;
        int incoming = type == CMD_PINCH_INPUT && len == 13 ? payload[4] : -1;
        int incomingToken = incoming >= 0 ? getBE32(payload, 0) : 0;
        boolean incomingProtected = isProtectedStateCommand(type, payload, 0, len);
        for (int i = 0; i < writeCount; i++) {
            PendingWrite p = writeQueue[(writeHead + i) % WRITE_QUEUE_CAPACITY];
            if (p == null) return i;
            if (p.type == CMD_AUDIO_TYPE_ACK) continue;
            if (p.type != CMD_PINCH_INPUT || p.packet.length != HEADER_SIZE + 13) {
                if (isProtectedStateCommand(p.type, p.packet, HEADER_SIZE, p.packet.length - HEADER_SIZE)) {
                    if (protectedState < 0) protectedState = i;
                } else if (replaceable < 0) {
                    replaceable = i;
                }
                continue;
            }
            if (incoming >= 0 && getBE32(p.packet, HEADER_SIZE) != incomingToken) {
                if (stalePinch < 0) stalePinch = i;
                continue;
            }
            int op = p.packet[HEADER_SIZE + 4];
            if (op == 3) return i;  // redundant heartbeat
            if (op == 2) {
                if (move < 0) move = i;
                if (superseded < 0) superseded = previousMove;
                previousMove = i;
            } else {
                previousMove = -1;
                if (edge < 0) edge = i;
                if (op == 1 && pressEdge < 0) pressEdge = i;
                press = op == 1 ? i : -1;
            }
        }
        if (stalePinch >= 0) return stalePinch;
        if (incoming == 3) return -1; // keep the last real position
        if (superseded >= 0) return superseded;
        if (incoming == 2 && previousMove >= 0) return previousMove;
        if (replaceable >= 0) return replaceable;
        if (move >= 0 && (incoming == 0 || type == CMD_AUDIO_TYPE_ACK || incomingProtected)) return move;
        // Only gesture boundaries, protected state commands and ACKs remain.
        if (incoming == 0) return press;
        // Never let protected state evict an orphan lift for an already-delivered press.
        if (incomingProtected) return pressEdge;
        if (type == CMD_AUDIO_TYPE_ACK) {
            if (edge >= 0) return edge;
            if (protectedState >= 0) return protectedState;
            return 0;
        }
        return -1;
    }

    /* caller holds lock (and verified running && out != null) */
    private boolean enqueueLocked(int type, int flags, byte[] payload, int len, int generation) {
        byte[] packet = new byte[HEADER_SIZE + len];
        putBE32(packet, 0, MAGIC);
        putBE16(packet, 8, type);
        packet[10] = (byte) flags;
        packet[11] = 0;
        putBE32(packet, 12, len);
        if (len > 0) System.arraycopy(payload, 0, packet, HEADER_SIZE, len);

        synchronized (writeLock) {
            /* Coalesce queued visible CMD_CURSOR_STATE frames (latest-wins): never let
             * stale cursor positions pile up behind socket I/O and add pointer lag!
             * Never overwrite a HIDE frame (flags == 0) or non-cursor commands. */
            if (type == CMD_CURSOR_STATE && len >= 1 && (payload[0] & 0x01) != 0 && writeCount > 0) {
                int lastIdx = (writeTail - 1 + WRITE_QUEUE_CAPACITY) % WRITE_QUEUE_CAPACITY;
                PendingWrite prev = writeQueue[lastIdx];
                if (prev != null && prev.type == CMD_CURSOR_STATE
                        && prev.generation == generation
                        && prev.packet.length > HEADER_SIZE
                        && (prev.packet[HEADER_SIZE] & 0x01) != 0) {
                    putBE32(packet, 4, txSeq++);
                    prev.packet = packet;
                    writeLock.notifyAll();
                    return true;
                }
            }
            PendingWrite pending = new PendingWrite();
            putBE32(packet, 4, txSeq++);
            if (writeCount == WRITE_QUEUE_CAPACITY) {
                int evictPos = evictionIndex(type, payload, len);
                if (evictPos < 0) return false;
                int evictIdx = (writeHead + evictPos) % WRITE_QUEUE_CAPACITY;
                PendingWrite dropped = writeQueue[evictIdx];
                for (int i = evictPos; i > 0; i--) {
                    int dst = (writeHead + i) % WRITE_QUEUE_CAPACITY;
                    int src = (writeHead + i - 1) % WRITE_QUEUE_CAPACITY;
                    writeQueue[dst] = writeQueue[src];
                }
                writeQueue[writeHead] = null;
                writeHead = (writeHead + 1) % WRITE_QUEUE_CAPACITY;
                writeCount--;
                Log.w(TAG, "writer queue full; dropped oldest type=0x"
                    + Integer.toHexString(dropped == null ? -1 : dropped.type));
            }
            pending.packet = packet;
            pending.generation = generation;
            pending.type = type;
            writeQueue[writeTail] = pending;
            writeTail = (writeTail + 1) % WRITE_QUEUE_CAPACITY;
            writeCount++;
            writeLock.notifyAll();
            return true;
        }
    }

    /* ---- writer (Java -> hook) ---- */
    public boolean send(int type, int flags, byte[] payload, int len) {
        if (type < 0 || type >= MAX_TYPES || flags < 0 || flags > 255) return false;
        if (len < 0 || len > MAX_PAYLOAD) return false;
        if (len > 0 && (payload == null || len > payload.length)) return false;

        /* Never perform a socket write on a stock HMI/BAP callback.  The sole
         * writer owns blocking I/O; connection generations discard commands
         * queued for a preempted hook instance. */
        synchronized (lock) {
            if (!running || out == null) {
                Log.w(TAG, "send dropped (no connection) type=0x" + Integer.toHexString(type));
                return false;
            }
            return enqueueLocked(type, flags, payload, len, connectionGeneration);
        }
    }

    /** Record the latest binary command payload for replay on every hook connect,
     *  and send it immediately when a hook is already connected. */
    public boolean sendStickyBinary(int type, byte[] payload) {
        int len = payload == null ? 0 : payload.length;
        if (type < 0 || type >= MAX_TYPES || len < 0 || len > MAX_PAYLOAD) return false;
        byte[] copy = new byte[len];
        if (len > 0) System.arraycopy(payload, 0, copy, 0, len);
        synchronized (lock) {
            stickyOutbound[type] = copy;
            if (!running || out == null) return false;
            return enqueueLocked(type, FLAG_BINARY | FLAG_STICKY, copy, len, connectionGeneration);
        }
    }

    private void writerLoop(int lifecycle) {
        while (true) {
            PendingWrite pending;
            synchronized (writeLock) {
                while (isCurrentRun(lifecycle) && writeCount == 0) {
                    try { writeLock.wait(); } catch (InterruptedException e) { }
                }
                if (!isCurrentRun(lifecycle)) return;
                pending = writeQueue[writeHead];
                writeQueue[writeHead] = null;
                writeHead = (writeHead + 1) % WRITE_QUEUE_CAPACITY;
                writeCount--;
            }
            OutputStream ownedOut;
            synchronized (lock) {
                if (!isCurrentRun(lifecycle) || pending == null ||
                    pending.generation != connectionGeneration || out == null)
                    continue;
                ownedOut = out;
            }
            try {
                ownedOut.write(pending.packet);
                ownedOut.flush();
            } catch (IOException e) {
                Log.w(TAG, "writer failed type=0x" + Integer.toHexString(pending.type)
                    + ": " + e.getMessage());
                DetachedConnection oldConn = null;
                synchronized (lock) {
                    if (out == ownedOut) oldConn = detachConnectionLocked("writer error");
                }
                closeDetached(oldConn);
            }
        }
    }

    private void clearWriteQueueLocked() {
        for (int i = 0; i < WRITE_QUEUE_CAPACITY; i++) writeQueue[i] = null;
        writeHead = writeTail = writeCount = 0;
    }

    private void clearWriteQueue() {
        synchronized (writeLock) { clearWriteQueueLocked(); }
    }

    public boolean sendBinary(int type, byte[] payload) {
        return send(type, FLAG_BINARY, payload, payload == null ? 0 : payload.length);
    }

    /** A subscription belongs only to the hook that requested it. Check and
     *  enqueue under the same lock so a replacement cannot inherit the reply. */
    public boolean sendBinaryForGeneration(int generation, int type, byte[] payload) {
        synchronized (lock) {
            if (generation == 0 || generation != connectionGeneration || !running || out == null) return false;
            return sendBinary(type, payload);
        }
    }

    /* ---- text payload parser (hook -> Java "key:type:val\n" frames) ---- */
    public static class Data {
        private static final int MAX = 1024;
        private String[] keys = new String[MAX];
        private String[] vals = new String[MAX];
        private int count = 0;
        private boolean overflow;

        void put(String key, String value) {
            if (count < MAX) { keys[count] = key; vals[count] = value; count++; }
            else overflow = true;
        }

        public String str(String key, String def) {
            for (int i = 0; i < count; i++) if (key.equals(keys[i])) return vals[i];
            return def;
        }
        public String str(String key) { return str(key, null); }

        public int num(String key, int def) {
            String v = str(key, null);
            if (v == null) return def;
            try { return Integer.parseInt(v.trim()); } catch (Exception e) { return def; }
        }
        public long num64(String key, long def) {
            String v = str(key, null);
            if (v == null) return def;
            try { return Long.parseLong(v.trim()); } catch (Exception e) { return def; }
        }
        public boolean bool(String key, boolean def) {
            String v = str(key, null);
            if (v == null) return def;
            v = v.trim();
            if ("true".equals(v) || "1".equals(v)) return true;
            if ("false".equals(v) || "0".equals(v)) return false;
            return def;
        }
        public int[] intList(String key) {
            String v = str(key, null);
            if (v == null || v.length() == 0) return null;
            int commas = 0;
            for (int i = 0; i < v.length(); i++) if (v.charAt(i) == ',') commas++;
            int[] out = new int[commas + 1];
            int start = 0, idx = 0;
            for (int i = 0; i <= v.length(); i++) {
                if (i == v.length() || v.charAt(i) == ',') {
                    int parsed;
                    try { parsed = Integer.parseInt(v.substring(start, i).trim()); }
                    catch (NumberFormatException e) { parsed = 0; }
                    out[idx++] = parsed;
                    start = i + 1;
                }
            }
            return out;
        }
        public boolean has(String key) {
            for (int i = 0; i < count; i++) if (key.equals(keys[i])) return true;
            return false;
        }
        public int size() { return count; }
        public boolean overflowed() { return overflow; }
    }

    public static Data parseText(byte[] buf, int len) {
        Data d = new Data();
        if (buf == null || len <= 0 || len > buf.length) return d;
        String content;
        try { content = new String(buf, 0, len, "UTF-8"); }
        catch (Exception e) { content = new String(buf, 0, len); }
        int pos = 0;
        while (pos < content.length()) {
            int eol = content.indexOf('\n', pos);
            if (eol < 0) eol = content.length();
            String line = content.substring(pos, eol);
            pos = eol + 1;
            if (line.length() == 0 || line.charAt(0) == '@') continue;
            int c1 = line.indexOf(':');
            if (c1 < 0) continue;
            int c2 = line.indexOf(':', c1 + 1);
            String key = line.substring(0, c1);
            String val = (c2 >= 0 && c2 + 1 <= line.length()) ? line.substring(c2 + 1) : "";
            d.put(key, val);
        }
        if (d.overflowed()) Log.w(TAG, "text frame truncated at " + Data.MAX + " keys");
        return d;
    }

    /* ---- io loop ----
     * ioThread does ACCEPT ONLY.  A dedicated reader thread (started here) owns readFully(), so a
     * blocked read on a dead / half-open peer can NEVER stop us accepting the next (live) connection:
     * the new connect preempts the stale one (acceptOne closes the old socket → the reader's readFully
     * throws → it switches to the new socket).  This makes the bus un-wedgeable no matter how many
     * hook instances connect and die — no reboot needed to recover a stuck connection. */
    private void ioLoop(final int lifecycle) {
        if (!openServerSocket(lifecycle)) {
            Log.e(TAG, "bind failed; bus disabled");
            synchronized (lock) {
                if (lifecycleGeneration == lifecycle) running = false;
            }
            return;
        }
        synchronized (lock) {
            if (!isCurrentRun(lifecycle)) return;
            writerThread = new Thread(new Runnable() { public void run() { writerLoop(lifecycle); } }, "carplay-bus-writer");
            writerThread.setDaemon(true);
            writerThread.start();
            readerThread = new Thread(new Runnable() { public void run() { readerLoop(lifecycle); } }, "carplay-bus-reader");
            readerThread.setDaemon(true);
            readerThread.start();
        }
        while (isCurrentRun(lifecycle)) {
            if (!acceptOne(lifecycle)) { if (isCurrentRun(lifecycle)) sleep(200); }
        }
    }

    private boolean openServerSocket(int lifecycle) {
        /* Bind and publication share the lifecycle lock: an obsolete binder
         * must not briefly occupy the port and make the replacement fail.
         * Also wait for any retiring stop() listener close before binding. */
        ServerSocket failed = null;
        try {
            synchronized (lock) {
                while (isCurrentRun(lifecycle) && retiringListeners > 0) {
                    try { lock.wait(); } catch (InterruptedException e) { /* recheck */ }
                }
                if (!isCurrentRun(lifecycle)) return false;
                ServerSocket ss = null;
                try {
                    ss = new ServerSocket();
                    ss.setReuseAddress(true);
                    ss.bind(new InetSocketAddress(InetAddress.getByName(HOST), port));
                    serverSocket = ss;
                    return true;
                } catch (IOException e) {
                    failed = ss;
                    Log.e(TAG, "bind " + HOST + ":" + port + " failed: " + e.getMessage());
                    return false;
                }
            }
        } finally {
            if (failed != null) try { failed.close(); } catch (IOException closeError) { }
        }
    }

    private boolean acceptOne(int lifecycle) {
        ServerSocket ss;
        synchronized (lock) { ss = isCurrentRun(lifecycle) ? serverSocket : null; }
        if (ss == null) return false;
        Socket s = null;
        try {
            s = ss.accept();
            s.setTcpNoDelay(true);
            /* KEEPALIVE — the proven-working old impl set this and it regressed out (defence in depth;
             * the preempt below is the primary un-wedge mechanism). */
            s.setKeepAlive(true);
            InputStream iin = s.getInputStream();
            OutputStream oout = s.getOutputStream();
            DetachedConnection oldConn = null;
            boolean installed;
            synchronized (lock) {
                installed = isCurrentRun(lifecycle) && serverSocket == ss;
                if (installed) {
                    /* A NEW connection PREEMPTS the current one: closing the old socket makes the reader's
                     * blocked readFully() throw → it drops the stale/dead peer and picks up this live one.
                     * Multiple hook instances or a half-open peer can therefore never wedge the bus. */
                    if (sock != null) oldConn = detachConnectionLocked("preempted by new connection");
                    sock = s; in = iin; out = oout;
                    connectionGeneration++;
                    clearWriteQueue();
                    for (int t = 0; t < MAX_TYPES; t++) {
                        byte[] sticky = stickyOutbound[t];
                        if (sticky != null) {
                            enqueueLocked(t, FLAG_BINARY | FLAG_STICKY | FLAG_REPLAY,
                                sticky, sticky.length, connectionGeneration);
                        }
                    }
                    lock.notifyAll();               /* wake the reader onto the new socket */
                }
            }
            if (!installed) {
                try { s.close(); } catch (IOException closeError) { }
                return false;
            }
            closeDetached(oldConn);
            Log.i(TAG, "hook connected");
            return true;
        } catch (IOException e) {
            if (s != null) try { s.close(); } catch (IOException closeError) { }
            if (isCurrentRun(lifecycle)) Log.w(TAG, "accept failed: " + e.getMessage());
            return false;
        }
    }

    /* Own thread: read the CURRENT socket; on break/preempt, wait for acceptOne to install the next. */
    private void readerLoop(int lifecycle) {
        byte[] hdr = new byte[HEADER_SIZE];
        while (isCurrentRun(lifecycle)) {
            DataInputStream din;
            Socket owned;
            synchronized (lock) {
                while (isCurrentRun(lifecycle) && (in == null || sock == null)) {
                    try { lock.wait(); } catch (InterruptedException e) { /* re-check predicate */ }
                }
                if (!isCurrentRun(lifecycle)) return;
                din = new DataInputStream(in);
                owned = sock;
            }
            while (isCurrentRun(lifecycle)) {
                try {
                    din.readFully(hdr);
                    if (getBE32(hdr, 0) != MAGIC) { Log.w(TAG, "bad magic"); break; }
                    int type  = getBE16(hdr, 8);
                    int flags = hdr[10] & 0xFF;
                    int len   = getBE32(hdr, 12);
                    if (len < 0 || len > MAX_PAYLOAD) { Log.w(TAG, "bad len " + len); break; }
                    byte[] payload = (len > 0) ? new byte[len] : new byte[0];
                    if (len > 0) din.readFully(payload);
                    if (!dispatch(lifecycle, owned, type, flags, payload, len)) break;
                } catch (IOException e) {
                    if (running) Log.i(TAG, "reader closed: " + e.getMessage());
                    break;
                } catch (Throwable t) {
                    Log.w(TAG, "reader error: " + t);
                    break;
                }
            }
            /* Only tear down if we still own the socket — if acceptOne preempted us, `sock` is already
             * the new one and must stay open for the next iteration. */
            DetachedConnection oldConn = null;
            synchronized (lock) { if (sock == owned) oldConn = detachConnectionLocked("reader exit"); }
            closeDetached(oldConn);
        }
    }

    private boolean dispatch(int lifecycle, Socket owned, int type, int flags, byte[] payload, int len) {
        synchronized (dispatchLock) {
            Listener l;
            int gen;
            synchronized (lock) {
                if (!isCurrentRun(lifecycle) || sock != owned) return false;
                if (type < 0 || type >= MAX_TYPES) return true;
                gen = connectionGeneration;
                l = listeners[type];
                if (l != null) unheard[type] = null;                   /* newer than a held one */
                else if ((flags & FLAG_STICKY) != 0)
                    unheard[type] = new Object[] { new Integer(flags), payload, new Integer(gen) };
                if (l != null || (flags & FLAG_STICKY) != 0) unheardLocal[type] = false;
            }
            if (l != null) {
                dispatchGeneration = gen;
                try { l.onFrame(type, flags, payload, len); }
                catch (Throwable t) { Log.w(TAG, "listener 0x" + Integer.toHexString(type) + " threw: " + t); }
                finally { dispatchGeneration = 0; }
            }
            return true;
        }
    }

    /** Deliver a frame made inside the HMI (Android Auto has no hook on this bus) like one from
     *  the hook: serialized with them, and a sticky one waits for a late listener.
     *  Returns true when a listener got it. */
    public boolean injectLocal(int type, int flags, byte[] payload) {
        if (type < 0 || type >= MAX_TYPES || payload == null) return false;
        synchronized (dispatchLock) {
            Listener l;
            synchronized (lock) {
                l = listeners[type];
                unheard[type] = l == null && (flags & FLAG_STICKY) != 0
                    ? new Object[] { new Integer(flags), payload, new Integer(connectionGeneration) }
                    : null;
                unheardLocal[type] = unheard[type] != null;
            }
            if (l == null) return false;
            try { l.onFrame(type, flags, payload, payload.length); }
            catch (Throwable t) { Log.w(TAG, "listener 0x" + Integer.toHexString(type) + " threw: " + t); }
            return true;
        }
    }

    /** Forget a sticky injectLocal() frame no listener took. */
    public void dropLocal(int type) {
        if (type < 0 || type >= MAX_TYPES) return;
        synchronized (lock) {
            if (!unheardLocal[type]) return;
            unheard[type] = null;
            unheardLocal[type] = false;
        }
    }

    private static final class DetachedConnection {
        final InputStream in;
        final OutputStream out;
        final Socket sock;
        DetachedConnection(InputStream in, OutputStream out, Socket sock) {
            this.in = in; this.out = out; this.sock = sock;
        }
    }

    /* caller holds lock */
    private DetachedConnection detachConnectionLocked(String why) {
        if (sock != null) Log.i(TAG, "closing connection (" + why + ")");
        for (int i = 0; i < MAX_TYPES; i++)
            if (!unheardLocal[i]) unheard[i] = null;   /* that hook's state is gone */
        InputStream oldIn = in; in = null;
        OutputStream oldOut = out; out = null;
        Socket oldSock = sock; sock = null;
        if (oldIn == null && oldOut == null && oldSock == null) return null;
        return new DetachedConnection(oldIn, oldOut, oldSock);
    }

    private static void closeDetached(DetachedConnection d) {
        if (d == null) return;
        if (d.in   != null) { try { d.in.close();   } catch (IOException e) {} }
        if (d.out  != null) { try { d.out.close();  } catch (IOException e) {} }
        if (d.sock != null) { try { d.sock.close(); } catch (IOException e) {} }
    }

    /* ---- byte helpers ---- */
    private static void putBE32(byte[] b, int o, int v) {
        b[o] = (byte)(v >>> 24); b[o+1] = (byte)(v >>> 16); b[o+2] = (byte)(v >>> 8); b[o+3] = (byte) v;
    }
    private static void putBE16(byte[] b, int o, int v) {
        b[o] = (byte)(v >>> 8); b[o+1] = (byte) v;
    }
    private static int getBE32(byte[] b, int o) {
        return ((b[o] & 0xFF) << 24) | ((b[o+1] & 0xFF) << 16) | ((b[o+2] & 0xFF) << 8) | (b[o+3] & 0xFF);
    }
    private static int getBE16(byte[] b, int o) {
        return ((b[o] & 0xFF) << 8) | (b[o+1] & 0xFF);
    }
    private static void sleep(long ms) { try { Thread.sleep(ms); } catch (InterruptedException e) {} }
}
