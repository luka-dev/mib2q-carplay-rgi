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
        sample(1, 405, 404, 0, 26); /* 6.4 units < 14 deadzone */
        sample(0, 405, 404, 0, 90);
        check(events.isEmpty(), "capacitive tap must not click");
        check(pad.x() == x0 && pad.y() == y0, "wake tap drifted cursor");
        check(pad.hardwareTap(100), "hardwareTap wakes cursor");
        check(events.isEmpty() && pad.x() == x0 && pad.y() == y0, "hardwareTap clicked or moved");

        /* 2. Physical rotary knob push = click with anti-squish click-lock (~45 u),
         *    then deliberate click-and-drag once unlocked. */
        check(pad.knobDown(120), "knobDown starts single contact");
        check(pad.knobHeld() && events.size() == 1 && events.get(0)[0] == 1
            && events.get(0)[1] == x0 && events.get(0)[2] == y0, "knobDown touch down");
        /* Finger squish (< 45 u) while knob held MUST keep click rock-steady! */
        sample(1, 300, 300, 0, 140);
        sample(1, 325, 310, 0, 156); /* ~27 u < 45 u lock */
        check(events.size() == 1, "knob click-lock leaked finger squish: " + events.size());
        /* Deliberate drag (> 45 u) unlocks drag and moves contact smoothly! */
        sample(1, 355, 305, 0, 172); /* > 45 u -> unlocks */
        sample(1, 410, 315, 0, 188);
        sample(1, 460, 325, 0, 204);
        check(events.size() >= 2 && events.get(events.size() - 1)[0] == 1
            && events.get(events.size() - 1)[1] > x0, "knob click-and-drag did not move after unlock");
        /* Lifting finger while knob still held must NOT lift contact. */
        sample(0, 460, 325, 0, 220);
        check(previous == 1 && pad.knobHeld(), "finger lift ended knob drag prematurely");
        check(pad.knobUp(), "knobUp releases contact");
        check(previous == 0 && !pad.knobHeld(), "knobUp stuck");
        events.clear();

        /* 2b. Pre-push rewind erases squish jolt EVEN AFTER finger rested >300 ms! */
        PadGesturesTest rwT = new PadGesturesTest();
        rwT.sample(1, 400, 400, 0, 100);
        rwT.sample(1, 420, 400, 0, 120); /* exit deadzone */
        rwT.sample(1, 430, 400, 0, 200); /* steady aim at t=200 */
        int aimedX = rwT.pad.rawX();
        rwT.sample(1, 490, 440, 0, 560); /* rested 360 ms, then sudden push squish at t=560 */
        int joltedX = rwT.pad.rawX();
        check(joltedX > aimedX + 10, "setup jolt failed");
        check(rwT.pad.knobDown(580), "rewind knobDown"); /* age of steady sample = 380 ms >= 65 ms! */
        check(Math.abs(rwT.events.get(0)[1] - aimedX) <= 2,
            "knobDown did not rewind after 300ms rest: got " + rwT.events.get(0)[1] + " vs aimed " + aimedX);
        /* Post-release un-squish guard: small rebound right after knobUp must not drift cursor! */
        int preUpX = rwT.pad.rawX();
        rwT.pad.knobUp(600);
        rwT.sample(1, 502, 448, 0, 630); /* ~14 u rebound within 110 ms */
        check(rwT.pad.rawX() == preUpX, "post-knobUp un-squish guard drifted cursor");

        /* 3. Constant linear 1:1 pointer (0.72 gain -> ~16.4 px/mm):
         *    Slow and fast strokes of identical pad length MUST produce IDENTICAL
         *    screen displacement (zero acceleration curve, zero coasting drift on lift)! */
        PadGesturesTest slowT = new PadGesturesTest();
        slowT.sample(1, 200, 200, 0, 0);
        slowT.sample(1, 215, 200, 0, 100); /* exit deadzone (10 u) */
        int px = 215;
        long ts = 100;
        for (int i = 0; i < 10; i++) { /* 200 pad units over 1.0 s = 200 u/s (slow) */
            px += 20; ts += 100;
            slowT.sample(1, px, 200, 0, ts);
        }
        int slowTravel = slowT.pad.rawX() - 512;
        check(slowTravel >= 142 && slowTravel <= 146, "slow linear gain out of range: " + slowTravel);

        PadGesturesTest fastT = new PadGesturesTest();
        fastT.sample(1, 200, 200, 0, 0);
        fastT.sample(1, 215, 200, 0, 16); /* exit deadzone */
        px = 215; ts = 16;
        for (int i = 0; i < 4; i++) { /* SAME 200 pad units in 64 ms = 3125 u/s (15x faster!) */
            px += 50; ts += 16;
            fastT.sample(1, px, 200, 0, ts);
        }
        int beforeLiftX = fastT.pad.rawX();
        int fastTravel = beforeLiftX - 512;
        check(Math.abs(fastTravel - slowTravel) <= 2,
            "pointer is not speed-invariant: fast=" + fastTravel + " slow=" + slowTravel);
        /* Lift right after fast swipe -> MUST stop dead with ZERO coasting drift! */
        fastT.sample(0, px, 200, 0, ts + 16);
        check(!fastT.pad.isCoasting(), "coasting must be disabled");
        for (int k = 1; k <= 6; k++) fastT.pad.tick(ts + 16 + k * 20L);
        check(fastT.pad.rawX() == beforeLiftX, "cursor drifted after lift");

        /* 3b. Circular bezel clamp + softTimeout (no dead-pad trap after 3 s rest!). */
        PadGesturesTest rimT = new PadGesturesTest();
        rimT.sample(1, 512, 512, 0, 10);
        rimT.sample(1, 1030, 512, 0, 40); /* slightly past bezel edge -> clamped, NOT blocked! */
        check(rimT.pad.touching(), "bezel clamp must not block gesture");
        rimT.pad.softTimeout();
        check(!rimT.pad.touching(), "softTimeout clears touching");
        rimT.sample(1, 600, 512, 0, 4000); /* moving parked finger immediately re-wakes! */
        check(rimT.pad.touching(), "softTimeout must not leave pad blocked");

        /* 3c. Selectable linear gain (Very Slow 0.36 vs Normal 0.72 vs Fast 0.96) + recenter(). */
        PadGesturesTest gainT = new PadGesturesTest();
        gainT.pad.setGain(0.36);
        check(Math.abs(gainT.pad.gain() - 0.36) < 1e-6, "setGain(0.36) mismatch");
        gainT.sample(1, 200, 200, 0, 0);
        gainT.sample(1, 215, 200, 0, 20); /* exit deadzone */
        gainT.sample(1, 415, 200, 0, 120); /* +200 u * 0.36 = +72 px */
        int vsTravel = gainT.pad.rawX() - 512;
        check(vsTravel >= 70 && vsTravel <= 74, "Very Slow gain travel out of range: " + vsTravel);
        gainT.sample(0, 415, 200, 0, 140);
        gainT.pad.recenter();
        check(gainT.pad.x() == 512 && gainT.pad.y() == 240,
            "recenter did not reset to (512,240): " + gainT.pad.x() + "," + gainT.pad.y());
        gainT.pad.setGain(0.96);
        gainT.sample(1, 200, 200, 0, 200);
        gainT.sample(1, 215, 200, 0, 220); /* exit deadzone */
        gainT.sample(1, 415, 200, 0, 320); /* +200 u * 0.96 = +192 px */
        int fastGainTravel = gainT.pad.rawX() - 512;
        check(fastGainTravel >= 190 && fastGainTravel <= 194, "Fast gain travel out of range: " + fastGainTravel);

        /* 4. 2-finger Swipe/Scroll: 32 ms settle, anchored directly at fixed cursor (x, y), separate X/Y gains! */
        int curX4 = pad.x(), curY4 = pad.y();
        sample(2, 300, 300, 70, 700);
        check(events.isEmpty(), "2-finger touch-down must wait for swipe vs pinch intent");
        /* Finger #2 landing settle wobble within 32 ms stays undecided */
        sample(2, 306, 300, 105, 716);
        check(events.isEmpty(), "2-finger 32ms settle wobble committed pinch prematurely");
        /* Fingers move left together (horizontal swipe) -> starts at exact fixed cursor (curX4, curY4)! */
        sample(2, 270, 300, 105, 748);
        sample(2, 180, 300, 104, 764);
        check(events.size() >= 2 && events.get(0)[0] == 1 && events.get(events.size() - 1)[0] == 1,
            "2-finger swipe must emit single-contact drag");
        check(events.get(0)[1] == curX4 && events.get(0)[2] == curY4,
            "2-finger swipe must anchor at cursor (" + curX4 + "," + curY4 + "), got ("
            + events.get(0)[1] + "," + events.get(0)[2] + ")");
        check(pad.x() == curX4 && pad.y() == curY4, "cursor moved during 2-finger swipe");
        int swipeDist = events.get(0)[1] - events.get(events.size() - 1)[1];
        check(swipeDist >= 180, "2-finger horizontal swipe gain too weak: " + swipeDist);
        sample(0, 180, 300, 0, 780);
        check(previous == 0, "2-finger swipe did not lift cleanly");
        events.clear();

        /* 4b. Vertical 2-finger swipe anchors at cursor (x, y) and uses SWIPE_GAIN_Y=0.52. */
        int curX4b = pad.x(), curY4b = pad.y();
        sample(2, 500, 500, 70, 800);
        sample(2, 500, 470, 70, 840); /* up swipe: starts at cursor (curX4b, curY4b) */
        sample(2, 500, 300, 70, 860); /* dy = -200 -> -104 px */
        check(events.size() >= 2 && events.get(0)[1] == curX4b && events.get(0)[2] == curY4b,
            "up swipe origin wrong: (" + events.get(0)[1] + "," + events.get(0)[2]
            + ") vs cursor (" + curX4b + "," + curY4b + ")");
        int endY = events.get(events.size() - 1)[2];
        int expectedEndY = curY4b - 104;
        check(Math.abs(endY - expectedEndY) <= 5,
            "vertical swipe gain wrong: endY=" + endY + " expected~" + expectedEndY);
        /* Incremental wall-safe reversal: push past top edge, then reverse down -> moves IMMEDIATELY! */
        sample(2, 500, 0, 70, 870);
        sample(2, 500, 40, 70, 880);
        check(events.get(events.size() - 1)[2] > events.get(events.size() - 2)[2],
            "wall reversal lagged after hitting top edge");
        sample(0, 500, 40, 0, 890);
        events.clear();

        /* 4c. Staggered 1F->2F landing within 220 ms MUST rewind accidental 1F cursor drift! */
        PadGesturesTest stagT = new PadGesturesTest();
        int sx0 = stagT.pad.x(), sy0 = stagT.pad.y();
        stagT.sample(1, 500, 500, 0, 1000);
        stagT.sample(1, 520, 500, 0, 1040); /* exit deadzone */
        stagT.sample(1, 620, 560, 0, 1100); /* 100 ms later: cursor drifted +72,+43 px! */
        check(stagT.pad.x() > sx0 + 40, "setup 1F drift failed");
        stagT.sample(2, 620, 560, 170, 1140); /* 2nd finger lands at dt=140ms <= 220ms -> REWIND! */
        check(stagT.pad.x() == sx0 && stagT.pad.y() == sy0,
            "staggered 1F->2F did not rewind cursor: got (" + stagT.pad.x() + "," + stagT.pad.y() + ") vs (" + sx0 + "," + sy0 + ")");

        /* 4d. Asymmetric human thumb+index pinch (span_delta/center_move ~ 0.95) commits P2_PINCH! */
        PadGesturesTest asymP = new PadGesturesTest();
        asymP.sample(2, 400, 400, 110, 2000);
        asymP.sample(2, 460, 400, 170, 2040); /* centerMove=60, deltaDist=60 -> ratio=1.0 > 0.60 -> PINCH! */
        check(!asymP.events.isEmpty() && asymP.events.get(0)[0] == 2,
            "asymmetric human pinch wrongly became swipe");

        /* 4e. Pinch anchors directly at cursor position (with edge-safe pair clamping only)
         *     and keeps vertical drift bounded so Maps sees zoom rather than 2-finger tilt. */
        PadGesturesTest edgeP = new PadGesturesTest();
        edgeP.sample(1, 100, 100, 0, 100);
        edgeP.sample(1, 120, 100, 0, 120); /* exit deadzone */
        edgeP.sample(1, 620, 100, 0, 200); /* move cursor right to ~872 */
        edgeP.sample(0, 620, 100, 0, 240);
        int epCursorX = edgeP.pad.x();
        edgeP.sample(2, 520, 500, 260, 1000);
        edgeP.sample(2, 525, 520, 240, 1035); /* deltaDist=20, centerMove=20.6 -> commits PINCH! */
        edgeP.sample(2, 525, 640, 110, 1100); /* big thumb-anchored Y drift while pinching in */
        check(edgeP.events.size() >= 2 && edgeP.events.get(0)[0] == 2,
            "edge pinch failed to commit P2_PINCH");
        int[] ep0 = edgeP.events.get(0), ep1 = edgeP.events.get(edgeP.events.size() - 1);
        int epCx0 = (ep0[1] + ep0[3]) / 2, epCy0 = (ep0[2] + ep0[4]) / 2;
        int epCy1 = (ep1[2] + ep1[4]) / 2;
        check(Math.abs(epCx0 - epCursorX) <= 8,
            "pinch did not anchor at cursor X: cx=" + epCx0 + " cursorX=" + epCursorX);
        check(Math.abs(epCy1 - epCy0) <= 30, "pinch drifted vertically into tilt: dy=" + (epCy1 - epCy0));

        /* 4f. One-finger-static pinches (live MU1316 traces 2F#14, 2F#16, 2F#20):
         *     - Slow 19u resting drift before spreading must NOT lock into P2_SWIPE (2F#16).
         *     - Diagonal 1-finger-static spread (ratio ~0.534) must hold and commit P2_PINCH (2F#20).
         *     - Lifting only the moving finger (2 -> 1) while keeping anchor finger static must
         *       not move/click cursor AND must allow repeated pinches (2 -> 1 -> 2 -> 1 -> 2 -> 0, 2F#14). */
        PadGesturesTest staticP = new PadGesturesTest();
        int spX = staticP.pad.x(), spY = staticP.pad.y();
        /* Trace 2F#16: 245ms rest with 19u drift, then pinch spread 103 -> 241. */
        staticP.sample(1, 571, 308, 0, 1000);
        staticP.sample(2, 586, 465, 103, 1026);
        staticP.sample(2, 587, 476, 105, 1076);
        staticP.sample(2, 587, 481, 107, 1172);
        staticP.sample(2, 587, 484, 110, 1271); /* cm=19 < 24 -> still undecided */
        staticP.sample(2, 577, 493, 119, 1535); /* cm=29.4, dd=16, ratio=0.544 > 0.35 -> held for pinch */
        staticP.sample(2, 577, 500, 135, 1592); /* dd=32 >= 20, ratio=0.886 -> PINCH! */
        staticP.sample(2, 578, 470, 241, 1820);
        check(staticP.events.size() >= 2 && staticP.events.get(0)[0] == 2,
            "1-finger-static slow-start pinch (2F#16) wrongly became swipe");
        staticP.sample(0, 423, 954, 0, 1900);
        staticP.events.clear();

        /* Trace 2F#20: diagonal 1-finger-static spread (cm=26.2, dd=14 -> ratio=0.534) then 156..314. */
        staticP.sample(1, 526, 296, 0, 2000);
        staticP.sample(2, 568, 461, 110, 2020);
        staticP.sample(2, 568, 474, 116, 2065);
        staticP.sample(2, 565, 487, 124, 2091); /* ratio=0.534 > 0.35 -> held for pinch */
        staticP.sample(2, 563, 475, 156, 2121); /* dd=46 -> PINCH! */
        staticP.sample(2, 518, 458, 266, 2213);
        check(staticP.events.size() >= 2 && staticP.events.get(0)[0] == 2,
            "diagonal 1-finger-static pinch (2F#20) wrongly became swipe");
        staticP.sample(0, 415, 952, 0, 2260);
        staticP.events.clear();

        /* Trace 2F#14: repeated 1-finger-static pinches without lifting the anchor finger (2->1->2->1->2->0). */
        staticP.sample(1, 917, 318, 0, 3000);
        staticP.sample(2, 542, 582, 302, 3043);
        staticP.sample(2, 504, 595, 274, 3044);
        staticP.sample(2, 475, 610, 249, 3077); /* Pinch #1 */
        staticP.sample(2, 455, 630, 215, 3128);
        int pinch1Count = staticP.events.size();
        check(pinch1Count >= 2 && staticP.events.get(0)[0] == 2, "repeated static pinch #1 failed");
        /* Lift moving finger only -> contact lifts, anchor finger motion ignored (no cursor drift/click). */
        staticP.sample(1, 217, 825, 0, 3178);
        staticP.sample(1, 185, 828, 0, 3380);
        check(staticP.previous == 0 && staticP.pad.x() == spX && staticP.pad.y() == spY,
            "trailing anchor finger moved cursor or left contact down");
        /* Place 2nd finger down again -> Pinch #2 MUST work without lifting anchor finger! */
        staticP.sample(2, 545, 567, 311, 3524);
        staticP.sample(2, 506, 587, 279, 3550); /* Pinch #2 */
        staticP.sample(2, 439, 628, 215, 3662);
        int pinch2Count = staticP.events.size();
        check(pinch2Count >= pinch1Count + 3 && staticP.events.get(pinch2Count - 1)[0] == 2,
            "repeated static pinch #2 was dropped after 2->1->2");
        /* Lift moving finger again, then Pinch #3! */
        staticP.sample(1, 201, 825, 0, 3769);
        check(staticP.previous == 0, "pinch #2 did not lift on 2->1");
        staticP.sample(2, 555, 561, 309, 4050);
        staticP.sample(2, 506, 577, 275, 4081); /* Pinch #3 */
        staticP.sample(2, 394, 638, 186, 4234);
        int pinch3Count = staticP.events.size();
        check(pinch3Count >= pinch2Count + 3 && staticP.events.get(pinch3Count - 1)[0] == 2,
            "repeated static pinch #3 was dropped after 2->1->2");
        staticP.sample(1, 200, 823, 0, 4262);
        staticP.sample(0, 199, 827, 0, 4453);
        check(staticP.previous == 0 && staticP.pad.x() == spX && staticP.pad.y() == spY,
            "repeated static pinch left contact stuck or drifted cursor");

        /* 4g. Queued HMI burst pinch (live MU1316 trace EP#11 / 2F#1: 9 frames flushed in 24ms < 32ms):
         *     settle window must cap at 1 follow-up sample so the burst still commits P2_PINCH! */
        PadGesturesTest burstP = new PadGesturesTest();
        burstP.sample(1, 640, 171, 0, 5000);
        burstP.sample(2, 440, 519, 274, 5004);
        burstP.sample(2, 454, 526, 256, 5008); /* settle sample #1 */
        burstP.sample(2, 458, 536, 243, 5010);
        burstP.sample(2, 466, 550, 226, 5013); /* commits PINCH */
        burstP.sample(2, 480, 573, 195, 5016);
        burstP.sample(2, 504, 583, 156, 5023);
        burstP.sample(2, 516, 594, 133, 5025);
        burstP.sample(2, 511, 606, 123, 5027);
        burstP.sample(2, 506, 604, 107, 5028);
        burstP.sample(0, 498, 604, 0, 5038);
        check(burstP.events.size() >= 6 && burstP.events.get(0)[0] == 2 && burstP.previous == 0,
            "HMI burst pinch (EP#11) was swallowed by settle window: events=" + burstP.events.size());

        /* 5. 2-finger Pinch engages 2-contact PinchTransport ONLY after 32 ms settle
         *    when spread exceeds hysteresis (28) AND dominates center movement (> 1.25x). */
        sample(2, 300, 300, 70, 900);
        check(events.isEmpty(), "pinch start waited for intent");
        sample(2, 300, 300, 100, 932); /* dt=32ms >= settle, deltaDist=30 >= 28 -> commits P2_PINCH, span=160 */
        int spanAtEngage = span(events.size() - 1);
        check(events.size() == 1 && events.get(0)[0] == 2 && spanAtEngage == 160,
            "pinch jumped on hysteresis threshold: " + spanAtEngage);
        sample(2, 300, 300, 150, 948); /* 1.5x spread -> nonlinear expand */
        int spanZoomed = span(events.size() - 1);
        check(spanZoomed > 250, "pinch did not expand nonlinearly: " + spanZoomed);

        /* 6. Vertical orientation + angle wrap continuity without slot swap. */
        pad.sample(2, 300, 300, 100, 60, false, 964);
        int[] vertical = events.get(events.size() - 1);
        check(vertical[1] == vertical[3] && Math.abs(vertical[2] - vertical[4]) == 160, "vertical pair");
        pad.sample(2, 300, 300, 100, 119, false, 980);
        int[] before = events.get(events.size() - 1);
        pad.sample(2, 300, 300, 100, 0, false, 996);
        int[] after = events.get(events.size() - 1);
        check(Math.abs(before[1] - after[1]) <= 2 && Math.abs(before[2] - after[2]) <= 6,
            "slots swapped on angle wrap");

        /* 7. Edge-safe clamping preserves full span near top/left edge (no false zoom). */
        sample(2, 0, 0, 100, 1012);
        int edgeSpan = span(events.size() - 1);
        check(edgeSpan == 160, "span collapsed at screen edge: " + edgeSpan);
        for (int[] e : events) check(e[0] == 2, "spurious lift during 2-finger pinch");

        /* 8. Trailing finger release never clicks. */
        int size = events.size();
        sample(1, 100, 305, 0, 1028);
        sample(0, 100, 305, 0, 1044);
        pad.hardwareTap(1050);
        check(events.size() == size + 1 && events.get(size)[0] == 0, "trailing finger clicked");
        events.clear();

        /* 9. Missing initial separation + palm rejection + fallback DSI drag. */
        sample(2, 300, 300, 0, 1100); check(events.isEmpty(), "unlocated pair pressed");
        sample(2, 300, 300, 70, 1116); /* settles baseDist=70 */
        sample(2, 300, 300, 100, 1140); /* dt=40ms -> commits P2_PINCH */
        sample(2, 315, 300, 0, 1156);   /* missing distance holds existing geometry */
        check(events.size() == 2 && span(1) == span(0), "missing span lost held geometry");
        pad.cancel(); sample(0, 0, 0, 0, 1172);
        check(previous == 0, "cancellation left contacts down");
        events.clear();

        pad.sample(1, 100, 100, 0, 0, true, 1200);
        sample(1, 160, 100, 0, 1216);
        sample(0, 160, 100, 0, 1232);
        check(events.isEmpty(), "palm generated contact");

        pairAvailable = false;
        sample(2, 300, 300, 80, 1300);
        sample(2, 325, 300, 80, 1340);
        pairAvailable = true;
        sample(2, 330, 300, 140, 1360);
        sample(0, 0, 0, 0, 1380);
        check(events.size() == 4 && events.get(0)[0] == 1 && events.get(2)[0] == 1 && previous == 0,
            "missing-device DSI drag switched devices midgesture");

        /* 10. 30,000-sample fuzz test with random knobDown/knobUp/cancel/tick/softTimeout. */
        Random r = new Random(1316);
        for (int i = 0; i < 30000; i++) {
            long t = 2000L + i * 16L;
            pad.sample(r.nextInt(4), r.nextInt(1100) - 20, r.nextInt(1100) - 20,
                r.nextInt(1200), r.nextInt(241) - 120, r.nextInt(37) == 0, t);
            if (i % 53 == 0) pad.knobDown(t);
            if (i % 53 == 11) pad.knobUp();
            if (i % 71 == 0) pad.cancel();
            if (i % 41 == 0) pad.tick(t + 80L);
            if (i % 97 == 0) pad.softTimeout();
        }
        pad.knobUp();
        sample(0, 0, 0, 0, 600000L);
        check(previous == 0 && !pad.knobHeld(), "stuck contact after fuzz");
    }

    static void testNoSnapping(boolean right) {
        PadGesturesTest t = new PadGesturesTest();
        PadGestures p = new PadGestures(1024, 480, 1024, right, t);
        /* Move smoothly into the former Dock region (LHD x=52, RHD x=971, y=166):
         * pointer must stay strictly 1:1 with zero snapping or offset! */
        int dir = right ? 1 : -1;
        int targetX = right ? 1023 - 60 : 60;
        long now = 0;
        for (int stroke = 0; stroke < 4; stroke++) {
            int curPx = right ? 200 : 824;
            int curPy = 512;
            p.sample(1, curPx, curPy, 0, 0, false, now);
            now += 40;
            curPx += dir * 15;
            p.sample(1, curPx, curPy, 0, 0, false, now); /* exit deadzone */
            for (int step = 0; step < 30; step++) {
                int remX = targetX - p.rawX();
                int remY = 175 - p.rawY();
                if (Math.abs(remX) <= 10 && Math.abs(remY) <= 10) break;
                int stepX = Math.max(-24, Math.min(24, remX));
                int stepY = Math.max(-16, Math.min(16, remY));
                curPx = Math.max(0, Math.min(1023, curPx + stepX));
                curPy = Math.max(0, Math.min(1023, curPy + stepY));
                now += 80;
                p.sample(1, curPx, curPy, 0, 0, false, now);
                check(p.x() == p.rawX() && p.y() == p.rawY(), "pointer diverged from raw 1:1 coordinates");
            }
            now += 40;
            p.sample(0, curPx, curPy, 0, 0, false, now);
            now += 40;
            if (Math.abs(targetX - p.rawX()) <= 16 && Math.abs(175 - p.rawY()) <= 16) break;
        }
        int clickX = p.x(), clickY = p.y();
        check(clickX == p.rawX() && clickY == p.rawY(), "pointer snapped on lift");
        /* Physical knob click lands on the exact pointer coordinates (no snapping)! */
        check(p.knobDown(now) && p.knobUp(), "knob click in dock region");
        check(t.events.get(0)[1] == clickX && t.events.get(0)[2] == clickY,
            "knob click snapped away from raw pointer: " + t.events.get(0)[1] + "," + t.events.get(0)[2]
            + " vs " + clickX + "," + clickY);
    }

    static void testDoubleTap() {
        /* 1) Disabled by default: 2 quick taps and hardwareTap(t, true) never click. */
        PadGesturesTest off = new PadGesturesTest();
        check(!off.pad.doubleTapEnabled(), "doubleTapEnabled must default false");
        off.sample(1, 400, 400, 0, 100);
        off.sample(0, 400, 400, 0, 140);
        off.sample(1, 405, 402, 0, 220);
        off.sample(0, 405, 402, 0, 260);
        off.pad.hardwareTap(270, true);
        check(off.events.isEmpty(), "double-tap clicked while disabled");

        /* 2) Enabled: single tap does not click; 2 clean taps click once at tap-1 rewound coords;
         *    intervening hardwareTap(t, false) preserves tap-1; trailing hardwareTap(t, true) dedups. */
        PadGesturesTest on = new PadGesturesTest();
        on.pad.setDoubleTapEnabled(true);
        check(on.pad.doubleTapEnabled(), "setDoubleTapEnabled(true) failed");
        /* Move cursor off-center first so rewound coordinates are non-trivial. */
        on.sample(1, 200, 200, 0, 10);
        on.sample(1, 220, 200, 0, 30);
        on.sample(1, 360, 280, 0, 80);
        on.sample(0, 360, 280, 0, 100);
        int aimX = on.pad.x(), aimY = on.pad.y();
        check(on.events.isEmpty(), "move before double-tap clicked");

        /* Tap 1 with tiny 10u jitter (< 14u deadzone), followed by TOUCH_PAD_TAPPED (isDoubleTap=false). */
        on.sample(1, 500, 500, 0, 500);
        on.sample(1, 508, 504, 0, 520);
        on.sample(0, 508, 504, 0, 560);
        check(on.events.isEmpty(), "single tap clicked");
        on.pad.hardwareTap(570, false);
        check(on.events.isEmpty(), "hardwareTap(false) clicked");

        /* Tap 2 within 350ms gap and 160u distance, with 25u landing jitter (<= 42u -> still clean tap,
         * but past 14u deadzone so cursor nudges slightly before tap-2 lift rewinds to aimX, aimY!). */
        on.sample(1, 530, 510, 0, 660);
        on.sample(1, 555, 510, 0, 680);
        on.sample(0, 555, 510, 0, 710);
        check(on.events.size() == 2 && on.events.get(0)[0] == 1 && on.events.get(1)[0] == 0,
            "double-tap did not emit single click: " + on.events.size());
        check(on.events.get(0)[1] == aimX && on.events.get(0)[2] == aimY,
            "double-tap did not rewind to tap-1 position: got " + on.events.get(0)[1] + "," + on.events.get(0)[2]
            + " vs " + aimX + "," + aimY);
        /* Trailing hardware TOUCH_PAD_DOUBLETAPPED (even late with no new touch) must dedup! */
        on.pad.hardwareTap(725, true);
        check(on.events.size() == 2, "hardwareTap(true) double-clicked after software double-tap");
        /* Even at +300ms with no new touch, late trailing hardwareTap must NOT double-click. */
        on.events.clear();
        on.sample(1, 500, 500, 0, 800);
        on.sample(0, 500, 500, 0, 840);
        on.sample(1, 502, 500, 0, 920);
        on.sample(0, 502, 500, 0, 960);
        check(on.events.size() == 2, "software double-tap failed before late-hw dedup test");
        on.pad.hardwareTap(1260, true); /* +300ms later, zero new touches */
        check(on.events.size() == 2, "late trailing hardwareTap(true) double-clicked");
        on.events.clear();

        /* 3) Hardware-first TOUCH_PAD_DOUBLETAPPED while tap-2 is still down defers to lift
         *    so palm/drag/2F can still veto, then commits ONCE on clean tap-2 lift. */
        on.sample(1, 500, 500, 0, 1500);
        on.sample(0, 500, 500, 0, 1540);
        on.sample(1, 504, 502, 0, 1640);
        on.pad.hardwareTap(1660, true);
        check(on.events.isEmpty(), "hardware-first TOUCH_PAD_DOUBLETAPPED committed before lift");
        on.sample(0, 504, 502, 0, 1680);
        check(on.events.size() == 2, "clean tap-2 lift did not commit single click");
        on.events.clear();

        /* 3b) Pure hardware-only TOUCH_PAD_DOUBLETAPPED (after >600ms quiet, even if prior
         *     software double-tap had no trailing hardware report) clicks cleanly. */
        on.pad.hardwareTap(2400, true);
        check(on.events.size() == 2, "pure hardware-only TOUCH_PAD_DOUBLETAPPED did not click");
        on.events.clear();

        /* 4) Rejects: palm on release (HW before & after), phase-0 palm, long tap (>250ms),
         *    dragged stroke (>42u), slow gap (>350ms, HW before & after), far taps (>160u, HW before & after). */
        /* Palm flagged on tap-2 release: HW before AND after lift must emit 0 clicks. */
        on.sample(1, 500, 500, 0, 3100);
        on.sample(0, 500, 500, 0, 3140);
        on.sample(1, 502, 500, 0, 3220);
        on.pad.hardwareTap(3255, true);
        on.pad.sample(0, 502, 500, 0, 0, true, 3260);
        check(on.events.isEmpty(), "palm on 2nd tap release clicked (with pre-lift hardwareTap)");
        on.pad.hardwareTap(3265, true);
        check(on.events.isEmpty(), "hardwareTap overrode palm-on-release rejection");

        /* Phase-0 palm (idle cancel(now)) followed by one tap + hardwareTap must emit 0 clicks. */
        on.pad.cancel(3600);
        on.sample(1, 500, 500, 0, 3700);
        on.sample(0, 500, 500, 0, 3740);
        on.pad.hardwareTap(3745, true);
        check(on.events.isEmpty(), "phase-0 palm + single tap + hardwareTap clicked");
        on.pad.clearTapCandidate(3745);

        /* Long tap-1 (280ms) -> not armed. */
        on.sample(1, 500, 500, 0, 4400);
        on.sample(0, 500, 500, 0, 4680);
        on.sample(1, 502, 500, 0, 4740);
        on.sample(0, 502, 500, 0, 4780);
        check(on.events.isEmpty(), "long tap-1 armed double-tap");
        on.pad.clearTapCandidate(4780);

        /* Dragged stroke (>42u) cancels pending tap-1 AND blocks trailing hardwareTap. */
        on.sample(1, 500, 500, 0, 5000);
        on.sample(0, 500, 500, 0, 5040);
        on.sample(1, 500, 500, 0, 5120);
        on.sample(1, 560, 500, 0, 5150); /* 60u > 42u */
        on.sample(0, 560, 500, 0, 5170);
        check(on.events.isEmpty(), "dragged tap-2 clicked");
        on.pad.hardwareTap(5180, true);
        check(on.events.isEmpty(), "hardwareTap overrode dragged tap-2 rejection");

        /* Gap > 350ms does not click (even with HW before & after lift), but arms tap-2 as new tap-1. */
        on.sample(1, 400, 400, 0, 5800);
        on.sample(0, 400, 400, 0, 5840);
        on.sample(1, 404, 400, 0, 6250); /* 410ms gap > 350ms */
        on.pad.hardwareTap(6280, true);
        on.sample(0, 404, 400, 0, 6290);
        on.pad.hardwareTap(6295, true);
        check(on.events.isEmpty(), "slow gap >350ms clicked (with hardwareTap)");
        on.sample(1, 406, 402, 0, 6400); /* 110ms after new tap-1 -> clicks! */
        on.sample(0, 406, 402, 0, 6440);
        check(on.events.size() == 2, "3rd tap after expired tap-1 did not click");
        on.events.clear();

        /* Far taps (>160u apart) do not click even with HW before & after lift. */
        on.sample(1, 200, 200, 0, 7200);
        on.sample(0, 200, 200, 0, 7240);
        on.sample(1, 400, 200, 0, 7340); /* 200u > 160u */
        on.pad.hardwareTap(7370, true);
        on.sample(0, 400, 200, 0, 7380);
        on.pad.hardwareTap(7385, true);
        check(on.events.isEmpty(), "far taps >160u clicked (with hardwareTap)");

        /* 5) Interrupters cancel tap-1: 2-finger, palm, knobDown/postKnobTapGuard, cancel, disable. */
        on.sample(1, 400, 400, 0, 7500);
        on.sample(0, 400, 400, 0, 7540);
        on.sample(2, 400, 400, 120, 7600);
        on.sample(0, 400, 400, 0, 7640);
        on.sample(1, 400, 400, 0, 7700);
        on.sample(0, 400, 400, 0, 7740);
        check(on.events.isEmpty(), "2-finger did not cancel tap-1");

        on.pad.clearTapCandidate(7740);
        on.sample(1, 400, 400, 0, 8000);
        on.sample(0, 400, 400, 0, 8040);
        on.pad.knobDown(8080);
        on.pad.knobUp(8120);
        on.events.clear();
        /* Rebound tap within 200ms postKnobTapGuardUntil cannot arm tap-1;
         * even if a second tap finishes AFTER the guard expires (8340..8380) and hardware
         * reports TOUCH_PAD_DOUBLETAPPED at 8380, it MUST NOT click! */
        on.sample(1, 400, 400, 0, 8160);
        on.sample(0, 400, 400, 0, 8190);
        on.pad.hardwareTap(8200, true);
        on.sample(1, 400, 400, 0, 8340);
        on.sample(0, 400, 400, 0, 8380);
        on.pad.hardwareTap(8380, true);
        check(on.events.isEmpty(), "post-knob rebound + hardwareTap after guard expiry triggered click");
        /* A subsequent CLEAN 2-tap pair strictly after the rejected stroke DOES click (both orders). */
        on.sample(1, 400, 400, 0, 8450);
        on.sample(0, 400, 400, 0, 8490);
        on.sample(1, 402, 400, 0, 8560);
        on.pad.hardwareTap(8570, true);
        on.sample(0, 402, 400, 0, 8590);
        check(on.events.size() == 2, "clean 2-tap pair after post-knob guard failed to click");
        on.events.clear();

        on.pad.setDoubleTapEnabled(false);
        on.sample(1, 400, 400, 0, 9500);
        on.sample(0, 400, 400, 0, 9540);
        on.sample(1, 400, 400, 0, 9620);
        on.sample(0, 400, 400, 0, 9660);
        check(on.events.isEmpty(), "disabling double-tap still clicked");
    }

    /** #230: Q5/Q7 rectangular All-In-Touch (80A/4M0) physical 1:1 mm normalization. */
    static void testRectangularPad() {
        PadGesturesTest rt = new PadGesturesTest();
        check(!rt.pad.isRectangularPad()
            && Math.abs(rt.pad.padScaleX() - 1.0) < 1e-9
            && Math.abs(rt.pad.padScaleY() - 1.0) < 1e-9
            && Math.abs(rt.pad.padScaleDist() - 1.0) < 1e-9, "default must be Round 1:1");

        rt.pad.setRectangularPad(true);
        check(rt.pad.isRectangularPad()
            && Math.abs(rt.pad.padScaleX() - PadGestures.RECT_PAD_SCALE_X) < 1e-9
            && Math.abs(rt.pad.padScaleY() - PadGestures.RECT_PAD_SCALE_Y) < 1e-9,
            "setRectangularPad(true) scales mismatch");

        /* Physical 10 mm movement along X (76.174 u -> 76 u) vs Y (79.294 u -> 79 u) on AIT
         * must produce nearly identical isotropic cursor displacement (~134 px at Normal 0.72),
         * matching the B9 round touchwheel (~134 px per 10 mm)! */
        rt.sample(1, 200, 200, 0, 100);
        rt.sample(1, 206, 200, 0, 120); /* 6 * 2.45 = 14.7 u >= 10 u deadzone -> anchors at (206,200) */
        rt.sample(1, 282, 200, 0, 200); /* +76 u (~10 mm X) -> ~+134 px */
        int dxPx = rt.pad.x() - 512;
        rt.sample(0, 282, 200, 0, 220);

        rt.pad.recenter();
        rt.sample(1, 200, 200, 0, 300);
        rt.sample(1, 200, 206, 0, 320); /* exit deadzone in Y */
        rt.sample(1, 200, 285, 0, 400); /* +79 u (~10 mm Y) -> ~+134 px */
        int dyPx = rt.pad.y() - 240;
        rt.sample(0, 200, 285, 0, 420);
        check(dxPx >= 131 && dxPx <= 137, "AIT 10mm X travel out of range: " + dxPx);
        check(dyPx >= 131 && dyPx <= 137, "AIT 10mm Y travel out of range: " + dyPx);
        check(Math.abs(dxPx - dyPx) <= 2, "AIT X/Y not physically isotropic: dx=" + dxPx + " dy=" + dyPx);

        /* Double-tap on AIT: 70 u apart = ~9.2 mm > ~8.57 mm (160 u TW) -> rejected;
         * 50 u apart = ~6.6 mm <= 160 u TW -> clicks cleanly! */
        rt.pad.setDoubleTapEnabled(true);
        rt.events.clear();
        rt.sample(1, 300, 300, 0, 1000);
        rt.sample(0, 300, 300, 0, 1040);
        rt.sample(1, 370, 300, 0, 1120); /* 70 * 2.45 = 171.5 > 160 -> far */
        rt.sample(0, 370, 300, 0, 1160);
        check(rt.events.isEmpty(), "AIT far double-tap (>160 normalized u) clicked");
        rt.sample(1, 300, 300, 0, 2000);
        rt.sample(0, 300, 300, 0, 2040);
        rt.sample(1, 350, 300, 0, 2120); /* 50 * 2.45 = 122.5 <= 160 -> clicks */
        rt.sample(0, 350, 300, 0, 2160);
        check(rt.events.size() == 2, "AIT nearby double-tap did not click");
        rt.events.clear();

        /* Mid-stroke geometry toggle must NEVER emit a false double-tap click or phantom 2F drag! */
        rt.sample(1, 300, 300, 0, 2400);
        rt.sample(0, 300, 300, 0, 2440);
        rt.sample(1, 370, 300, 0, 2520);
        rt.pad.setRectangularPad(false); /* switch mid-tap: clears tap candidate and defers until lift */
        check(rt.pad.isRectangularPad(), "mid-stroke setRectangularPad must defer until lift");
        rt.sample(0, 370, 300, 0, 2560);
        check(rt.events.isEmpty(), "mid-tap geometry toggle emitted false double-tap click");
        check(!rt.pad.isRectangularPad(), "deferred Round geometry did not apply on lift");

        rt.sample(2, 400, 400, 100, 2700);
        rt.sample(2, 420, 400, 100, 2740); /* 20 u < 24 u SWIPE_ENGAGE_PAD on Round -> undecided */
        rt.pad.setRectangularPad(true); /* switch mid-2F stroke: defers until lift */
        rt.sample(2, 420, 400, 100, 2780); /* zero additional motion must NOT trigger drag */
        check(rt.events.isEmpty(), "mid-2F geometry toggle emitted phantom swipe drag");
        rt.sample(0, 420, 400, 0, 2820);
        check(rt.pad.isRectangularPad(), "deferred Rectangular geometry did not apply on 2F lift");
        rt.events.clear();

        /* 2-finger asymmetric pinch on AIT: 15 mm spread (~40 raw dist u, centroid +57 raw u)
         * MUST commit P2_PINCH instead of being misclassified as swipe! */
        rt.sample(2, 400, 400, 100, 3000);
        rt.sample(2, 457, 400, 140, 3040);
        check(!rt.events.isEmpty() && rt.events.get(0)[0] == 2,
            "AIT asymmetric pinch wrongly committed swipe: " + (rt.events.isEmpty() ? "none" : "" + rt.events.get(0)[0]));
        rt.sample(0, 457, 400, 0, 3080);
        rt.events.clear();

        /* 2-finger horizontal swipe on AIT: 15 mm parallel move (~114 raw u) commits P2_SWIPE
         * and covers enough screen width for clean page flipping! */
        rt.sample(2, 500, 400, 100, 4000);
        rt.sample(2, 386, 400, 101, 4040);
        check(rt.events.size() >= 2 && rt.events.get(0)[0] == 1, "AIT 2F swipe did not emit 1-contact drag");
        int aitSwipeDx = rt.events.get(0)[1] - rt.events.get(rt.events.size() - 1)[1];
        check(aitSwipeDx >= 400, "AIT 2F horizontal swipe too weak: " + aitSwipeDx);
        rt.sample(0, 386, 400, 0, 4080);

        /* Toggling back to Round restores exact 1.0 scaling. */
        rt.pad.setRectangularPad(false);
        check(!rt.pad.isRectangularPad() && Math.abs(rt.pad.padScaleX() - 1.0) < 1e-9,
            "switching back to Round did not restore 1.0 scale");
    }

    public static void main(String[] args) {
        new PadGesturesTest().test();
        testNoSnapping(false);
        testNoSnapping(true);
        testDoubleTap();
        testRectangularPad();
        System.out.println("PadGesturesTest PASS (wake-only tap, double-tap click+rewind+dedup, rectangular AIT 1:1 calibration, click-lock+65ms rewind, constant linear 1:1, zero snapping, zero coasting, rim clamp, softTimeout, cursor-anchored 2f swipe+pinch, 30000 fuzz)");
    }
}
