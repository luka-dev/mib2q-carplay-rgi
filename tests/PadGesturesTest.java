import com.luka.carplay.input.PadGestures;
import java.util.ArrayList;
import java.util.Random;

public final class PadGesturesTest implements PadGestures.Output {
    final ArrayList<int[]> events = new ArrayList<int[]>();
    final PadGestures pad = new PadGestures(1024, 480, 1024, false, this);
    int previous;
    boolean pairAvailable = true;

    public boolean hasPairInput() { return pairAvailable; }

    public void touch(int count, int x, int y, int bx, int by, boolean pair) {
        check(x >= 0 && x < 1024 && y >= 0 && y < 480, "outside video");
        if (pair) check(bx >= 0 && bx < 1024 && by >= 0 && by < 480, "second contact outside video");
        check(count == 0 ? previous != 0 && pair == (previous == 2)
            : previous == 0 || count == previous, "contact lifecycle");
        previous = count;
        events.add(new int[]{count, x, y, bx, by});
    }

    public void click(int x, int y) {
        touch(1, x, y, 0, 0, false);
        touch(0, x, y, 0, 0, false);
    }

    static void check(boolean value, String label) { if (!value) throw new AssertionError(label); }

    void sample(int count, int x, int y, int distance, long t) {
        pad.sample(count, x, y, distance, 0, false, t);
    }

    int span(int i) {
        int[] e = events.get(i);
        int dx = e[3] - e[1], dy = e[4] - e[2];
        return (int)Math.round(Math.sqrt(dx * dx + dy * dy));
    }

    void test() {
        /* 1. Wake-only tap: touching down, micro-jittering inside deadzone, lifting,
         *    and hardwareTap MUST NEVER click and MUST NEVER move the cursor. */
        int x0 = pad.x(), y0 = pad.y();
        sample(1, 400, 400, 0, 10);
        sample(1, 405, 404, 0, 26); /* 6.4 units < 12 deadzone */
        sample(0, 405, 404, 0, 90);
        check(events.isEmpty(), "capacitive tap must not click");
        check(pad.x() == x0 && pad.y() == y0, "wake tap drifted cursor");
        check(pad.hardwareTap(100), "hardwareTap wakes cursor");
        check(events.isEmpty() && pad.x() == x0 && pad.y() == y0, "hardwareTap clicked or moved");

        /* 2. Physical rotary knob push = click, plus click-and-drag. */
        check(pad.knobDown(), "knobDown starts single contact");
        check(pad.knobHeld() && events.size() == 1 && events.get(0)[0] == 1
            && events.get(0)[1] == x0 && events.get(0)[2] == y0, "knobDown touch down");
        /* Drag while knob is held. */
        sample(1, 300, 300, 0, 200);
        sample(1, 320, 300, 0, 216); /* exit deadzone */
        sample(1, 370, 310, 0, 232);
        sample(1, 420, 320, 0, 248);
        check(events.size() >= 2 && events.get(events.size() - 1)[0] == 1
            && events.get(events.size() - 1)[1] > x0, "knob click-and-drag moved contact");
        /* Lifting finger while knob still held must NOT lift contact. */
        sample(0, 420, 320, 0, 264);
        check(previous == 1 && pad.knobHeld(), "finger lift ended knob drag prematurely");
        check(pad.knobUp(), "knobUp releases contact");
        check(previous == 0 && !pad.knobHeld(), "knobUp stuck");
        events.clear();

        /* 3. Audi B9 45 mm ballistics: slow precision (~0.25x = ~1:1 mm on screen);
         *    fast flick accelerates cleanly across the display without being twitchy. */
        PadGesturesTest slowT = new PadGesturesTest();
        slowT.sample(1, 200, 200, 0, 0);
        slowT.sample(1, 220, 200, 0, 100); /* exit deadzone (14 u) */
        int px = 220;
        long ts = 100;
        for (int i = 0; i < 10; i++) { /* 100 pad units over 1.0 s = 100 u/s (slow) */
            px += 10; ts += 100;
            slowT.sample(1, px, 200, 0, ts);
        }
        int slowTravel = slowT.pad.rawX() - 512;
        check(slowTravel >= 18 && slowTravel <= 34, "slow precision gain out of range: " + slowTravel);

        PadGesturesTest fastT = new PadGesturesTest();
        fastT.sample(1, 100, 200, 0, 0);
        fastT.sample(1, 120, 200, 0, 16); /* exit deadzone */
        px = 120; ts = 16;
        for (int i = 0; i < 8; i++) { /* 480 pad units in 128 ms = 3750 u/s (fast flick) */
            px += 60; ts += 16;
            fastT.sample(1, px, 200, 0, ts);
        }
        int fastTravel = fastT.pad.rawX() - 512;
        check(fastTravel > 360, "fast flick did not accelerate enough: " + fastTravel);

        /* 4. 2-finger Swipe/Scroll sends 1-contact (count=1) drag from safe interior
         *    at SWIPE_GAIN=2.2 so CarPlay flips Home pages and scrolls lists natively! */
        sample(2, 300, 300, 70, 700);
        check(events.isEmpty(), "2-finger touch-down must wait for swipe vs pinch intent");
        /* Small wobble inside SWIPE_ENGAGE_PAD (18) stays undecided */
        sample(2, 308, 300, 75, 716);
        check(events.isEmpty(), "2-finger micro-wobble committed prematurely");
        /* Fingers move right together by 100 pad units (wobble 70->78 < 28 hysteresis) -> 1-contact swipe! */
        sample(2, 330, 300, 78, 732);
        sample(2, 400, 300, 76, 748);
        check(events.size() >= 2 && events.get(0)[0] == 1 && events.get(events.size() - 1)[0] == 1,
            "2-finger swipe must emit single-contact drag");
        int swipeDist = events.get(events.size() - 1)[1] - events.get(0)[1];
        check(swipeDist >= 200, "2-finger swipe gain too weak: " + swipeDist);
        sample(0, 400, 300, 0, 764);
        check(previous == 0, "2-finger swipe did not lift cleanly");
        events.clear();

        /* 5. 2-finger Pinch engages 2-contact PinchTransport ONLY when spread exceeds
         *    hysteresis (28) AND dominates center movement (> 1.25x). */
        sample(2, 300, 300, 70, 800);
        check(events.isEmpty(), "pinch start waited for intent");
        sample(2, 300, 300, 100, 832); /* deltaDist=30 >= 28 -> commits P2_PINCH, span=160 */
        int spanAtEngage = span(events.size() - 1);
        check(events.size() == 1 && events.get(0)[0] == 2 && spanAtEngage == 160,
            "pinch jumped on hysteresis threshold: " + spanAtEngage);
        sample(2, 300, 300, 150, 848); /* 1.5x spread -> nonlinear expand */
        int spanZoomed = span(events.size() - 1);
        check(spanZoomed > 250, "pinch did not expand nonlinearly: " + spanZoomed);

        /* 6. Vertical orientation + angle wrap continuity without slot swap. */
        pad.sample(2, 300, 300, 100, 60, false, 864);
        int[] vertical = events.get(events.size() - 1);
        check(vertical[1] == vertical[3] && Math.abs(vertical[2] - vertical[4]) == 160, "vertical pair");
        pad.sample(2, 300, 300, 100, 119, false, 880);
        int[] before = events.get(events.size() - 1);
        pad.sample(2, 300, 300, 100, 0, false, 896);
        int[] after = events.get(events.size() - 1);
        check(Math.abs(before[1] - after[1]) <= 2 && Math.abs(before[2] - after[2]) <= 6,
            "slots swapped on angle wrap");

        /* 7. Edge-safe clamping preserves full span near top/left edge (no false zoom). */
        sample(2, 0, 0, 100, 912);
        int edgeSpan = span(events.size() - 1);
        check(edgeSpan == 160, "span collapsed at screen edge: " + edgeSpan);
        for (int[] e : events) check(e[0] == 2, "spurious lift during 2-finger pinch");

        /* 8. Trailing finger release never clicks. */
        int size = events.size();
        sample(1, 100, 305, 0, 928);
        sample(0, 100, 305, 0, 944);
        pad.hardwareTap(950);
        check(events.size() == size + 1 && events.get(size)[0] == 0, "trailing finger clicked");
        events.clear();

        /* 9. Missing initial separation + palm rejection + fallback DSI drag. */
        sample(2, 300, 300, 0, 1000); check(events.isEmpty(), "unlocated pair pressed");
        sample(2, 300, 300, 70, 1016); /* establishes baseDist=70 */
        sample(2, 300, 300, 100, 1024); /* commits P2_PINCH */
        sample(2, 315, 300, 0, 1032);   /* missing distance holds existing geometry */
        check(events.size() == 2 && span(1) == span(0), "missing span lost held geometry");
        pad.cancel(); sample(0, 0, 0, 0, 1048);
        check(previous == 0, "cancellation left contacts down");
        events.clear();

        pad.sample(1, 100, 100, 0, 0, true, 1100);
        sample(1, 160, 100, 0, 1116);
        sample(0, 160, 100, 0, 1132);
        check(events.isEmpty(), "palm generated contact");

        pairAvailable = false;
        sample(2, 300, 300, 80, 1200);
        sample(2, 325, 300, 80, 1216);
        pairAvailable = true;
        sample(2, 330, 300, 140, 1232);
        sample(0, 0, 0, 0, 1248);
        check(events.size() == 4 && events.get(0)[0] == 1 && events.get(2)[0] == 1 && previous == 0,
            "missing-device DSI drag switched devices midgesture");

        /* 10. 30,000-sample fuzz test with random knobDown/knobUp/cancel. */
        Random r = new Random(1316);
        for (int i = 0; i < 30000; i++) {
            pad.sample(r.nextInt(4), r.nextInt(1100) - 20, r.nextInt(1100) - 20,
                r.nextInt(1200), r.nextInt(241) - 120, r.nextInt(37) == 0, 2000L + i * 16L);
            if (i % 53 == 0) pad.knobDown();
            if (i % 53 == 11) pad.knobUp();
            if (i % 71 == 0) pad.cancel();
        }
        pad.knobUp();
        sample(0, 0, 0, 0, 600000L);
        check(previous == 0 && !pad.knobHeld(), "stuck contact after fuzz");
    }

    static void testMagnetism(boolean right) {
        PadGesturesTest t = new PadGesturesTest();
        PadGestures p = new PadGestures(1024, 480, 1024, right, t);
        /* Move smoothly toward Dock Icon 1 (LHD cx=52, RHD cx=971, cy=166),
         * re-centering finger on pad like a real user when approaching pad edge. */
        int dir = right ? 1 : -1;
        int dockX = right ? 1023 - 52 : 52;
        long now = 0;
        for (int stroke = 0; stroke < 3; stroke++) {
            int curPx = right ? 200 : 824;
            int curPy = 512;
            p.sample(1, curPx, curPy, 0, 0, false, now);
            now += 40;
            curPx += dir * 15;
            p.sample(1, curPx, curPy, 0, 0, false, now); /* exit deadzone */
            for (int step = 0; step < 30; step++) {
                int remX = dockX - p.rawX();
                int remY = 166 - p.rawY();
                if (Math.abs(remX) <= 10 && Math.abs(remY) <= 10) break;
                int stepX = Math.max(-20, Math.min(20, remX));
                int stepY = Math.max(-14, Math.min(14, remY));
                curPx = Math.max(0, Math.min(1023, curPx + stepX));
                curPy = Math.max(0, Math.min(1023, curPy + stepY));
                now += 80; /* slow speed -> magnetism active */
                p.sample(1, curPx, curPy, 0, 0, false, now);
            }
            now += 40;
            p.sample(0, curPx, curPy, 0, 0, false, now);
            now += 40;
            if (Math.abs(dockX - p.rawX()) <= 12 && Math.abs(166 - p.rawY()) <= 12) break;
        }
        check(p.magnetActive() && p.magnetWidth() >= 58, "dock magnet did not engage (right=" + right + ")");
        int mx = p.x(), my = p.y();
        check(Math.abs(mx - dockX) <= Math.abs(p.rawX() - dockX), "dock magnet did not pull X closer");
        check(Math.abs(my - 166) <= Math.abs(p.rawY() - 166), "dock magnet did not pull Y closer");

        /* Physical knob click lands on exact magnetized coordinate. */
        check(p.knobDown() && p.knobUp(), "dock knob click");
        check(t.events.get(0)[1] == mx && t.events.get(0)[2] == my, "knob click drifted from magnet");

        /* Dynamic CV target magnetism (Tier 2): ON by default (toggleable OFF in MMI settings),
         * strictly inside-only, plus Directional Breakaway & Auto-Escape on reversal. */
        PadGesturesTest t2 = new PadGesturesTest();
        PadGestures p2 = new PadGestures(1024, 480, 1024, false, t2);
        check(p2.isCvMagnetEnabled(), "Tier 2 CV magnetism must be ON by default");
        p2.setDynamicTargets(new int[]{524, 246, 40, 24}, 1);
        check(p2.magnetActive(), "Tier 2 dynamic target did not engage by default");
        check(p2.x() > 512 && p2.x() <= 524 && p2.y() > 240 && p2.y() <= 246, "Tier 2 pull wrong");
        check(p2.magnetWidth() == 86 && p2.magnetHeight() == 54, "Tier 2 morph dimensions wrong");

        /* Strictly inside-only: target 5px outside cursor (cx=560, hw=40 -> left edge 520 > 512) must NOT pull. */
        p2.setDynamicTargets(new int[]{560, 240, 40, 24}, 1);
        check(!p2.magnetActive(), "Tier 2 pulled from outside target bounds");

        /* Directional Breakaway: moving AWAY from center (524, 246) -> zero pull immediately! */
        p2.setDynamicTargets(new int[]{524, 246, 40, 24}, 1);
        check(p2.magnetActive(), "target active before breakaway");
        p2.sample(1, 500, 500, 0, 0, false, 100);
        p2.sample(1, 485, 500, 0, 0, false, 140); /* exit deadzone moving LEFT (away from 524) */
        p2.sample(1, 475, 500, 0, 0, false, 180); /* step LEFT: dot(move, toCenter) < 0 */
        check(!p2.magnetActive() && p2.x() == p2.rawX(), "Directional Breakaway did not release magnet");

        /* Disabling Tier 2 immediately clears dynamic targets. */
        p2.setCvMagnetEnabled(false);
        check(!p2.magnetActive(), "disabling Tier 2 left stale magnet");
    }

    public static void main(String[] args) {
        new PadGesturesTest().test();
        testMagnetism(false);
        testMagnetism(true);
        System.out.println("PadGesturesTest PASS (wake-only tap, deadzone, ballistics, knob click/drag, pan/pinch, edge-safe, dock+CV magnet, 30000 fuzz)");
    }
}
