package com.luka.carplay.input;

import com.luka.carplay.framework.Log;
import java.io.BufferedOutputStream;
import java.io.File;
import java.io.FileOutputStream;

/**
 * Lightweight circular CSV flight recorder for the Audi B9 MMI touchpad and
 * Touch-Cursor pipeline (/tmp/carplay_pad_trace.csv).
 *
 * Captures raw TouchEvent coordinates, finger counts, distance/angle/palm,
 * knob presses, CV magnet target snapshots, and emitted CarPlay clicks/touches
 * on one monotonic clock so live drives can be replayed offline through
 * PadGestures (tests/PadTraceReplay.java) and plotted (tools/plot_pad_trace.py).
 *
 * Zero disk I/O while finger is moving (4 KB RAM buffer in /tmp shmem);
 * flushes on finger lift, click, knob press/release, popup, or teardown.
 * Rotates to .prev at 512 KB (max 1 MB RAM total).
 * Create /tmp/carplay_pad_trace.off to disable recording at runtime.
 *
 * Java 1.4 / Foundation 1.1 compatible.
 */
public final class PadTrace {
    private static final String TAG = "PadTrace";
    private static final String DEFAULT_PATH = "/tmp/carplay_pad_trace.csv";
    private static final String DISABLE_FLAG = "/tmp/carplay_pad_trace.off";
    private static final long MAX_BYTES = 512L * 1024L;
    private static final int BUF_SIZE = 4096;

    private static String tracePath = DEFAULT_PATH;
    private static String disableFlagPath = DISABLE_FLAG;
    private static BufferedOutputStream out;
    private static long writtenBytes;
    private static boolean disabledChecked;
    private static boolean disabled;
    private static final StringBuffer line = new StringBuffer(256);

    private PadTrace() {}

    /** Test seam to redirect trace output to a temporary file. */
    public static synchronized void configureForTest(String path, String offFlag) {
        close();
        tracePath = path != null ? path : DEFAULT_PATH;
        disableFlagPath = offFlag != null ? offFlag : DISABLE_FLAG;
        disabledChecked = false;
        disabled = false;
    }

    private static boolean ensureOpen() {
        if (!disabledChecked) {
            disabledChecked = true;
            try {
                disabled = disableFlagPath != null && new File(disableFlagPath).exists();
            } catch (Throwable t) {
                disabled = false;
            }
        }
        if (disabled) return false;
        if (out != null) {
            if (writtenBytes < MAX_BYTES) return true;
            rotate();
        }
        try {
            File f = new File(tracePath);
            if (f.exists() && f.length() >= MAX_BYTES) {
                rotateFile(f);
            }
            boolean fresh = !f.exists() || f.length() == 0L;
            out = new BufferedOutputStream(new FileOutputStream(f, true), BUF_SIZE);
            writtenBytes = f.exists() ? f.length() : 0L;
            if (fresh) {
                writeRaw("# v1 pad_trace\n", true);
            }
            return true;
        } catch (Throwable t) {
            out = null;
            disabled = true;
            Log.w(TAG, "cannot open " + tracePath + ": " + t);
            return false;
        }
    }

    private static void rotate() {
        close();
        try {
            rotateFile(new File(tracePath));
        } catch (Throwable ignored) {}
    }

    private static void rotateFile(File f) {
        File prev = new File(tracePath + ".prev");
        if (prev.exists()) prev.delete();
        if (!f.renameTo(prev)) f.delete();
        writtenBytes = 0L;
    }

    private static void writeRaw(String s, boolean flush) {
        if (out == null) return;
        try {
            byte[] b = s.getBytes("ISO-8859-1");
            out.write(b);
            writtenBytes += b.length;
            if (flush) out.flush();
        } catch (Throwable t) {
            close();
        }
    }

    public static synchronized void close() {
        if (out != null) {
            try { out.flush(); } catch (Throwable ignored) {}
            try { out.close(); } catch (Throwable ignored) {}
            out = null;
        }
    }

    public static synchronized void init(long t, int w, int h, int pad, boolean rhd,
                                         boolean cvMagnet, boolean pairInput) {
        disabledChecked = false;
        if (!ensureOpen()) return;
        line.setLength(0);
        line.append("INIT,").append(t)
            .append(',').append(w).append(',').append(h).append(',').append(pad)
            .append(',').append(rhd ? 1 : 0)
            .append(',').append(cvMagnet ? 1 : 0)
            .append(',').append(pairInput ? 1 : 0)
            .append('\n');
        writeRaw(line.toString(), true);
    }

    public static synchronized void targets(long t, int[] targets, int count) {
        if (!ensureOpen()) return;
        line.setLength(0);
        line.append("TGT,").append(t).append(',').append(count);
        for (int i = 0; i < count; i++) {
            int o = i * 4;
            line.append(',').append(targets[o])
                .append(',').append(targets[o + 1])
                .append(',').append(targets[o + 2])
                .append(',').append(targets[o + 3]);
        }
        line.append('\n');
        writeRaw(line.toString(), false);
    }

    public static synchronized void pad(long t, int phase, int id, int fingers,
                                        int px, int py, int dist, int angle,
                                        boolean palm, boolean consumed, boolean fg,
                                        int cx, int cy, int mw, int mh, boolean vis) {
        if (!ensureOpen()) return;
        line.setLength(0);
        line.append("PAD,").append(t)
            .append(',').append(phase)
            .append(',').append(id)
            .append(',').append(fingers)
            .append(',').append(px)
            .append(',').append(py)
            .append(',').append(dist)
            .append(',').append(angle)
            .append(',').append(palm ? 1 : 0)
            .append(',').append(consumed ? 1 : 0)
            .append(',').append(fg ? 1 : 0)
            .append(',').append(cx)
            .append(',').append(cy)
            .append(',').append(mw)
            .append(',').append(mh)
            .append(',').append(vis ? 1 : 0)
            .append('\n');
        writeRaw(line.toString(), phase != 1);
    }

    public static synchronized void hardwareTap(long t, int id, int px, int py,
                                                boolean palm, boolean woke, int cx, int cy) {
        if (!ensureOpen()) return;
        line.setLength(0);
        line.append("HTAP,").append(t)
            .append(',').append(id)
            .append(',').append(px).append(',').append(py)
            .append(',').append(palm ? 1 : 0)
            .append(',').append(woke ? 1 : 0)
            .append(',').append(cx).append(',').append(cy)
            .append('\n');
        writeRaw(line.toString(), true);
    }

    public static synchronized void knob(long t, boolean pressed, boolean consumed,
                                         int cx, int cy, int mw, int mh) {
        if (!ensureOpen()) return;
        line.setLength(0);
        line.append("KNOB,").append(t)
            .append(',').append(pressed ? 1 : 0)
            .append(',').append(consumed ? 1 : 0)
            .append(',').append(cx).append(',').append(cy)
            .append(',').append(mw).append(',').append(mh)
            .append('\n');
        writeRaw(line.toString(), true);
    }

    public static synchronized void click(long t, int x, int y) {
        if (!ensureOpen()) return;
        line.setLength(0);
        line.append("CLICK,").append(t).append(',').append(x).append(',').append(y).append('\n');
        writeRaw(line.toString(), true);
    }

    public static synchronized void touch(long t, int count, int x1, int y1,
                                          int x2, int y2, boolean pair) {
        if (!ensureOpen()) return;
        line.setLength(0);
        line.append("TOUCH,").append(t)
            .append(',').append(count)
            .append(',').append(x1).append(',').append(y1)
            .append(',').append(x2).append(',').append(y2)
            .append(',').append(pair ? 1 : 0)
            .append('\n');
        writeRaw(line.toString(), count == 0);
    }

    public static synchronized void popup(long t, String kind) {
        if (!ensureOpen()) return;
        line.setLength(0);
        line.append("POPUP,").append(t).append(',').append(kind != null ? kind : "").append('\n');
        writeRaw(line.toString(), true);
    }

    public static synchronized void stockInput(long t) {
        if (!ensureOpen()) return;
        line.setLength(0);
        line.append("STOCK,").append(t).append('\n');
        writeRaw(line.toString(), true);
    }
}
