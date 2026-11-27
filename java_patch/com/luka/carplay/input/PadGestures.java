package com.luka.carplay.input;

/**
 * Audi B9 circular MMI touchpad (45 mm active, 1024x1024 logical, 22.76 u/mm) ->
 * CarPlay viewport gesture engine.  Java 1.4 / Foundation 1.1 compatible.
 *
 * UX contract (v5.0 — Constant Linear 1:1 Pointer + iOS-Contour Magnetism):
 *  - Capacitive tap/touch-down wakes the cursor without moving or clicking.
 *  - 1-finger movement uses a CONSTANT, calm, 100% predictable linear gain
 *    (0.50 -> ~11.4 px/mm on the 45 mm B9 pad, zero speed acceleration curve,
 *    zero coasting inertia, zero low-pass lag; tiny 1-2 u micro-tremor blend only).
 *  - Capture magnetism (Tier 1 CarPlay Dock + Tier 2 iOS component contours:
 *    Home 4x2 squircles, circular buttons, filled pills) centers the morphed
 *    highlight squarely on the button with gentle parallax, NEVER slows pointer
 *    movement (1.0x linear motion inside targets), exits cleanly past +8 px
 *    hysteresis (or bounded ~8 mm escape on wide pills without re-capturing the
 *    same pill), supports neighbour hop, and clicks dead-center on knob push.
 *  - Physical rotary knob push (knobDown / knobUp) includes unbounded-age
 *    ~65+ ms pre-push rewind (works after resting finger too!), anti-squish
 *    click-lock (~2 mm threshold), and post-release 110 ms un-squish guard.
 *  - 2-finger gestures use an unconditional 32 ms landing settle window,
 *    direction-aware swipe origin (top >= 110 px to avoid nav bar), separate
 *    X/Y swipe gains (2.2 / 1.1), and nonlinear Pinch-to-Zoom.
 */
public final class PadGestures {
    public interface Output {
        void click(int x, int y);
        boolean hasPairInput();
        void touch(int count, int x, int y, int secondX, int secondY, boolean pair);
    }

    /* Audi B9 45 mm circular pad calibration (1024 u = 45 mm = 22.76 u/mm).
     * Constant linear gain 0.72 -> 16.38 px/mm (10 mm = 164 px, 35 mm stroke = 573 px).
     * Zero speed curve, zero coasting, zero rubber-band lag. */
    private static final double DEADZONE_PAD = 10.0;           /* ~0.44 mm wake-tap guard */
    private static final double CONST_GAIN = 0.72;             /* 16.38 px/mm constant 1:1 */
    private static final double MICRO_JITTER_PAD = 2.5;        /* light tremor filter only on <=2.5 u */
    private static final double MICRO_JITTER_ALPHA = 0.72;

    /* Capture magnetism tuning (non-sticky 1.0x motion, tight +6 px hysteresis, bounded wide escape). */
    private static final int MAGNET_HYST_PX = 6;
    private static final double MAGNET_MAX_ESCAPE_PAD = 180.0; /* ~7.9 mm max travel to exit wide pill */

    /* Anti-squish knob click-lock, unbounded-age pre-push rewind & post-click un-squish. */
    private static final int HIST_SIZE = 16;                   /* covers >150 ms even at 100 Hz */
    private static final long REWIND_MIN_MS = 65L;
    private static final double REWIND_MAX_TRAVEL_PX = 65.0;   /* ~4 mm pad squish at 0.72 gain */
    private static final double KNOB_DRAG_UNLOCK_PAD = 45.0;   /* ~2.0 mm intentional drag */
    private static final long KNOB_DRAG_HOLD_MS = 180L;
    private static final double KNOB_DRAG_HOLD_PAD = 16.0;
    private static final long POST_KNOB_LOCK_MS = 110L;        /* absorb button-up finger rebound */
    private static final double POST_KNOB_UNLOCK_PAD = 20.0;

    /* 2-finger gesture disambiguation (45 mm B9 pad: ~20 mm X / ~35 mm Y usable travel). */
    private static final int P2_UNDECIDED = 0;
    private static final int P2_SWIPE = 1;
    private static final int P2_PINCH = 2;
    private static final long P2_SETTLE_MS = 32L;              /* direct 2-finger landing settle */
    private static final long P2_STAGGER_SETTLE_MS = 16L;      /* shorter settle after 1F->2F stagger */
    private static final long P2_STAGGER_REWIND_MS = 220L;     /* rewind cursor if 2nd finger lands <=220ms */
    private static final double SWIPE_ENGAGE_PAD = 18.0;       /* ~0.8 mm move commits swipe */
    private static final double SWIPE_GAIN_X = 1.65;           /* 450 u -> 742 px clean Home page flip */
    private static final double SWIPE_GAIN_Y = 0.52;           /* 700 u -> 364 px smooth scroll, no edge slam */
    private static final double PAN_GAIN = 0.15;               /* keep pinch center anchored (no vertical tilt drift) */
    private static final double BASE_PINCH_RADIUS = 80.0;      /* 160 px virtual span */
    private static final double MIN_PINCH_RADIUS = 18.0;
    private static final double MAX_PINCH_RADIUS = 220.0;
    private static final double PINCH_HYSTERESIS = 20.0;       /* ~0.86 mm spread commits pinch */
    private static final double PINCH_DOMINANCE_RATIO = 0.60;  /* live pinches 0.97..2.26 vs swipes <=0.24 */
    private static final double PINCH_HOLD_DELTA = 12.0;       /* don't steal a developing pinch into swipe */
    private static final double PINCH_EXP = 1.65;

    /* Dynamic CV targets (Tier 2): packed [cx, cy, halfW, halfH] per target. */
    private static final int MAX_DYNAMIC_TARGETS = 24;
    private final int[] dynTargets = new int[MAX_DYNAMIC_TARGETS * 4];
    private int dynTargetCount;

    private final int width, height, pad;
    private final boolean rightDock;
    private final Output output;
    /* Precomputed Tier 1 Dock geometry (zero per-sample allocation on J9 -Xint). */
    private final int dockX, dockHalf, dockBox;
    private final int dockY0, dockY1, dockY2, dockY3;

    /* Sub-pixel raw cursor state. */
    private double fx, fy;
    private int x, y;

    /* 1-finger tracking state (zero-lag linear) + staggered 1F->2F rewind anchor. */
    private int downPadX, downPadY, prevPadX, prevPadY;
    private long prevTime, lastMoveTime;
    private boolean movedPastDeadzone;
    private double microRemX, microRemY;
    private boolean cvMagnetEnabled = true;
    private double strokeDownFx, strokeDownFy;
    private long strokeDownTime;
    private boolean strokeDownValid;

    /* Ring buffer for pre-knob-push rewind (anti-squish). */
    private final long[] histT = new long[HIST_SIZE];
    private final double[] histFx = new double[HIST_SIZE];
    private final double[] histFy = new double[HIST_SIZE];
    private int histHead, histCount;

    /* Knob click-lock & post-release un-squish state. */
    private boolean knobHeld, knobDragUnlocked;
    private int knobLockPadX, knobLockPadY;
    private long knobDownTime;
    private long postKnobLockUntil;
    private int postKnobLockPadX, postKnobLockPadY;

    /* 2-finger tracking state (with incremental wall-safe swipe tracking). */
    private int originX, originY, swipeOriginX, swipeOriginY, startPadX, startPadY;
    private double swipeCurFx, swipeCurFy;
    private int swipePrevPadX, swipePrevPadY;
    private boolean pairInput;
    private int halfX, halfY;
    private int p2BaseDist, p2RefDist, p2Mode;
    private long p2StartTime, p2SettleMs;
    private boolean p2Zooming;

    /* Contact state. */
    private int fingers, sent, firstX, firstY, secondX, secondY;
    private boolean blocked;

    /* Capture magnetism state (Tier 1 Dock & Tier 2 iOS Component Contours). */
    private boolean capActive, capIsDock;
    private int capCx, capCy, capHw, capHh, capBoxW, capBoxH;
    private double capPadDx, capPadDy; /* raw pad travel accumulated while captured */
    private boolean escapeSuppress;    /* prevents re-capturing same wide pill after budget exit */
    private int escCx, escCy, escHw, escHh;
    private int magX, magY, magW, magH;
    private boolean magActive;

    /* Reusable scratch for target lookup (zero per-sample allocation). */
    private final int[] hitOut = new int[7];

    public PadGestures(int w, int h, int resolution, boolean rhd, Output out) {
        width = w; height = h; pad = resolution; rightDock = rhd; output = out;
        int dx = w * 52 / 1024;
        dockX = rhd ? (w - 1 - dx) : dx;
        dockHalf = Math.max(26, w * 36 / 1024);
        dockBox = Math.max(44, w * 64 / 1024);
        dockY0 = h * 166 / 480;
        dockY1 = h * 240 / 480;
        dockY2 = h * 314 / 480;
        dockY3 = h * 427 / 480;
        fx = w / 2.0; fy = h / 2.0;
        x = w / 2; y = h / 2;
        updateMagnet();
    }

    private static int clip(int v, int max) { return Math.max(0, Math.min(max, v)); }
    private static int clipRange(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
    private static double clipD(double v, double max) { return v < 0.0 ? 0.0 : (v > max ? max : v); }

    public int x() { return magActive ? magX : x; }
    public int y() { return magActive ? magY : y; }
    public int rawX() { return x; }
    public int rawY() { return y; }
    public boolean magnetActive() { return magActive; }
    public int magnetWidth() { return magActive ? magW : 0; }
    public int magnetHeight() { return magActive ? magH : 0; }
    public boolean touching() { return fingers > 0 && !blocked; }
    public boolean isTwoFingers() { return fingers == 2 && !blocked; }
    public boolean isCoasting() { return false; }
    public boolean knobHeld() { return knobHeld; }

    /** Enable/disable Tier 2 CV UI magnetism (MMI setting; Tier 1 Dock stays always on). */
    public void setCvMagnetEnabled(boolean enabled) {
        cvMagnetEnabled = enabled;
        if (!enabled) {
            dynTargetCount = 0;
            if (capActive && !capIsDock) capActive = false;
            escapeSuppress = false;
        }
        updateMagnet();
    }

    public boolean isCvMagnetEnabled() { return cvMagnetEnabled; }

    /**
     * Install Tier 2 CV-detected UI targets: rects has count*4 ints
     * [cx, cy, halfW, halfH] in viewport pixel coordinates.
     */
    public void setDynamicTargets(int[] rects, int count) {
        if (!cvMagnetEnabled) {
            dynTargetCount = 0;
            if (capActive && !capIsDock) capActive = false;
            escapeSuppress = false;
            updateMagnet();
            return;
        }
        int n = (rects == null || count <= 0) ? 0 : Math.min(count, MAX_DYNAMIC_TARGETS);
        if (rects != null && n * 4 > rects.length) n = rects.length / 4;
        for (int i = 0; i < n * 4; i++) dynTargets[i] = rects[i];
        dynTargetCount = n;
        updateMagnet();
    }

    /**
     * Look up best magnetic target containing (px, py).
     * Populates hitOut: [0]=isDock(1/0), [1]=cx, [2]=cy, [3]=hw, [4]=hh, [5]=boxW, [6]=boxH.
     */
    private boolean findTargetAt(int px, int py) {
        /* Tier 1: exact iOS 26.6.2 CarPlay Dock (always highest priority, LHD & RHD). */
        if (Math.abs(px - dockX) <= dockHalf) {
            int bestY = -1;
            int bestDist = dockHalf + 1;
            int d0 = Math.abs(py - dockY0); if (d0 <= dockHalf && d0 < bestDist) { bestDist = d0; bestY = dockY0; }
            int d1 = Math.abs(py - dockY1); if (d1 <= dockHalf && d1 < bestDist) { bestDist = d1; bestY = dockY1; }
            int d2 = Math.abs(py - dockY2); if (d2 <= dockHalf && d2 < bestDist) { bestDist = d2; bestY = dockY2; }
            int d3 = Math.abs(py - dockY3); if (d3 <= dockHalf && d3 < bestDist) { bestDist = d3; bestY = dockY3; }
            if (bestY >= 0) {
                hitOut[0] = 1;
                hitOut[1] = dockX;
                hitOut[2] = bestY;
                hitOut[3] = dockHalf;
                hitOut[4] = dockHalf;
                hitOut[5] = dockBox;
                hitOut[6] = dockBox;
                return true;
            }
        }

        if (!cvMagnetEnabled || dynTargetCount == 0) return false;

        /* Tier 2: strictly inside-only iOS contour targets; smallest area (leaf button) wins!
         * Ignore any Tier 2 box overlapping the Dock column (Tier 1 owns Dock on LHD & RHD). */
        int bestI = -1;
        int bestArea = Integer.MAX_VALUE;
        double bestScore = 1.0e9;
        for (int i = 0; i < dynTargetCount; i++) {
            int o = i * 4;
            int cx = dynTargets[o];
            int hw = dynTargets[o + 2];
            if (hw < 12 || Math.abs(cx - dockX) <= dockHalf + 16) continue;
            int dx = Math.abs(px - cx);
            if (dx > hw) continue;
            int cy = dynTargets[o + 1];
            int hh = dynTargets[o + 3];
            if (hh < 12) continue;
            int dy = Math.abs(py - cy);
            if (dy > hh) continue;
            int area = hw * hh;
            double score = (double)(dx * dx) / (double)(hw * hw)
                         + (double)(dy * dy) / (double)(hh * hh);
            if (area < bestArea || (area == bestArea && score < bestScore)) {
                bestArea = area;
                bestScore = score;
                bestI = i;
            }
        }
        if (bestI >= 0) {
            int o = bestI * 4;
            int cx = dynTargets[o];
            int cy = dynTargets[o + 1];
            int hw = dynTargets[o + 2];
            int hh = dynTargets[o + 3];
            hitOut[0] = 0;
            hitOut[1] = cx;
            hitOut[2] = cy;
            hitOut[3] = hw;
            hitOut[4] = hh;
            hitOut[5] = Math.min(236, hw * 2 + 6);
            hitOut[6] = Math.min(140, hh * 2 + 6);
            return true;
        }
        return false;
    }

    /** Re-verify an active Tier 2 capture against current dynTargets[] (includes size matching
     *  so an enclosing container cannot steal an already-captured leaf button on CV jitter). */
    private boolean refreshCapturedDynamicTarget() {
        if (!cvMagnetEnabled || dynTargetCount == 0) return false;
        int bestI = -1;
        int bestScore = Integer.MAX_VALUE;
        for (int i = 0; i < dynTargetCount; i++) {
            int o = i * 4;
            int cx = dynTargets[o];
            int cy = dynTargets[o + 1];
            int hw = dynTargets[o + 2];
            int hh = dynTargets[o + 3];
            if (hw < 12 || hh < 12) continue;
            int cd = Math.abs(cx - capCx) + Math.abs(cy - capCy);
            int sd = Math.abs(hw - capHw) + Math.abs(hh - capHh);
            if (cd <= 28 && sd <= 24) {
                int score = cd + sd;
                if (score < bestScore) {
                    bestScore = score;
                    bestI = i;
                }
            }
        }
        if (bestI < 0) return false;
        int o = bestI * 4;
        capCx = dynTargets[o];
        capCy = dynTargets[o + 1];
        capHw = dynTargets[o + 2];
        capHh = dynTargets[o + 3];
        capBoxW = Math.min(236, capHw * 2 + 6);
        capBoxH = Math.min(140, capHh * 2 + 6);
        return true;
    }

    private void latchCaptureFromHit() {
        capActive = true;
        capIsDock = (hitOut[0] != 0);
        capCx = hitOut[1];
        capCy = hitOut[2];
        capHw = hitOut[3];
        capHh = hitOut[4];
        capBoxW = hitOut[5];
        capBoxH = hitOut[6];
        capPadDx = 0.0;
        capPadDy = 0.0;
    }

    /**
     * Non-sticky Capture Magnetism:
     *  - Captures immediately when raw cursor enters a verified Tier 1 Dock or Tier 2 iOS button.
     *  - Never slows down cursor travel (1.0x linear motion inside targets).
     *  - Releases cleanly when raw cursor exits tight +8 px hysteresis margin OR pad travel
     *    inside a wide pill exceeds ~7.9 mm (suppressing re-capture of that same pill until exit).
     *  - On exit, immediately hops if raw cursor entered an adjacent target.
     */
    private void updateMagnet() {
        magActive = false;
        magX = x; magY = y; magW = 0; magH = 0;
        if (fingers == 2 || knobHeld) {
            capActive = false;
            escapeSuppress = false;
            return;
        }

        if (escapeSuppress) {
            if (Math.abs(x - escCx) > escHw || Math.abs(y - escCy) > escHh) {
                escapeSuppress = false;
            }
        }

        if (capActive) {
            if (!capIsDock && !refreshCapturedDynamicTarget()) {
                capActive = false;
            } else {
                double padTravel = Math.sqrt(capPadDx * capPadDx + capPadDy * capPadDy);
                boolean outOfBox = Math.abs(x - capCx) > capHw + MAGNET_HYST_PX
                                || Math.abs(y - capCy) > capHh + MAGNET_HYST_PX;
                boolean outOfPadBudget = (capHw > 45 || capHh > 45)
                                      && padTravel >= MAGNET_MAX_ESCAPE_PAD;
                if (outOfBox || outOfPadBudget) {
                    if (outOfPadBudget && !outOfBox) {
                        escapeSuppress = true;
                        escCx = capCx; escCy = capCy; escHw = capHw; escHh = capHh;
                    }
                    capActive = false;
                    /* Neighbour hop: if we crossed straight into a different target, capture it. */
                    if (outOfBox && findTargetAt(x, y)) {
                        latchCaptureFromHit();
                    }
                }
            }
        } else {
            if (findTargetAt(x, y)) {
                boolean sameSuppressed = escapeSuppress
                    && Math.abs(hitOut[1] - escCx) <= 20 && Math.abs(hitOut[2] - escCy) <= 20;
                if (!sameSuppressed) {
                    latchCaptureFromHit();
                }
            }
        }

        if (capActive) {
            int maxParX = clipRange(capHw / 6, 4, 12);
            int maxParY = clipRange(capHh / 6, 4, 10);
            int parX = clipRange((x - capCx) / 8, -maxParX, maxParX);
            int parY = clipRange((y - capCy) / 8, -maxParY, maxParY);
            magX = clip(capCx + parX, width - 1);
            magY = clip(capCy + parY, height - 1);
            magW = capBoxW;
            magH = capBoxH;
            magActive = true;
        }
    }

    private void recordHistory(long now) {
        histT[histHead] = now;
        histFx[histHead] = fx;
        histFy[histHead] = fy;
        histHead = (histHead + 1) % HIST_SIZE;
        if (histCount < HIST_SIZE) histCount++;
    }

    public void cancel() {
        release();
        knobHeld = false;
        knobDragUnlocked = false;
        postKnobLockUntil = 0L;
        strokeDownValid = false;
        if (fingers != 0) blocked = true;
        microRemX = 0.0; microRemY = 0.0;
        histCount = 0;
        escapeSuppress = false;
        p2Zooming = false; p2BaseDist = 0; p2RefDist = 0; p2Mode = P2_UNDECIDED;
        updateMagnet();
    }

    /**
     * Soft resting-finger timeout (replaces hard cancel on 3 s idle):
     * releases non-knob contacts and clears motion state WITHOUT setting blocked=true,
     * so moving a parked finger immediately re-wakes the cursor!
     */
    public void softTimeout() {
        if (!knobHeld) release();
        fingers = 0;
        movedPastDeadzone = false;
        strokeDownValid = false;
        microRemX = 0.0; microRemY = 0.0;
        histCount = 0;
        escapeSuppress = false;
        p2Zooming = false; p2BaseDist = 0; p2RefDist = 0; p2Mode = P2_UNDECIDED;
        updateMagnet();
    }

    private void release() {
        if (sent != 0) {
            int old = sent;
            sent = 0;
            output.touch(0, firstX, firstY, secondX, secondY, old == 2);
        }
    }

    private void contact(int count, int ax, int ay, int bx, int by) {
        firstX = ax; firstY = ay; secondX = bx; secondY = by; sent = count;
        output.touch(count, ax, ay, bx, by, count == 2);
    }

    /** Periodic tick (no-op with constant linear pointer — zero coasting, zero velocity lag). */
    public boolean tick(long now) {
        return false;
    }

    /**
     * Physical rotary push button (DDS_SELECT) pressed while cursor is visible.
     * Uses exact center when captured on a magnetic target, or unbounded-age
     * ~65+ ms pre-push rewind when uncaptured (works even after resting finger!),
     * and locks drag until intentional ~2 mm motion.
     */
    public boolean knobDown() {
        return knobDown(lastMoveTime > 0L ? lastMoveTime : prevTime);
    }

    public boolean knobDown(long now) {
        if (fingers == 2 || knobHeld) return false;
        postKnobLockUntil = 0L;

        int tx, ty;
        if (capActive) {
            /* Dead-center of captured Dock / iOS contour target (zero corner drift!). */
            tx = capCx;
            ty = capCy;
        } else {
            tx = x;
            ty = y;
            /* Pre-push rewind: pick newest entry with age >= 65 ms (NO upper age bound so
             * resting a finger for 300+ ms before pressing still erases squish!), falling
             * back to oldest entry if all are younger. Skip if travel > 45 px (fast move). */
            if (fingers == 1 && histCount > 0 && now > 0L) {
                double rFx = fx, rFy = fy;
                boolean found = false;
                for (int k = 0; k < histCount; k++) {
                    int idx = (histHead - 1 - k + HIST_SIZE) % HIST_SIZE;
                    long age = now - histT[idx];
                    if (age >= REWIND_MIN_MS) {
                        rFx = histFx[idx];
                        rFy = histFy[idx];
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    int oldestIdx = (histHead - histCount + HIST_SIZE) % HIST_SIZE;
                    rFx = histFx[oldestIdx];
                    rFy = histFy[oldestIdx];
                    found = true;
                }
                if (found) {
                    double dxR = fx - rFx;
                    double dyR = fy - rFy;
                    if (Math.sqrt(dxR * dxR + dyR * dyR) <= REWIND_MAX_TRAVEL_PX) {
                        tx = clip((int)Math.round(rFx), width - 1);
                        ty = clip((int)Math.round(rFy), height - 1);
                    }
                }
            }
        }

        fx = tx; fy = ty; x = tx; y = ty;
        knobHeld = true;
        knobDragUnlocked = false;
        knobDownTime = now;
        knobLockPadX = prevPadX;
        knobLockPadY = prevPadY;
        capActive = false;
        escapeSuppress = false;
        updateMagnet();
        contact(1, tx, ty, 0, 0);
        return true;
    }

    /** Physical rotary push button (DDS_SELECT) released. */
    public boolean knobUp() {
        return knobUp(prevTime);
    }

    public boolean knobUp(long now) {
        if (!knobHeld) return false;
        knobHeld = false;
        knobDragUnlocked = false;
        microRemX = 0.0; microRemY = 0.0;
        /* Brief post-release un-squish guard absorbs finger rebound as knob rises. */
        if (now > 0L && fingers == 1) {
            postKnobLockUntil = now + POST_KNOB_LOCK_MS;
            postKnobLockPadX = prevPadX;
            postKnobLockPadY = prevPadY;
        } else {
            postKnobLockUntil = 0L;
        }
        release();
        updateMagnet();
        return true;
    }

    /**
     * Hardware TOUCH_PAD_TAPPED / DOUBLETAPPED: wake-only.
     * Never clicks and never moves the cursor.
     */
    public boolean hardwareTap(long now) {
        if (blocked || fingers > 1) return false;
        microRemX = 0.0; microRemY = 0.0;
        updateMagnet();
        return true;
    }

    public void sample(int count, int px, int py, int distance, int angle, boolean palm, long now) {
        if (count == 0) {
            if (!knobHeld) {
                release();
                /* Re-center raw cursor inside captured magnet target on lift so the next
                 * stroke escapes immediately instead of dragging hidden rawX across Dock. */
                if (capActive) {
                    fx = capCx; fy = capCy;
                    x = capCx; y = capCy;
                    capPadDx = 0.0; capPadDy = 0.0;
                }
            }
            fingers = 0; blocked = false;
            movedPastDeadzone = false;
            strokeDownValid = false;
            postKnobLockUntil = 0L;
            microRemX = 0.0; microRemY = 0.0;
            histCount = 0;
            p2Zooming = false; p2BaseDist = 0; p2RefDist = 0; p2Mode = P2_UNDECIDED;
            updateMagnet();
            return;
        }
        if (palm || count < 0 || count > 2) {
            cancel(); blocked = true; fingers = count; return;
        }
        if (blocked) return;

        /* Clamp slight circular-bevel overruns instead of bricking the gesture. */
        px = clip(px, pad - 1);
        py = clip(py, pad - 1);

        if (count != fingers) {
            postKnobLockUntil = 0L;
            if (fingers == 2) {
                /* Lifting one finger of a 2-finger gesture must never jump or click. */
                cancel();
                return;
            }
            if (count == 2) {
                if (knobHeld) knobUp(now);
                /* Staggered 2-finger landing (74% of live 2F strokes start as 1F for 1..180ms):
                 * rewind any accidental 1F cursor drift back to stroke start! */
                boolean staggered = (fingers == 1 && strokeDownValid
                    && now >= strokeDownTime && (now - strokeDownTime) <= P2_STAGGER_REWIND_MS);
                if (staggered) {
                    fx = strokeDownFx; fy = strokeDownFy;
                    x = clip((int)Math.round(fx), width - 1);
                    y = clip((int)Math.round(fy), height - 1);
                    updateMagnet();
                }
                p2SettleMs = (staggered && (now - strokeDownTime) >= 30L)
                    ? P2_STAGGER_SETTLE_MS : P2_SETTLE_MS;
                strokeDownValid = false;
                int snappedX = x();
                int snappedY = y();
                fx = snappedX; fy = snappedY; x = snappedX; y = snappedY;
                originX = x; originY = y;
                swipeOriginX = originX;
                swipeOriginY = originY;
                startPadX = px; startPadY = py;
                swipePrevPadX = px; swipePrevPadY = py;
                pairInput = output.hasPairInput();
                halfX = halfY = 0;
                p2Zooming = false;
                p2Mode = P2_UNDECIDED;
                p2StartTime = now;
                p2BaseDist = distance > 0 ? distance : 0;
                p2RefDist = p2BaseDist;
                fingers = 2;
                updateMagnet();
                return;
            } else {
                /* 1-finger touch-down: wake cursor at current position with zero movement. */
                downPadX = px; downPadY = py;
                prevPadX = px; prevPadY = py;
                prevTime = now;
                movedPastDeadzone = false;
                microRemX = 0.0; microRemY = 0.0;
                histCount = 0;
                if (!knobHeld) {
                    strokeDownFx = fx;
                    strokeDownFy = fy;
                    strokeDownTime = now;
                    strokeDownValid = true;
                } else {
                    strokeDownValid = false;
                }
                /* Always re-anchor click-lock on a fresh touch-down while knob is held. */
                if (knobHeld && !knobDragUnlocked) {
                    knobLockPadX = px;
                    knobLockPadY = py;
                }
                fingers = 1;
                updateMagnet();
                return;
            }
        }

        if (count == 1) {
            /* Brief post-knob-release un-squish guard: ignore small rebound for 110 ms. */
            if (!knobHeld && postKnobLockUntil > 0L) {
                double pdx = (double)(px - postKnobLockPadX);
                double pdy = (double)(py - postKnobLockPadY);
                if (now < postKnobLockUntil && Math.sqrt(pdx * pdx + pdy * pdy) < POST_KNOB_UNLOCK_PAD) {
                    prevPadX = px; prevPadY = py; prevTime = now;
                    return;
                }
                postKnobLockUntil = 0L;
            }

            if (knobHeld && !knobDragUnlocked) {
                double ldx = (double)(px - knobLockPadX);
                double ldy = (double)(py - knobLockPadY);
                double lockDist = Math.sqrt(ldx * ldx + ldy * ldy);
                boolean unlocked = (lockDist >= KNOB_DRAG_UNLOCK_PAD)
                    || (now >= knobDownTime && (now - knobDownTime) >= KNOB_DRAG_HOLD_MS
                        && lockDist >= KNOB_DRAG_HOLD_PAD);
                if (!unlocked) {
                    prevPadX = px; prevPadY = py; prevTime = now;
                    return;
                }
                knobDragUnlocked = true;
                movedPastDeadzone = true;
                microRemX = 0.0; microRemY = 0.0;
                prevPadX = px; prevPadY = py; prevTime = now;
                return;
            }

            if (!movedPastDeadzone) {
                double ddx = (double)(px - downPadX);
                double ddy = (double)(py - downPadY);
                if (Math.sqrt(ddx * ddx + ddy * ddy) < DEADZONE_PAD) {
                    prevPadX = px; prevPadY = py; prevTime = now;
                    return;
                }
                /* Crossed deadzone: anchor at current sample so cursor never jumps. */
                movedPastDeadzone = true;
                microRemX = 0.0; microRemY = 0.0;
                prevPadX = px; prevPadY = py; prevTime = now;
                recordHistory(now);
                return;
            }

            int rawDx = px - prevPadX;
            int rawDy = py - prevPadY;
            prevPadX = px; prevPadY = py; prevTime = now;
            if (rawDx == 0 && rawDy == 0) {
                microRemX = 0.0; microRemY = 0.0;
                return;
            }

            lastMoveTime = now;

            /* Zero-lag constant linear 1:1 displacement:
             * Only damp tiny <=2.5 u sensor tremor; normal moves pass straight through 1:1! */
            double stepDist = Math.sqrt((double)rawDx * rawDx + (double)rawDy * rawDy);
            double stepDx, stepDy;
            if (stepDist <= MICRO_JITTER_PAD) {
                double tx = microRemX + rawDx;
                double ty = microRemY + rawDy;
                stepDx = tx * MICRO_JITTER_ALPHA;
                stepDy = ty * MICRO_JITTER_ALPHA;
                microRemX = tx - stepDx;
                microRemY = ty - stepDy;
            } else {
                stepDx = rawDx + microRemX;
                stepDy = rawDy + microRemY;
                microRemX = 0.0;
                microRemY = 0.0;
            }

            if (capActive && !knobHeld) {
                capPadDx += rawDx;
                capPadDy += rawDy;
            }

            double scale = ((double)width / (double)pad) * CONST_GAIN;
            fx = clipD(fx + stepDx * scale, (double)(width - 1));
            fy = clipD(fy + stepDy * scale, (double)(height - 1));
            x = (int)Math.round(fx);
            y = (int)Math.round(fy);

            recordHistory(now);
            updateMagnet();

            if (knobHeld) {
                int cx = x(), cy = y();
                if (sent == 0 || cx != firstX || cy != firstY) {
                    contact(1, cx, cy, 0, 0);
                }
            }
            return;
        }

        /* 2-finger gesture disambiguation: Swipe/Scroll/Pan (1-contact) vs Pinch-to-Zoom (2-contact). */
        /* Landing settle window: re-anchor BOTH centroid and span baseline while fingers flatten
         * (32 ms on direct 2F landing, 16 ms when staggered from 1F->2F). */
        if (p2Mode == P2_UNDECIDED && now >= p2StartTime && (now - p2StartTime) < p2SettleMs) {
            startPadX = px;
            startPadY = py;
            swipePrevPadX = px;
            swipePrevPadY = py;
            if (distance > 0) {
                p2BaseDist = distance;
                p2RefDist = distance;
            }
            return;
        }

        int rawDx = px - startPadX;
        int rawDy = py - startPadY;
        double centerMove = Math.sqrt((double)rawDx * rawDx + (double)rawDy * rawDy);

        if (distance > 0 && p2BaseDist <= 0) {
            p2BaseDist = distance;
            p2RefDist = distance;
        }
        int deltaDist = (distance > 0 && p2BaseDist > 0) ? Math.abs(distance - p2BaseDist) : 0;

        if (p2Mode == P2_UNDECIDED) {
            if (pairInput && deltaDist >= PINCH_HYSTERESIS
                && (double)deltaDist > PINCH_DOMINANCE_RATIO * centerMove) {
                p2Mode = P2_PINCH;
                p2Zooming = true;
                p2RefDist = distance;
                /* Anchor pinch inside open map canvas (never over dock or right-edge map buttons). */
                originX = clipRange(originX, 240, width - 240);
                originY = clipRange(originY, 130, height - 110);
            } else if (centerMove >= SWIPE_ENGAGE_PAD
                && !(pairInput && deltaDist >= PINCH_HOLD_DELTA
                    && (double)deltaDist > 0.55 * centerMove)) {
                p2Mode = P2_SWIPE;
                /* 3-way smart origin for 45 mm pad:
                 *  - Clear horizontal flick -> side runway for Home page flip
                 *  - Clear vertical scroll  -> top/bottom runway (top >= 115 below nav bar)
                 *  - Diagonal / map pan     -> safe center for 4-way panning without wall-pin! */
                int adx = Math.abs(rawDx);
                int ady = Math.abs(rawDy);
                if (adx * 10 >= ady * 16) {
                    swipeOriginX = (rawDx < 0) ? (width - 150) : 150;
                    swipeOriginY = clipRange(originY, 120, height - 100);
                } else if (ady * 10 >= adx * 16) {
                    swipeOriginX = clipRange(originX, 200, width - 160);
                    swipeOriginY = (rawDy < 0) ? (height - 75) : 115;
                } else {
                    swipeOriginX = clipRange(width / 2 + 40, 200, width - 200);
                    swipeOriginY = clipRange(height / 2 + 10, 120, height - 120);
                }
                swipeCurFx = swipeOriginX;
                swipeCurFy = swipeOriginY;
                swipePrevPadX = startPadX;
                swipePrevPadY = startPadY;
                contact(1, swipeOriginX, swipeOriginY, 0, 0);
            } else {
                return;
            }
        }

        if (p2Mode == P2_SWIPE) {
            /* Incremental wall-safe swipe/pan: clamping per-step ensures reversing direction
             * off a screen edge moves immediately with zero dead-air lag. */
            int stepDx = px - swipePrevPadX;
            int stepDy = py - swipePrevPadY;
            swipePrevPadX = px;
            swipePrevPadY = py;
            double scale = (double)width / (double)pad;
            swipeCurFx = clipD(swipeCurFx + (double)stepDx * scale * SWIPE_GAIN_X, (double)(width - 1));
            swipeCurFy = clipD(swipeCurFy + (double)stepDy * scale * SWIPE_GAIN_Y, (double)(height - 1));
            int sx = (int)Math.round(swipeCurFx);
            int sy = (int)Math.round(swipeCurFy);
            if (sx != firstX || sy != firstY) contact(1, sx, sy, 0, 0);
            return;
        }

        int panDx = (int)Math.round((double)rawDx * ((double)width / (double)pad) * PAN_GAIN);
        int panDy = (int)Math.round((double)rawDy * ((double)width / (double)pad) * PAN_GAIN);
        int cx = clip(originX + panDx, width - 1);
        int cy = clip(originY + panDy, height - 1);
        updatePair(cx, cy, distance, angle);
    }

    private void updatePair(int cx, int cy, int distance, int angle) {
        if (distance > 0) {
            if (p2BaseDist <= 0) {
                p2BaseDist = distance;
                p2RefDist = distance;
            }
            double radius = BASE_PINCH_RADIUS;
            if (!p2Zooming) {
                int deltaDist = Math.abs(distance - p2BaseDist);
                if (deltaDist >= PINCH_HYSTERESIS) {
                    p2Zooming = true;
                    /* Anchor ratio at hysteresis boundary so transition has zero jump. */
                    p2RefDist = distance;
                }
            }
            if (p2Zooming && p2RefDist > 0) {
                double ratio = (double)Math.min(distance, pad * 2) / (double)p2RefDist;
                radius = BASE_PINCH_RADIUS * Math.pow(ratio, PINCH_EXP);
                if (radius < MIN_PINCH_RADIUS) radius = MIN_PINCH_RADIUS;
                if (radius > MAX_PINCH_RADIUS) radius = MAX_PINCH_RADIUS;
            }

            /* MU1316 TouchpadDebugController: angle unit = 1.5 degrees (0..119). */
            int normAngle = angle % 120;
            if (normAngle < 0) normAngle += 120;
            double radians = normAngle * (Math.PI / 120.0);
            int hx = (int)Math.round(radius * Math.cos(radians));
            int hy = (int)Math.round(radius * Math.sin(radians));
            /* Keep each HID slot on the nearest trajectory across an angle wrap. */
            if (hx * halfX + hy * halfY < 0) { hx = -hx; hy = -hy; }
            halfX = hx;
            halfY = hy;
        } else if (sent == 0) {
            return; /* First two-finger sample can lack separation. */
        }

        /* Edge-safe center clamping: preserve full virtual span near screen edges
         * so panning near the top/bottom/side never collapses fingers into a false zoom. */
        int absHx = Math.abs(halfX);
        int absHy = Math.abs(halfY);
        int vx = cx;
        int vy = cy;
        if (absHx * 2 < width) {
            if (vx < absHx) vx = absHx;
            else if (vx > width - 1 - absHx) vx = width - 1 - absHx;
        }
        if (absHy * 2 < height) {
            if (vy < absHy) vy = absHy;
            else if (vy > height - 1 - absHy) vy = height - 1 - absHy;
        }

        int ax = clip(vx - halfX, width - 1);
        int ay = clip(vy - halfY, height - 1);
        int bx = clip(vx + halfX, width - 1);
        int by = clip(vy + halfY, height - 1);
        if (sent == 0 || ax != firstX || ay != firstY || bx != secondX || by != secondY) {
            contact(2, ax, ay, bx, by);
        }
    }
}
