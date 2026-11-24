package com.luka.carplay.input;

/**
 * Audi B9 circular MMI touchpad (45 mm active, 1024x1024 logical, 22.76 u/mm) ->
 * CarPlay viewport gesture engine.  Java 1.4 / Foundation 1.1 compatible.
 *
 * UX contract (v4.1):
 *  - Capacitive tap/touch-down wakes the cursor without moving or clicking.
 *  - 1-finger movement uses linear ballistics tuned for 25-30 mm adult-finger
 *    strokes on the 45 mm circular pad, position-filtered 1-Euro smoothing
 *    with residual draining, smooth circular rim bevel ramp (380..460 u), and
 *    exact-integral ~150 ms flick coasting with swept target capture.
 *  - Capture magnetism (Tier 1 CarPlay Dock + Tier 2 leaf-CV UI boxes) centers
 *    the morphed highlight squarely on the button with scaled parallax, applies
 *    gentle stickiness ONLY on compact targets (<= 45 px half-width), bounds
 *    escape to ~6.6 mm (150 u) on wide buttons, supports neighbour hop, and
 *    clicks dead-center on physical knob press.
 *  - Physical rotary knob push (knobDown / knobUp) includes unbounded-age
 *    ~85 ms pre-push rewind (works after resting finger too!), anti-squish
 *    click-lock (~2 mm threshold), post-release 110 ms un-squish guard, and
 *    controlled knob-drag gain (<= 0.80x).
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
     * Adult index finger patch ~14 mm -> usable 1-finger stroke ~25-30 mm. */
    private static final double DEADZONE_PAD = 14.0;         /* ~0.62 mm wake-tap guard */
    private static final double V_LOW_UPS = 228.0;           /* ~10 mm/s precision ceiling */
    private static final double V_HIGH_UPS = 2048.0;         /* ~90 mm/s brisk flick floor */
    private static final double GAIN_MIN = 0.30;             /* ~6.8 px/mm crisp slow aim */
    private static final double GAIN_MAX = 1.50;             /* ~34 px/mm full-screen flick */
    private static final double KNOB_DRAG_GAIN_MAX = 0.80;   /* smooth map drag / scrubber */
    private static final double RIM_RAMP_START = 380.0;      /* start gentle bevel ramp */
    private static final double RIM_RAMP_END = 460.0;        /* outer bevel full damp */
    private static final double RIM_SLOW_DAMP = 0.72;        /* calm bevel centroid jitter */
    private static final double RIM_SLOW_SPEED = 500.0;

    /* Capture magnetism tuning (iPadOS-style target lock + bounded escape + hop). */
    private static final double MAGNET_CAPTURE_SPEED = 750.0;  /* ~33 mm/s max capture speed */
    private static final double MAGNET_ESCAPE_SPEED = 1100.0;  /* ~48 mm/s instant flick escape */
    private static final double MAGNET_COMPACT_STICKY = 0.75;  /* gentle hold ONLY on compact <=45px */
    private static final double MAGNET_MAX_ESCAPE_PAD = 150.0; /* ~6.6 mm max travel to exit wide pill */

    /* Exact-integral coasting inertia on brisk 1-finger flick lift (~150 ms). */
    private static final double COAST_MIN_SPEED_PX = 520.0;    /* engage only on deliberate flicks */
    private static final double COAST_MIN_GAIN_UPS = 550.0;    /* EMA guard against lift-off twitch */
    private static final double COAST_MAX_SPEED_PX = 2400.0;
    private static final double COAST_STOP_SPEED_PX = 85.0;
    private static final double COAST_CAPTURE_SPEED_PX = 650.0;
    private static final double COAST_TAU_SEC = 0.065;         /* half-life ~45 ms */

    /* Anti-squish knob click-lock, unbounded-age pre-push rewind & post-click un-squish. */
    private static final int HIST_SIZE = 16;                   /* covers >150 ms even at 100 Hz */
    private static final long REWIND_MIN_MS = 65L;
    private static final double REWIND_MAX_TRAVEL_PX = 45.0;   /* don't yank fast move-then-press */
    private static final double KNOB_DRAG_UNLOCK_PAD = 45.0;   /* ~2.0 mm intentional drag */
    private static final long KNOB_DRAG_HOLD_MS = 180L;
    private static final double KNOB_DRAG_HOLD_PAD = 16.0;
    private static final long POST_KNOB_LOCK_MS = 110L;        /* absorb button-up finger rebound */
    private static final double POST_KNOB_UNLOCK_PAD = 20.0;

    /* 2-finger gesture disambiguation (dual adult fingers ~28 mm -> ~15 mm stroke). */
    private static final int P2_UNDECIDED = 0;
    private static final int P2_SWIPE = 1;
    private static final int P2_PINCH = 2;
    private static final long P2_SETTLE_MS = 32L;              /* unconditional 2-frame settle */
    private static final double SWIPE_ENGAGE_PAD = 18.0;       /* ~0.8 mm move commits swipe */
    private static final double SWIPE_GAIN_X = 2.2;            /* 15 mm -> ~750 px Home page flip */
    private static final double SWIPE_GAIN_Y = 1.1;            /* 15 mm -> ~375 px smooth list scroll */
    private static final double PAN_GAIN = 1.35;
    private static final double BASE_PINCH_RADIUS = 80.0;      /* 160 px virtual span */
    private static final double MIN_PINCH_RADIUS = 22.0;
    private static final double MAX_PINCH_RADIUS = 215.0;
    private static final double PINCH_HYSTERESIS = 28.0;       /* ~1.2 mm spread commits pinch */
    private static final double PINCH_EXP = 1.35;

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

    /* 1-finger tracking + position-filtered 1-Euro state. */
    private int downPadX, downPadY, prevPadX, prevPadY;
    private long prevTime, lastMoveTime;
    private boolean movedPastDeadzone;
    private double rawAccumX, rawAccumY, filtPosX, filtPosY;
    private double filtSpeed, gainSpeed;
    private double lastVelPxX, lastVelPxY;
    private boolean cvMagnetEnabled = true;

    /* Coasting inertia state. */
    private boolean coastActive;
    private double coastVx, coastVy;
    private long coastLastTime;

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

    /* 2-finger tracking state. */
    private int originX, originY, swipeOriginX, swipeOriginY, startPadX, startPadY;
    private boolean pairInput;
    private int halfX, halfY;
    private int p2BaseDist, p2RefDist, p2Mode;
    private long p2StartTime;
    private boolean p2Zooming;

    /* Contact state. */
    private int fingers, sent, firstX, firstY, secondX, secondY;
    private boolean blocked;

    /* Capture magnetism state (Tier 1 Dock & Tier 2 CV leaf targets). */
    private boolean capActive, capIsDock;
    private int capCx, capCy, capHw, capHh, capBoxW, capBoxH;
    private double capPadDx, capPadDy; /* raw pad travel accumulated while captured */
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
    public boolean isCoasting() { return coastActive; }
    public boolean knobHeld() { return knobHeld; }

    /** Enable/disable Tier 2 CV UI magnetism (MMI setting; Tier 1 Dock stays always on). */
    public void setCvMagnetEnabled(boolean enabled) {
        cvMagnetEnabled = enabled;
        if (!enabled) {
            dynTargetCount = 0;
            if (capActive && !capIsDock) capActive = false;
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
            updateMagnet();
            return;
        }
        int n = (rects == null || count <= 0) ? 0 : Math.min(count, MAX_DYNAMIC_TARGETS);
        if (rects != null && n * 4 > rects.length) n = rects.length / 4;
        for (int i = 0; i < n * 4; i++) dynTargets[i] = rects[i];
        dynTargetCount = n;
        updateMagnet();
    }

    /** Linear ballistic gain ramp tuned for 25-30 mm single-finger strokes. */
    private static double ballisticGain(double speedUps) {
        double t = (speedUps - V_LOW_UPS) / (V_HIGH_UPS - V_LOW_UPS);
        if (t <= 0.0) return GAIN_MIN;
        if (t >= 1.0) return GAIN_MAX;
        return GAIN_MIN + (GAIN_MAX - GAIN_MIN) * t;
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

        /* Tier 2: strictly inside-only CV targets; smallest area (leaf button) wins!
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
            hitOut[5] = Math.min(220, hw * 2 + 6);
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
        capBoxW = Math.min(220, capHw * 2 + 6);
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
     * Capture magnetism:
     *  - Captures on entry when speed <= MAGNET_CAPTURE_SPEED (750 u/s).
     *  - Stays captured until raw cursor exits hysteresis margin (+clamp(h/5, 10..16) px),
     *    OR pad travel inside capture exceeds ~6.6 mm (150 u, preventing traps on wide pills),
     *    OR user flicks briskly (> MAGNET_ESCAPE_SPEED = 1100 u/s).
     *  - On exit, immediately hops if raw cursor entered an adjacent target.
     *  - Visual position stays centered on (capCx, capCy) with scaled parallax so the
     *    morphed highlight NEVER hangs off a button corner yet still shows push feedback!
     */
    private void updateMagnet() {
        magActive = false;
        magX = x; magY = y; magW = 0; magH = 0;
        if (fingers == 2 || knobHeld) {
            capActive = false;
            return;
        }
        if (coastActive) {
            double cSpeed = Math.sqrt(coastVx * coastVx + coastVy * coastVy);
            if (cSpeed > COAST_CAPTURE_SPEED_PX) {
                capActive = false;
                return;
            }
        }

        if (capActive) {
            if (!capIsDock && !refreshCapturedDynamicTarget()) {
                capActive = false;
            } else if (!coastActive && gainSpeed > MAGNET_ESCAPE_SPEED) {
                capActive = false;
            } else {
                int padX = clipRange(capHw / 5, 10, 16);
                int padY = clipRange(capHh / 5, 10, 16);
                double padTravel = Math.sqrt(capPadDx * capPadDx + capPadDy * capPadDy);
                boolean outOfBox = Math.abs(x - capCx) > capHw + padX
                                || Math.abs(y - capCy) > capHh + padY;
                boolean outOfPadBudget = (capHw > 45 || capHh > 45)
                                      && padTravel >= MAGNET_MAX_ESCAPE_PAD;
                if (outOfBox || outOfPadBudget) {
                    capActive = false;
                    /* Neighbour hop: if we crossed straight into a different target, capture it. */
                    if (outOfBox && gainSpeed <= MAGNET_CAPTURE_SPEED && findTargetAt(x, y)) {
                        latchCaptureFromHit();
                    }
                }
            }
        } else if (gainSpeed <= MAGNET_CAPTURE_SPEED) {
            if (findTargetAt(x, y)) {
                latchCaptureFromHit();
                if (coastActive) {
                    /* Coasting cursor landed inside a button -> settle cleanly on it! */
                    coastActive = false;
                    coastVx = 0.0;
                    coastVy = 0.0;
                    fx = capCx;
                    fy = capCy;
                    x = capCx;
                    y = capCy;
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
        coastActive = false;
        coastVx = 0.0;
        coastVy = 0.0;
        if (fingers != 0) blocked = true;
        filtSpeed = 0.0;
        gainSpeed = 0.0;
        histCount = 0;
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
        filtSpeed = 0.0;
        gainSpeed = 0.0;
        coastActive = false;
        coastVx = 0.0;
        coastVy = 0.0;
        histCount = 0;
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

    /**
     * Periodic tick (20 ms while coasting, 80 ms idle from CursorPad):
     *  - Decays velocity estimates when finger pauses after a brisk flick so
     *    capture magnetism engages immediately on stop.
     *  - Advances exact-integral flick coasting inertia on lift with swept
     *    substep capture (never jumps over a Dock icon or compact button!).
     * Returns true if visible cursor coordinates or morph dimensions changed.
     */
    public boolean tick(long now) {
        int oldX = x(), oldY = y(), oldW = magnetWidth(), oldH = magnetHeight();

        if (fingers == 1 && !knobHeld && now >= prevTime && (now - prevTime) >= 60L) {
            if (filtSpeed > 0.0 || gainSpeed > 0.0) {
                filtSpeed *= 0.30;
                gainSpeed *= 0.30;
                if (filtSpeed < 20.0) filtSpeed = 0.0;
                if (gainSpeed < 20.0) gainSpeed = 0.0;
                updateMagnet();
            }
        }

        if (coastActive) {
            long dtMs = now - coastLastTime;
            if (dtMs > 0L) {
                coastLastTime = now;
                if (dtMs > 100L) dtMs = 100L;
                double dt = dtMs / 1000.0;

                /* Exact continuous integral of v(t) = v0 * exp(-t / tau):
                 * displacement = v0 * tau * (1 - exp(-dt / tau)). */
                double decay = Math.exp(-dt / COAST_TAU_SEC);
                double distFactor = COAST_TAU_SEC * (1.0 - decay);
                double stepX = coastVx * distFactor;
                double stepY = coastVy * distFactor;
                double stepLen = Math.sqrt(stepX * stepX + stepY * stepY);
                double endSpeed = Math.sqrt(coastVx * coastVx + coastVy * coastVy) * decay;

                /* Swept capture along the step (<= 20 px substeps) so coasting
                 * never skips over a 72 px Dock icon or 40 px pill! */
                int substeps = Math.max(1, (int)Math.ceil(stepLen / 20.0));
                double startFx = fx, startFy = fy;
                boolean landed = false;
                for (int s = 1; s <= substeps; s++) {
                    double frac = (double)s / (double)substeps;
                    double curSpeed = Math.sqrt(coastVx * coastVx + coastVy * coastVy)
                                    * Math.exp(-(dt * frac) / COAST_TAU_SEC);
                    fx = clipD(startFx + stepX * frac, (double)(width - 1));
                    fy = clipD(startFy + stepY * frac, (double)(height - 1));
                    x = (int)Math.round(fx);
                    y = (int)Math.round(fy);
                    if (curSpeed <= COAST_CAPTURE_SPEED_PX && findTargetAt(x, y)) {
                        latchCaptureFromHit();
                        coastActive = false;
                        coastVx = 0.0;
                        coastVy = 0.0;
                        fx = capCx; fy = capCy; x = capCx; y = capCy;
                        landed = true;
                        break;
                    }
                }
                if (!landed) {
                    coastVx *= decay;
                    coastVy *= decay;
                    if (endSpeed < COAST_STOP_SPEED_PX) {
                        coastActive = false;
                        coastVx = 0.0;
                        coastVy = 0.0;
                    }
                }
                updateMagnet();
            }
        }

        return x() != oldX || y() != oldY || magnetWidth() != oldW || magnetHeight() != oldH;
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
        coastActive = false;
        coastVx = 0.0;
        coastVy = 0.0;
        postKnobLockUntil = 0L;

        int tx, ty;
        if (capActive) {
            /* Dead-center of captured Dock / CV target (zero corner drift!). */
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
        filtSpeed = 0.0;
        gainSpeed = 0.0;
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
        filtSpeed = 0.0;
        gainSpeed = 0.0;
        coastActive = false;
        updateMagnet();
        return true;
    }

    public void sample(int count, int px, int py, int distance, int angle, boolean palm, long now) {
        if (count == 0) {
            boolean wasOneFinger = (fingers == 1 && !blocked && !knobHeld && movedPastDeadzone);
            if (!knobHeld) release();
            fingers = 0; blocked = false;
            movedPastDeadzone = false;
            postKnobLockUntil = 0L;
            histCount = 0;
            p2Zooming = false; p2BaseDist = 0; p2RefDist = 0; p2Mode = P2_UNDECIDED;

            /* Engage short flick coasting ONLY when BOTH final screen velocity AND slower
             * EMA gainSpeed confirm a deliberate flick (blocks 1-sample lift-off twitch!). */
            if (wasOneFinger && !capActive && gainSpeed >= COAST_MIN_GAIN_UPS
                    && now >= lastMoveTime && (now - lastMoveTime) <= 60L) {
                double vPx = Math.sqrt(lastVelPxX * lastVelPxX + lastVelPxY * lastVelPxY);
                if (vPx >= COAST_MIN_SPEED_PX) {
                    double scale = (vPx > COAST_MAX_SPEED_PX) ? (COAST_MAX_SPEED_PX / vPx) : 1.0;
                    coastVx = lastVelPxX * scale * 0.65;
                    coastVy = lastVelPxY * scale * 0.65;
                    coastLastTime = now;
                    coastActive = true;
                }
            }
            filtSpeed = 0.0;
            gainSpeed = 0.0;
            lastVelPxX = 0.0;
            lastVelPxY = 0.0;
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
            coastActive = false;
            coastVx = 0.0;
            coastVy = 0.0;
            postKnobLockUntil = 0L;
            if (fingers == 2) {
                /* Lifting one finger of a 2-finger gesture must never jump or click. */
                cancel();
                return;
            }
            if (count == 2) {
                if (knobHeld) knobUp(now);
                int snappedX = x();
                int snappedY = y();
                fx = snappedX; fy = snappedY; x = snappedX; y = snappedY;
                originX = x; originY = y;
                swipeOriginX = originX;
                swipeOriginY = originY;
                startPadX = px; startPadY = py;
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
                rawAccumX = px; rawAccumY = py;
                filtPosX = px; filtPosY = py;
                filtSpeed = 0.0;
                gainSpeed = 0.0;
                lastVelPxX = 0.0;
                lastVelPxY = 0.0;
                histCount = 0;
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
                    rawAccumX = px; rawAccumY = py;
                    filtPosX = px; filtPosY = py;
                    return;
                }
                postKnobLockUntil = 0L;
                rawAccumX = px; rawAccumY = py;
                filtPosX = px; filtPosY = py;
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
                rawAccumX = px; rawAccumY = py;
                filtPosX = px; filtPosY = py;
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
                rawAccumX = px; rawAccumY = py;
                filtPosX = px; filtPosY = py;
                prevPadX = px; prevPadY = py; prevTime = now;
                recordHistory(now);
                return;
            }

            int rawDx = px - prevPadX;
            int rawDy = py - prevPadY;
            long dtMs = now - prevTime;
            prevPadX = px; prevPadY = py; prevTime = now;
            if (rawDx == 0 && rawDy == 0) {
                /* Drain any small 1-Euro position residual cleanly when finger stops. */
                rawAccumX = filtPosX;
                rawAccumY = filtPosY;
                filtSpeed *= 0.5;
                gainSpeed *= 0.5;
                if (filtSpeed < 15.0) filtSpeed = 0.0;
                if (gainSpeed < 15.0) gainSpeed = 0.0;
                updateMagnet();
                return;
            }

            lastMoveTime = now;
            if (dtMs < 5L) dtMs = 16L;
            else if (dtMs > 100L) dtMs = 100L;
            double dt = dtMs / 1000.0;

            double stepDist = Math.sqrt((double)rawDx * rawDx + (double)rawDy * rawDy);
            double instSpeed = stepDist / dt;
            /* Fast velocity for 1-Euro cutoff, smoother EMA for ballistic gain. */
            filtSpeed = (filtSpeed <= 0.0) ? instSpeed : (0.50 * instSpeed + 0.50 * filtSpeed);
            gainSpeed = (gainSpeed <= 0.0) ? instSpeed : (0.30 * instSpeed + 0.70 * gainSpeed);

            /* Position-filtered 1-Euro low-pass: smooth at low speed, zero lag on fast flicks. */
            rawAccumX += rawDx;
            rawAccumY += rawDy;
            double cutoff = 6.0 + 0.020 * filtSpeed;
            double tau = 1.0 / (2.0 * Math.PI * cutoff);
            double alpha = 1.0 / (1.0 + tau / dt);
            double nextFiltX = filtPosX + alpha * (rawAccumX - filtPosX);
            double nextFiltY = filtPosY + alpha * (rawAccumY - filtPosY);
            double stepDx = nextFiltX - filtPosX;
            double stepDy = nextFiltY - filtPosY;
            filtPosX = nextFiltX;
            filtPosY = nextFiltY;

            double gain = knobHeld
                ? Math.min(KNOB_DRAG_GAIN_MAX, ballisticGain(gainSpeed))
                : ballisticGain(gainSpeed);

            /* Smooth circular 45 mm rim bevel ramp over r=380..460 u at low speed. */
            double cxPad = (double)px - (double)pad * 0.5;
            double cyPad = (double)py - (double)pad * 0.5;
            if (gainSpeed < RIM_SLOW_SPEED) {
                double rPad = Math.sqrt(cxPad * cxPad + cyPad * cyPad);
                if (rPad > RIM_RAMP_START) {
                    double rt = (rPad - RIM_RAMP_START) / (RIM_RAMP_END - RIM_RAMP_START);
                    if (rt > 1.0) rt = 1.0;
                    gain *= (1.0 - rt * (1.0 - RIM_SLOW_DAMP));
                }
            }

            /* Gentle stickiness ONLY on compact targets (<= 45 px, e.g. Dock icons) inside
             * their inner 60%; wide Home icons & Search pills stay at full 1.0x gain! */
            if (capActive && !knobHeld && gainSpeed <= MAGNET_ESCAPE_SPEED) {
                capPadDx += rawDx;
                capPadDy += rawDy;
                if (capHw <= 45 && capHh <= 45
                        && Math.abs(x - capCx) <= (capHw * 6) / 10
                        && Math.abs(y - capCy) <= (capHh * 6) / 10) {
                    gain *= MAGNET_COMPACT_STICKY;
                }
            }

            double scale = ((double)width / (double)pad) * gain;
            double dPxX = stepDx * scale;
            double dPxY = stepDy * scale;
            fx = clipD(fx + dPxX, (double)(width - 1));
            fy = clipD(fy + dPxY, (double)(height - 1));
            x = (int)Math.round(fx);
            y = (int)Math.round(fy);

            /* Track screen-space velocity (px/s) for flick coasting on lift. */
            double instVx = dPxX / dt;
            double instVy = dPxY / dt;
            lastVelPxX = 0.55 * instVx + 0.45 * lastVelPxX;
            lastVelPxY = 0.55 * instVy + 0.45 * lastVelPxY;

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

        /* 2-finger gesture disambiguation: Swipe/Scroll (1-contact) vs Pinch-to-Zoom (2-contact). */
        /* Unconditional 32 ms landing settle window: re-anchor BOTH centroid and span baseline
         * while the 2nd adult finger flattens so landing shift never falsely locks swipe/pinch! */
        if (p2Mode == P2_UNDECIDED && now >= p2StartTime && (now - p2StartTime) < P2_SETTLE_MS) {
            startPadX = px;
            startPadY = py;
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
            if (pairInput && deltaDist >= PINCH_HYSTERESIS && (double)deltaDist > 1.25 * centerMove) {
                p2Mode = P2_PINCH;
                p2Zooming = true;
                p2RefDist = distance;
            } else if (centerMove >= SWIPE_ENGAGE_PAD) {
                p2Mode = P2_SWIPE;
                /* Direction-aware swipe origin for maximum runway across CarPlay viewport
                 * (top >= 110 px to stay below app navigation bars!). */
                if (Math.abs(rawDx) >= Math.abs(rawDy)) {
                    swipeOriginX = (rawDx < 0) ? (width - 140) : 140;
                    swipeOriginY = clipRange(originY, 110, height - 100);
                } else {
                    swipeOriginX = clipRange(originX, 180, width - 180);
                    swipeOriginY = (rawDy < 0) ? (height - 70) : 110;
                }
                contact(1, swipeOriginX, swipeOriginY, 0, 0);
            } else {
                return;
            }
        }

        if (p2Mode == P2_SWIPE) {
            int swipeDx = (int)Math.round((double)rawDx * ((double)width / (double)pad) * SWIPE_GAIN_X);
            int swipeDy = (int)Math.round((double)rawDy * ((double)width / (double)pad) * SWIPE_GAIN_Y);
            int sx = clip(swipeOriginX + swipeDx, width - 1);
            int sy = clip(swipeOriginY + swipeDy, height - 1);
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
