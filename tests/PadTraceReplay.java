import com.luka.carplay.input.PadGestures;
import com.luka.carplay.input.PadTrace;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.io.FileWriter;
import java.io.PrintWriter;
import java.util.ArrayList;
import java.util.List;

/**
 * Offline replay & diff harness for /tmp/carplay_pad_trace.csv captures.
 *
 * Usage:
 *   java -cp <classes>:build/touch-cursor/carplay_hook.jar PadTraceReplay <trace.csv> [--out-csv replay.csv]
 *   java -cp <classes>:build/touch-cursor/carplay_hook.jar PadTraceReplay --self-test
 */
public final class PadTraceReplay {
    static final class EmittedEvent {
        final long t;
        final String kind;
        final int count, x1, y1, x2, y2;
        final boolean pair;
        EmittedEvent(long t, String kind, int count, int x1, int y1, int x2, int y2, boolean pair) {
            this.t = t; this.kind = kind; this.count = count;
            this.x1 = x1; this.y1 = y1; this.x2 = x2; this.y2 = y2; this.pair = pair;
        }
        public String toString() {
            return kind + "@" + t + "(" + x1 + "," + y1
                + (pair ? " / " + x2 + "," + y2 + " pair" : "") + " c=" + count + ")";
        }
    }

    static final class Summary {
        int padEvents, htapEvents, knobEvents, tgtSnapshots, popupEvents;
        int strokes1f, strokes2f, magnetSamples;
        int origClicks, replayClicks, clickDiffs;
        int origTouches, replayTouches, touchDiffs;
        double maxCursorDeltaPx;
        double totalPadMm;
        final List<EmittedEvent> replayEmitted = new ArrayList<EmittedEvent>();
        final List<EmittedEvent> origEmitted = new ArrayList<EmittedEvent>();
    }

    private static int parseInt(String[] cols, int idx, int def) {
        if (idx >= cols.length || cols[idx].length() == 0) return def;
        return Integer.parseInt(cols[idx].trim());
    }

    private static long parseLong(String[] cols, int idx, long def) {
        if (idx >= cols.length || cols[idx].length() == 0) return def;
        return Long.parseLong(cols[idx].trim());
    }

    public static Summary replay(File traceFile, File outCsv) throws Exception {
        final Summary s = new Summary();
        final boolean[] pairAvail = new boolean[]{ true };
        final long[] curTime = new long[]{ 0L };

        PadGestures.Output out = new PadGestures.Output() {
            public void click(int x, int y) {
                s.replayClicks++;
                s.replayEmitted.add(new EmittedEvent(curTime[0], "CLICK", 1, x, y, 0, 0, false));
            }
            public boolean hasPairInput() { return pairAvail[0]; }
            public void touch(int count, int x, int y, int sx, int sy, boolean pair) {
                s.replayTouches++;
                s.replayEmitted.add(new EmittedEvent(curTime[0], "TOUCH", count, x, y, sx, sy, pair));
            }
        };

        PadGestures g = new PadGestures(1024, 480, 1024, false, out);
        PrintWriter csvOut = outCsv != null ? new PrintWriter(new FileWriter(outCsv)) : null;
        if (csvOut != null) {
            csvOut.println("t_ms,kind,phase,fingers,px,py,orig_x,orig_y,replay_x,replay_y,dx,dy,mw,mh");
        }

        int prevPhase = 2;
        int prevFingers = 0;
        int prevPx = -1, prevPy = -1;

        BufferedReader br = new BufferedReader(new FileReader(traceFile));
        try {
            String line;
            while ((line = br.readLine()) != null) {
                line = line.trim();
                if (line.length() == 0 || line.startsWith("#")) continue;
                String[] c = line.split(",", -1);
                String kind = c[0];
                long t = parseLong(c, 1, 0L);
                curTime[0] = t;

                if ("INIT".equals(kind)) {
                    int w = parseInt(c, 2, 1024);
                    int h = parseInt(c, 3, 480);
                    int pad = parseInt(c, 4, 1024);
                    boolean rhd = parseInt(c, 5, 0) != 0;
                    boolean cvMag = parseInt(c, 6, 1) != 0;
                    pairAvail[0] = parseInt(c, 7, 1) != 0;
                    g = new PadGestures(w, h, pad, rhd, out);
                    g.setCvMagnetEnabled(cvMag);
                } else if ("TGT".equals(kind)) {
                    s.tgtSnapshots++;
                    int count = parseInt(c, 2, 0);
                    int[] arr = new int[count * 4];
                    for (int i = 0; i < count; i++) {
                        int base = 3 + i * 4;
                        arr[i * 4]     = parseInt(c, base, 0);
                        arr[i * 4 + 1] = parseInt(c, base + 1, 0);
                        arr[i * 4 + 2] = parseInt(c, base + 2, 0);
                        arr[i * 4 + 3] = parseInt(c, base + 3, 0);
                    }
                    g.setDynamicTargets(arr, count);
                } else if ("PAD".equals(kind)) {
                    s.padEvents++;
                    int phase = parseInt(c, 2, 1);
                    int fingers = parseInt(c, 4, 0);
                    int px = parseInt(c, 5, 0);
                    int py = parseInt(c, 6, 0);
                    int dist = parseInt(c, 7, 0);
                    int angle = parseInt(c, 8, 0);
                    boolean palm = parseInt(c, 9, 0) != 0;
                    boolean consumed = parseInt(c, 10, 0) != 0;
                    boolean fg = parseInt(c, 11, 1) != 0;
                    int origX = parseInt(c, 12, 0);
                    int origY = parseInt(c, 13, 0);

                    if (!fg || consumed) {
                        g.cancel();
                        prevPhase = 2; prevFingers = 0; prevPx = -1;
                        continue;
                    }
                    if (phase == 0 && palm) {
                        g.cancel();
                        prevPhase = 2; prevFingers = 0; prevPx = -1;
                        continue;
                    }
                    if (phase == 0 || (prevPhase == 2 && phase == 1)) {
                        if (fingers >= 2) s.strokes2f++; else s.strokes1f++;
                        prevPx = px; prevPy = py;
                    } else if (phase == 1 && prevPx >= 0 && fingers == 1 && prevFingers == 1) {
                        double du = Math.hypot(px - prevPx, py - prevPy);
                        s.totalPadMm += du / 22.76;
                        prevPx = px; prevPy = py;
                    } else if (phase == 2) {
                        prevPx = -1;
                    }
                    prevPhase = phase;
                    prevFingers = fingers;

                    g.sample(phase == 2 ? 0 : fingers, px, py, dist, angle, palm, t);
                    int rx = g.x(), ry = g.y();
                    int mw = g.magnetWidth(), mh = g.magnetHeight();
                    if (mw > 0 && mh > 0) s.magnetSamples++;
                    double delta = Math.hypot(rx - origX, ry - origY);
                    if (delta > s.maxCursorDeltaPx) s.maxCursorDeltaPx = delta;
                    if (csvOut != null) {
                        csvOut.println(t + ",PAD," + phase + "," + fingers + "," + px + "," + py
                            + "," + origX + "," + origY + "," + rx + "," + ry
                            + "," + (rx - origX) + "," + (ry - origY) + "," + mw + "," + mh);
                    }
                } else if ("HTAP".equals(kind)) {
                    s.htapEvents++;
                    boolean palm = parseInt(c, 5, 0) != 0;
                    if (!palm) g.hardwareTap(t);
                } else if ("KNOB".equals(kind)) {
                    s.knobEvents++;
                    boolean pressed = parseInt(c, 2, 0) != 0;
                    int origX = parseInt(c, 4, 0);
                    int origY = parseInt(c, 5, 0);
                    if (pressed) g.knobDown(t);
                    else g.knobUp(t);
                    if (csvOut != null) {
                        csvOut.println(t + ",KNOB," + (pressed ? 1 : 0) + ",0,0,0,"
                            + origX + "," + origY + "," + g.x() + "," + g.y()
                            + "," + (g.x() - origX) + "," + (g.y() - origY) + ","
                            + g.magnetWidth() + "," + g.magnetHeight());
                    }
                } else if ("CLICK".equals(kind)) {
                    s.origClicks++;
                    s.origEmitted.add(new EmittedEvent(t, "CLICK", 1,
                        parseInt(c, 2, 0), parseInt(c, 3, 0), 0, 0, false));
                } else if ("TOUCH".equals(kind)) {
                    s.origTouches++;
                    s.origEmitted.add(new EmittedEvent(t, "TOUCH", parseInt(c, 2, 0),
                        parseInt(c, 3, 0), parseInt(c, 4, 0),
                        parseInt(c, 5, 0), parseInt(c, 6, 0), parseInt(c, 7, 0) != 0));
                } else if ("POPUP".equals(kind) || "STOCK".equals(kind)) {
                    s.popupEvents++;
                    g.cancel();
                }
            }
        } finally {
            br.close();
            if (csvOut != null) csvOut.close();
        }

        // Compare recorded CLICK and TOUCH events against replayed outputs.
        List<EmittedEvent> origClickList = new ArrayList<EmittedEvent>();
        List<EmittedEvent> repClickList = new ArrayList<EmittedEvent>();
        List<EmittedEvent> origTouchList = new ArrayList<EmittedEvent>();
        List<EmittedEvent> repTouchList = new ArrayList<EmittedEvent>();
        for (EmittedEvent e : s.origEmitted) {
            if ("CLICK".equals(e.kind)) origClickList.add(e); else origTouchList.add(e);
        }
        for (EmittedEvent e : s.replayEmitted) {
            if ("CLICK".equals(e.kind)) repClickList.add(e); else repTouchList.add(e);
        }
        int commonC = Math.min(origClickList.size(), repClickList.size());
        s.clickDiffs = Math.abs(origClickList.size() - repClickList.size());
        for (int i = 0; i < commonC; i++) {
            EmittedEvent a = origClickList.get(i), b = repClickList.get(i);
            if (a.x1 != b.x1 || a.y1 != b.y1) s.clickDiffs++;
        }
        int commonT = Math.min(origTouchList.size(), repTouchList.size());
        s.touchDiffs = Math.abs(origTouchList.size() - repTouchList.size());
        for (int i = 0; i < commonT; i++) {
            EmittedEvent a = origTouchList.get(i), b = repTouchList.get(i);
            if (a.count != b.count || a.x1 != b.x1 || a.y1 != b.y1 || a.x2 != b.x2 || a.y2 != b.y2 || a.pair != b.pair) {
                s.touchDiffs++;
            }
        }
        return s;
    }

    private static void runSelfTest() throws Exception {
        File tmp = File.createTempFile("pad-trace-selftest-", ".csv");
        File off = new File(tmp.getPath() + ".off");
        try {
            PadTrace.configureForTest(tmp.getPath(), off.getPath());
            final long[] nowRef = new long[]{ 1000L };
            final int[] lastTouchPos = new int[]{ -1, -1 };
            PadGestures g = new PadGestures(1024, 480, 1024, false, new PadGestures.Output() {
                public void click(int x, int y) {
                    PadTrace.click(nowRef[0], x, y);
                }
                public boolean hasPairInput() { return true; }
                public void touch(int count, int x, int y, int sx, int sy, boolean pair) {
                    if (count > 0 && !pair) { lastTouchPos[0] = x; lastTouchPos[1] = y; }
                    PadTrace.touch(nowRef[0], count, x, y, sx, sy, pair);
                }
            });
            PadTrace.init(1000L, 1024, 480, 1024, false, true, true);
            int[] tgts = new int[]{ 600, 240, 44, 44 };
            g.setDynamicTargets(tgts, 1);
            PadTrace.targets(1010L, tgts, 1);

            // 1-finger stroke moving cursor into CV target (600, 240) then knob push click.
            long t = 1020L;
            int px = 512, py = 512;
            nowRef[0] = t;
            g.sample(1, px, py, 0, 0, false, t);
            PadTrace.pad(t, 0, 1, 1, px, py, 0, 0, false, false, true, g.x(), g.y(), g.magnetWidth(), g.magnetHeight(), true);
            for (int step = 1; step <= 10; step++) {
                t += 16L; nowRef[0] = t;
                px = 512 + step * 18;
                g.sample(1, px, py, 0, 0, false, t);
                PadTrace.pad(t, 1, 2, 1, px, py, 0, 0, false, false, true, g.x(), g.y(), g.magnetWidth(), g.magnetHeight(), true);
            }
            t += 16L; nowRef[0] = t;
            g.knobDown(t);
            PadTrace.knob(t, true, true, g.x(), g.y(), g.magnetWidth(), g.magnetHeight());
            t += 50L; nowRef[0] = t;
            g.knobUp(t);
            PadTrace.knob(t, false, true, g.x(), g.y(), g.magnetWidth(), g.magnetHeight());
            t += 20L; nowRef[0] = t;
            g.sample(0, px, py, 0, 0, false, t);
            PadTrace.pad(t, 2, 3, 0, px, py, 0, 0, false, false, true, g.x(), g.y(), g.magnetWidth(), g.magnetHeight(), true);

            // 2-finger swipe.
            t = 1900L; nowRef[0] = t;
            g.sample(2, 500, 500, 180, 0, false, t);
            PadTrace.pad(t, 0, 1, 2, 500, 500, 180, 0, false, false, true, g.x(), g.y(), 0, 0, false);
            for (int step = 1; step <= 8; step++) {
                t += 16L; nowRef[0] = t;
                g.sample(2, 500 + step * 25, 500, 180, 0, false, t);
                PadTrace.pad(t, 1, 2, 2, 500 + step * 25, 500, 180, 0, false, false, true, g.x(), g.y(), 0, 0, false);
            }
            t += 16L; nowRef[0] = t;
            g.sample(0, 700, 500, 180, 0, false, t);
            PadTrace.pad(t, 2, 3, 0, 700, 500, 180, 0, false, false, true, g.x(), g.y(), 0, 0, false);
            PadTrace.close();

            Summary s = replay(tmp, null);
            if (s.padEvents != 22) throw new AssertionError("expected 22 PAD events, got " + s.padEvents);
            if (s.clickDiffs != 0 || s.touchDiffs != 0)
                throw new AssertionError("output mismatch clickDiffs=" + s.clickDiffs + " touchDiffs=" + s.touchDiffs);
            if (s.maxCursorDeltaPx > 0.001)
                throw new AssertionError("expected exact replay cursor match, maxDelta=" + s.maxCursorDeltaPx);
            if (s.origTouches < 4 || s.origTouches != s.replayTouches)
                throw new AssertionError("touch mismatch orig=" + s.origTouches + " replay=" + s.replayTouches);
            if (s.magnetSamples == 0)
                throw new AssertionError("expected CV magnet capture samples > 0");
            System.out.println("PadTraceReplay self-test: PASS (22 PAD, exact 0-diff replay of "
                + s.replayTouches + " touches incl. knob click at " + lastTouchPos[0] + "," + lastTouchPos[1]
                + ", magnetSamples=" + s.magnetSamples + ", maxDeltaPx=" + s.maxCursorDeltaPx + ")");
        } finally {
            PadTrace.close();
            tmp.delete();
            new File(tmp.getPath() + ".prev").delete();
        }
    }

    public static void main(String[] args) throws Exception {
        if (args.length == 0 || "--self-test".equals(args[0])) {
            runSelfTest();
            return;
        }
        File trace = new File(args[0]);
        File outCsv = null;
        for (int i = 1; i + 1 < args.length; i++) {
            if ("--out-csv".equals(args[i])) outCsv = new File(args[i + 1]);
        }
        Summary s = replay(trace, outCsv);
        System.out.printf(
            "PadTraceReplay: %s%n"
            + "  PAD events : %d (1-finger strokes=%d, 2-finger strokes=%d, total pad travel=%.1f mm)%n"
            + "  HTAP/KNOB  : htap=%d knob=%d popups=%d cv_target_snapshots=%d magnet_samples=%d%n"
            + "  Clicks     : orig=%d replay=%d diffs=%d%n"
            + "  Touches    : orig=%d replay=%d diffs=%d%n"
            + "  Max delta  : %.2f px (recorded vs replayed cursor)%n",
            trace.getPath(), s.padEvents, s.strokes1f, s.strokes2f, s.totalPadMm,
            s.htapEvents, s.knobEvents, s.popupEvents, s.tgtSnapshots, s.magnetSamples,
            s.origClicks, s.replayClicks, s.clickDiffs,
            s.origTouches, s.replayTouches, s.touchDiffs, s.maxCursorDeltaPx);
        int show = Math.min(20, s.replayEmitted.size());
        for (int i = 0; i < show; i++) {
            System.out.println("  emitted[" + i + "]: " + s.replayEmitted.get(i));
        }
    }
}
