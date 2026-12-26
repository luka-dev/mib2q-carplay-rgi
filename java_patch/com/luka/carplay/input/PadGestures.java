package com.luka.carplay.input;

/**
 * Audi MMI touchpad -> CarPlay viewport gesture engine.  Java 1.4 / Foundation 1.1 compatible.
 *  - Round touchwheel (A4/A5 B9 8W0, KBDTYPE_AU_TOUCHWHEEL=5): stock Audi TouchInputHandler
 *    active span 896x896 u over 48x48 mm (18.67 u/mm; full logical range 1024x1024).
 *  - Rectangular All-In-Touch (Q5/Q7 80A/4M0, KBDTYPE_AU_ALLINTOUCH=6): stock Audi
 *    TouchInputHandler active span 876x674 u over 115x85 mm (7.62 u/mm X, 7.93 u/mm Y),
 *    normalized per-axis into touchwheel-equivalent units for isotropic 1:1 mm feel.
 *
 * UX contract (Constant Linear 1:1 Pointer — zero snapping):
 *  - Capacitive tap/touch-down wakes the cursor without moving or clicking.
 *  - 1-finger movement uses a CONSTANT, calm, 100% predictable linear gain
 *    (0.72 -> ~13.44 px/mm across active surface, zero speed acceleration curve,
 *    zero coasting inertia, zero low-pass lag; tiny 1-2 u micro-tremor blend only).
 *  - Physical rotary knob push (knobDown / knobUp) includes unbounded-age
 *    ~65+ ms pre-push rewind (works after resting finger too!), anti-squish
 *    click-lock (~2.4 mm threshold), and post-release 110 ms un-squish guard.
 *  - 2-finger gestures use an unconditional 32 ms landing settle window,
 *    anchor swipe/pan/pinch directly at the fixed cursor position (x, y),
 *    separate X/Y swipe gains (1.65 / 0.52), and nonlinear Pinch-to-Zoom.
 */
public final class PadGestures {
    public interface Output {
        void click(int x, int y);
        boolean hasPairInput();
        void touch(int count, int x, int y, int secondX, int secondY, boolean pair);
    }

    /* Audi B9 48 mm circular touchwheel reference (896 active u = 48 mm = 18.67 u/mm).
     * Constant linear gain 0.72 -> ~13.44 px/mm (10 mm = ~134 px, 35 mm stroke = ~470 px).
     * Zero speed curve, zero coasting, zero rubber-band lag, zero snapping. */
    private static final double DEADZONE_PAD = 10.0;           /* ~0.54 mm wake-tap guard */
    private static final double CONST_GAIN = 0.72;             /* ~13.44 px/mm constant 1:1 */
    private static final double MICRO_JITTER_PAD = 2.5;        /* light tremor filter only on <=2.5 u */
    private static final double MICRO_JITTER_ALPHA = 0.72;

    /* Stock Audi TouchInputHandler OEM touchpad geometry (verified across US/EU/CN jars):
     *   TOUCHWHEEL (A4/A5 B9 8W0, KBDTYPE_AU_TOUCHWHEEL=5): 896x896 active u over 48x48 mm (18.6667 u/mm).
     *   ALLINTOUCH (Q5/Q7 80A/4M0, KBDTYPE_AU_ALLINTOUCH=6): 876x674 active u over 115x85 mm (7.6174 / 7.9294 u/mm).
     * Multiplying raw AIT deltas by (TW_density / AIT_density) maps both pads into the same
     * physical mm-normalized unit space (1.0 / 1.0 on Round = bit-identical to B9). */
    public static final double RECT_PAD_SCALE_X = (896.0 / 48.0) / (876.0 / 115.0);
    public static final double RECT_PAD_SCALE_Y = (896.0 / 48.0) / (674.0 / 85.0);
    public static final double RECT_PAD_SCALE_DIST = 0.5 * (RECT_PAD_SCALE_X + RECT_PAD_SCALE_Y);

    /* Anti-squish knob click-lock, unbounded-age pre-push rewind & post-click un-squish. */
    private static final int HIST_SIZE = 16;                   /* covers >150 ms even at 100 Hz */
    private static final long REWIND_MIN_MS = 65L;
    private static final double REWIND_MAX_TRAVEL_PX = 65.0;   /* ~4.84 mm pad squish at 0.72 gain */
    private static final double KNOB_DRAG_UNLOCK_PAD = 45.0;   /* ~2.41 mm intentional drag */
    private static final long KNOB_DRAG_HOLD_MS = 180L;
    private static final double KNOB_DRAG_HOLD_PAD = 16.0;
    private static final long POST_KNOB_LOCK_MS = 110L;        /* absorb button-up finger rebound */
    private static final double POST_KNOB_UNLOCK_PAD = 20.0;
    private static final long POST_KNOB_TAP_GUARD_MS = 200L;   /* suppress rebound tap/double-tap right after knob click */

    /* Optional double-tap to click (opt-in via CarPlay Settings -> Touchpad -> Double-Tap to Click). */
    private static final long TAP_MAX_MS = 250L;               /* max duration of one tap */
    private static final double TAP_MAX_TRAVEL_PAD = 42.0;     /* max finger travel during one tap */
    private static final long DOUBLE_TAP_GAP_MS = 350L;        /* max gap from tap 1 lift to tap 2 down */
    private static final double DOUBLE_TAP_MAX_DIST_PAD = 160.0; /* max pad distance between tap 1 & tap 2 */
    private static final long DOUBLE_TAP_DEDUP_MS = 350L;      /* deduplicate software + hardware DOUBLETAPPED */
    private static final long HW_TAP_REJECT_WINDOW_MS = DOUBLE_TAP_GAP_MS + TAP_MAX_MS; /* block HW override after rejected stroke */

    /* 2-finger gesture disambiguation (48 mm B9 touchwheel: 896x896 active u). */
    private static final int P2_UNDECIDED = 0;
    private static final int P2_SWIPE = 1;
    private static final int P2_PINCH = 2;
    private static final long P2_SETTLE_MS = 32L;              /* direct 2-finger landing settle */
    private static final long P2_STAGGER_SETTLE_MS = 16L;      /* shorter settle after 1F->2F stagger */
    private static final int P2_SETTLE_MAX_SAMPLES = 1;        /* cap settle at 1 follow-up sample so HMI dispatch bursts never eat a real pinch */
    private static final long P2_STAGGER_REWIND_MS = 220L;     /* rewind cursor if 2nd finger lands <=220ms */
    private static final double SWIPE_ENGAGE_PAD = 24.0;       /* ~1.29 mm move commits swipe (ignores 2F landing creep) */
    private static final double SWIPE_GAIN_X = 1.65;           /* 450 u -> 742 px clean Home page flip */
    private static final double SWIPE_GAIN_Y = 0.52;           /* 700 u -> 364 px smooth scroll, no edge slam */
    private static final double PAN_GAIN = 0.15;               /* keep pinch center anchored (no vertical tilt drift) */
    private static final double BASE_PINCH_RADIUS = 80.0;      /* 160 px virtual span */
    private static final double MIN_PINCH_RADIUS = 18.0;
    private static final double MAX_PINCH_RADIUS = 220.0;
    private static final double PINCH_HYSTERESIS = 20.0;       /* ~1.07 mm spread commits pinch */
    /* Audi B9 TouchEvent.getDistance() is 1/2.863 of 1024-unit pad coords, so a 1-finger-static
     * pinch has raw deltaDist/centerMove = 2/2.863 = 0.70 on-axis and ~0.49 at 45 deg off-axis,
     * whereas 2-finger swipes stay <= 0.24. 0.40 raw = 1.15x true span/centroid ratio. */
    private static final double PINCH_DOMINANCE_RATIO = 0.40;
    private static final double PINCH_HOLD_DELTA = 10.0;       /* don't steal a developing pinch into swipe */
    private static final double PINCH_HOLD_RATIO = 0.35;       /* 1.00x true span/centroid hold threshold */
    private static final double PINCH_EXP = 1.65;

    private final int width, height, pad;
    private final Output output;
    private double gain = CONST_GAIN;
    private boolean rectangularPad;
    private boolean hasPendingPadShape;
    private boolean pendingRectangularPad;
    private double padScaleX = 1.0;
    private double padScaleY = 1.0;
    private double padScaleDist = 1.0;

    /* Sub-pixel raw cursor state. */
    private double fx, fy;
    private int x, y;

    /* 1-finger tracking state (zero-lag linear) + staggered 1F->2F rewind anchor. */
    private int downPadX, downPadY, prevPadX, prevPadY;
    private long prevTime, lastMoveTime;
    private boolean movedPastDeadzone;
    private double microRemX, microRemY;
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
    private long postKnobTapGuardUntil;

    /* 2-finger tracking state (with incremental wall-safe swipe tracking). */
    private int originX, originY, swipeOriginX, swipeOriginY, startPadX, startPadY;
    private double swipeCurFx, swipeCurFy;
    private int swipePrevPadX, swipePrevPadY;
    private boolean pairInput;
    private int halfX, halfY;
    private int p2BaseDist, p2RefDist, p2Mode, p2SettleSamples;
    private long p2StartTime, p2SettleMs;
    private boolean p2Zooming;

    /* Contact state. */
    private int fingers, sent, firstX, firstY, secondX, secondY;
    private boolean blocked;
    /* True while one anchor finger remains down after lifting the second finger of a 2F gesture:
     * suppresses 1F cursor jump/click, while still allowing repeated 1F->2F pinches without lifting both. */
    private boolean p2TrailingOne;

    /* Double-tap to click state (disabled by default). */
    private boolean doubleTapEnabled;
    private boolean strokeTapCandidate;
    private boolean pendingTap1;
    private long tap1UpTime, lastDoubleTapClickTime, lastRawSampleTime;
    private int tap1PadX, tap1PadY;
    private double tap1Fx, tap1Fy;

    public PadGestures(int w, int h, int resolution, boolean rhd, Output out) {
        width = w; height = h; pad = resolution; output = out;
        fx = w / 2.0; fy = h / 2.0;
        x = w / 2; y = h / 2;
    }

    private static int clip(int v, int max) { return Math.max(0, Math.min(max, v)); }
    private static double clipD(double v, double max) { return v < 0.0 ? 0.0 : (v > max ? max : v); }

    public int x() { return x; }
    public int y() { return y; }
    public int rawX() { return x; }
    public int rawY() { return y; }
    public double gain() { return gain; }
    public void setGain(double g) {
        if (g < 0.20) g = 0.20;
        else if (g > 1.50) g = 1.50;
        gain = g;
    }
    public boolean isRectangularPad() { return rectangularPad; }
    public double padScaleX() { return padScaleX; }
    public double padScaleY() { return padScaleY; }
    public double padScaleDist() { return padScaleDist; }
    public void setRectangularPad(boolean rectangular) {
        if (!hasPendingPadShape && rectangular == rectangularPad) return;
        /* Changing geometry clears any armed single-tap state so tap-1 from one
         * geometry can never pair with tap-2 from another. If a contact or knob drag
         * is active, defer applying the new scales until the stroke ends cleanly. */
        strokeTapCandidate = false;
        pendingTap1 = false;
        if (fingers > 0 || knobHeld) {
            pendingRectangularPad = rectangular;
            hasPendingPadShape = true;
            return;
        }
        applyRectangularPadNow(rectangular);
    }

    private void applyRectangularPadNow(boolean rectangular) {
        hasPendingPadShape = false;
        rectangularPad = rectangular;
        padScaleX = rectangular ? RECT_PAD_SCALE_X : 1.0;
        padScaleY = rectangular ? RECT_PAD_SCALE_Y : 1.0;
        padScaleDist = rectangular ? RECT_PAD_SCALE_DIST : 1.0;
        microRemX = 0.0;
        microRemY = 0.0;
    }

    private void flushPendingPadShape() {
        if (hasPendingPadShape && fingers == 0 && !knobHeld) {
            applyRectangularPadNow(pendingRectangularPad);
        }
    }
    public boolean doubleTapEnabled() { return doubleTapEnabled; }
    public void setDoubleTapEnabled(boolean enabled) {
        doubleTapEnabled = enabled;
        if (!enabled) clearTapCandidate();
    }
    /** Discard any in-progress or armed single-tap state (e.g. during wake/knob guard). */
    public void clearTapCandidate() {
        clearTapCandidate(prevTime);
    }

    public void clearTapCandidate(long now) {
        if (now > lastRawSampleTime && (fingers > 0 || pendingTap1 || strokeTapCandidate)) {
            lastRawSampleTime = now;
        }
        strokeTapCandidate = false;
        pendingTap1 = false;
    }
    /** Reset cursor back to viewport center (e.g. after extended idle). */
    public void recenter() {
        fx = width / 2.0;
        fy = height / 2.0;
        x = width / 2;
        y = height / 2;
        microRemX = 0.0;
        microRemY = 0.0;
        histCount = 0;
        strokeDownValid = false;
        clearTapCandidate();
        flushPendingPadShape();
    }
    public boolean touching() { return fingers > 0 && !blocked; }
    public boolean isTwoFingers() { return fingers == 2 && !blocked; }
    /** True while a 2-finger gesture was cancelled (e.g. BACK pressed mid-pinch/swipe)
     *  and the physical fingers have not yet lifted. */
    public boolean isBlockedMultiFinger() { return blocked && fingers > 1; }
    public boolean isCoasting() { return false; }
    public boolean knobHeld() { return knobHeld; }

    private void recordHistory(long now) {
        histT[histHead] = now;
        histFx[histHead] = fx;
        histFy[histHead] = fy;
        histHead = (histHead + 1) % HIST_SIZE;
        if (histCount < HIST_SIZE) histCount++;
    }

    public void cancel() {
        cancel(prevTime);
    }

    public void cancel(long now) {
        release();
        knobHeld = false;
        knobDragUnlocked = false;
        postKnobLockUntil = 0L;
        postKnobTapGuardUntil = 0L;
        if (now > lastRawSampleTime) lastRawSampleTime = now;
        strokeDownValid = false;
        strokeTapCandidate = false;
        pendingTap1 = false;
        p2TrailingOne = false;
        if (fingers != 0) blocked = true;
        microRemX = 0.0; microRemY = 0.0;
        histCount = 0;
        p2Zooming = false; p2BaseDist = 0; p2RefDist = 0; p2Mode = P2_UNDECIDED;
        flushPendingPadShape();
    }

    /** Clear a stale blocked latch from an earlier cancel() whose lift was lost
     *  under a popup or focus switch, only when a brand-new hardware touch-down begins. */
    public void clearStaleBlock() {
        if (blocked) {
            blocked = false;
            fingers = 0;
            p2TrailingOne = false;
            movedPastDeadzone = false;
            strokeDownValid = false;
            microRemX = 0.0; microRemY = 0.0;
            histCount = 0;
            p2Zooming = false; p2BaseDist = 0; p2RefDist = 0; p2Mode = P2_UNDECIDED;
            flushPendingPadShape();
        }
    }

    /**
     * Soft resting-finger timeout (replaces hard cancel on 3 s idle):
     * releases non-knob contacts and clears motion state WITHOUT setting blocked=true,
     * so moving a parked finger immediately re-wakes the cursor!
     */
    public void softTimeout() {
        if (!knobHeld) release();
        fingers = 0;
        p2TrailingOne = false;
        movedPastDeadzone = false;
        strokeDownValid = false;
        clearTapCandidate();
        microRemX = 0.0; microRemY = 0.0;
        histCount = 0;
        p2Zooming = false; p2BaseDist = 0; p2RefDist = 0; p2Mode = P2_UNDECIDED;
        flushPendingPadShape();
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
     * Uses unbounded-age ~65+ ms pre-push rewind (works even after resting finger!)
     * and locks drag until intentional ~2.4 mm motion.
     */
    public boolean knobDown() {
        return knobDown(lastMoveTime > 0L ? lastMoveTime : prevTime);
    }

    public boolean knobDown(long now) {
        if (fingers == 2 || knobHeld) return false;
        p2TrailingOne = false;
        postKnobLockUntil = 0L;
        if (now > 0L) {
            postKnobTapGuardUntil = now + POST_KNOB_TAP_GUARD_MS;
            if (now > lastRawSampleTime) lastRawSampleTime = now;
        }
        clearTapCandidate(now);

        int tx = x;
        int ty = y;
        /* Pre-push rewind: pick newest entry with age >= 65 ms (NO upper age bound so
         * resting a finger for 300+ ms before pressing still erases squish!), falling
         * back to oldest entry if all are younger. Skip if travel > 65 px (fast move). */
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
                double maxTravel = Math.max(35.0, REWIND_MAX_TRAVEL_PX * (gain / CONST_GAIN));
                if (Math.sqrt(dxR * dxR + dyR * dyR) <= maxTravel) {
                    tx = clip((int)Math.round(rFx), width - 1);
                    ty = clip((int)Math.round(rFy), height - 1);
                }
            }
        }

        fx = tx; fy = ty; x = tx; y = ty;
        knobHeld = true;
        knobDragUnlocked = false;
        knobDownTime = now;
        knobLockPadX = prevPadX;
        knobLockPadY = prevPadY;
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
        if (now > 0L) {
            postKnobTapGuardUntil = now + POST_KNOB_TAP_GUARD_MS;
            if (now > lastRawSampleTime) lastRawSampleTime = now;
        }
        if (now > 0L && fingers == 1) {
            postKnobLockUntil = now + POST_KNOB_LOCK_MS;
            postKnobLockPadX = prevPadX;
            postKnobLockPadY = prevPadY;
        } else {
            postKnobLockUntil = 0L;
        }
        release();
        flushPendingPadShape();
        return true;
    }

    /**
     * Hardware TOUCH_PAD_TAPPED / DOUBLETAPPED.
     * Single taps are wake-only (never click or move).
     * When doubleTapEnabled is true, raw touch contacts have strict precedence (validation and
     * commit happen strictly on tap-2 lift so hardware notifications can never override palm,
     * drag, far/slow pairs, or guarded strokes); standalone hardware-only TOUCH_PAD_DOUBLETAPPED
     * reports still click when no raw contact/palm/knob occurred within HW_TAP_REJECT_WINDOW_MS.
     */
    public boolean hardwareTap(long now) {
        return hardwareTap(now, false);
    }

    public boolean hardwareTap(long now, boolean isDoubleTap) {
        if (blocked || fingers > 1 || p2TrailingOne) return false;
        microRemX = 0.0; microRemY = 0.0;
        if (isDoubleTap && doubleTapEnabled && !knobHeld && fingers == 0
                && (postKnobTapGuardUntil == 0L || now >= postKnobTapGuardUntil)) {
            boolean rawActive = lastRawSampleTime > 0L && now >= lastRawSampleTime
                && (now - lastRawSampleTime) <= HW_TAP_REJECT_WINDOW_MS;
            boolean deduped = lastDoubleTapClickTime > 0L && now >= lastDoubleTapClickTime
                && (now - lastDoubleTapClickTime) <= DOUBLE_TAP_DEDUP_MS;
            if (!rawActive && !deduped) {
                pendingTap1 = false;
                strokeTapCandidate = false;
                lastDoubleTapClickTime = now;
                output.click(x, y);
            }
        }
        return true;
    }

    public void sample(int count, int px, int py, int distance, int angle, boolean palm, long now) {
        if (now > lastRawSampleTime) lastRawSampleTime = now;
        if (count == 0) {
            boolean cleanTap = !palm && doubleTapEnabled && fingers == 1 && !knobHeld && !p2TrailingOne
                && !blocked && strokeTapCandidate && strokeDownValid
                && now >= strokeDownTime && (now - strokeDownTime) <= TAP_MAX_MS;
            if (!knobHeld) release();
            fingers = 0; blocked = false; p2TrailingOne = false;
            movedPastDeadzone = false;
            strokeDownValid = false;
            strokeTapCandidate = false;
            postKnobLockUntil = 0L;
            microRemX = 0.0; microRemY = 0.0;
            histCount = 0;
            p2Zooming = false; p2BaseDist = 0; p2RefDist = 0; p2Mode = P2_UNDECIDED;
            if (cleanTap) {
                boolean secondTap = false;
                if (pendingTap1 && strokeDownTime >= tap1UpTime
                        && (strokeDownTime - tap1UpTime) <= DOUBLE_TAP_GAP_MS) {
                    double tdx = (double)(downPadX - tap1PadX) * padScaleX;
                    double tdy = (double)(downPadY - tap1PadY) * padScaleY;
                    if (Math.sqrt(tdx * tdx + tdy * tdy) <= DOUBLE_TAP_MAX_DIST_PAD) {
                        secondTap = true;
                    }
                }
                if (secondTap) {
                    pendingTap1 = false;
                    fx = tap1Fx; fy = tap1Fy;
                    x = clip((int)Math.round(fx), width - 1);
                    y = clip((int)Math.round(fy), height - 1);
                    lastDoubleTapClickTime = now;
                    output.click(x, y);
                } else {
                    pendingTap1 = true;
                    tap1UpTime = now;
                    tap1PadX = downPadX;
                    tap1PadY = downPadY;
                    tap1Fx = strokeDownFx;
                    tap1Fy = strokeDownFy;
                }
            } else {
                pendingTap1 = false;
            }
            flushPendingPadShape();
            return;
        }
        if (palm || count < 0 || count > 2) {
            cancel(now); blocked = true; fingers = count; return;
        }
        if (blocked) return;

        /* Clamp slight circular-bevel overruns instead of bricking the gesture. */
        px = clip(px, pad - 1);
        py = clip(py, pad - 1);

        if (count != fingers) {
            postKnobLockUntil = 0L;
            if (fingers == 2) {
                /* Lifting one finger of a 2-finger gesture must never jump or click,
                 * but keeping one anchor finger static on the pad must allow placing the
                 * second finger back down for consecutive pinches (2 -> 1 -> 2). */
                if (count == 1) {
                    release();
                    p2Zooming = false; p2BaseDist = 0; p2RefDist = 0; p2Mode = P2_UNDECIDED;
                    strokeDownValid = false;
                    movedPastDeadzone = false;
                    microRemX = 0.0; microRemY = 0.0;
                    histCount = 0;
                    prevPadX = px; prevPadY = py; prevTime = now;
                    fingers = 1;
                    p2TrailingOne = true;
                    return;
                }
                cancel();
                return;
            }
            if (count == 2) {
                if (knobHeld) knobUp(now);
                clearTapCandidate(now);
                boolean wasTrailingOne = p2TrailingOne;
                p2TrailingOne = false;
                /* Staggered 2-finger landing (74% of live 2F strokes start as 1F for 1..180ms):
                 * rewind any accidental 1F cursor drift back to stroke start! */
                boolean staggered = !wasTrailingOne && (fingers == 1 && strokeDownValid
                    && now >= strokeDownTime && (now - strokeDownTime) <= P2_STAGGER_REWIND_MS);
                if (staggered) {
                    fx = strokeDownFx; fy = strokeDownFy;
                    x = clip((int)Math.round(fx), width - 1);
                    y = clip((int)Math.round(fy), height - 1);
                }
                p2SettleMs = (wasTrailingOne || (staggered && (now - strokeDownTime) >= 30L))
                    ? P2_STAGGER_SETTLE_MS : P2_SETTLE_MS;
                strokeDownValid = false;
                originX = x; originY = y;
                swipeOriginX = originX;
                swipeOriginY = originY;
                startPadX = px; startPadY = py;
                swipePrevPadX = px; swipePrevPadY = py;
                pairInput = output.hasPairInput();
                halfX = halfY = 0;
                p2Zooming = false;
                p2Mode = P2_UNDECIDED;
                p2SettleSamples = 0;
                p2StartTime = now;
                p2BaseDist = distance > 0 ? distance : 0;
                p2RefDist = p2BaseDist;
                fingers = 2;
                return;
            } else {
                /* 1-finger touch-down: wake cursor at current position with zero movement. */
                p2TrailingOne = false;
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
                    strokeTapCandidate = doubleTapEnabled
                        && (postKnobTapGuardUntil == 0L || now >= postKnobTapGuardUntil);
                } else {
                    strokeDownValid = false;
                    strokeTapCandidate = false;
                }
                /* Always re-anchor click-lock on a fresh touch-down while knob is held. */
                if (knobHeld && !knobDragUnlocked) {
                    knobLockPadX = px;
                    knobLockPadY = py;
                }
                fingers = 1;
                return;
            }
        }

        if (count == 1) {
            if (p2TrailingOne) {
                /* Ignore single anchor finger remaining after 2F lift until lift or next 2F pinch. */
                prevPadX = px; prevPadY = py; prevTime = now;
                return;
            }
            /* Brief post-knob-release un-squish guard: ignore small rebound for 110 ms. */
            if (!knobHeld && postKnobLockUntil > 0L) {
                double pdx = (double)(px - postKnobLockPadX) * padScaleX;
                double pdy = (double)(py - postKnobLockPadY) * padScaleY;
                if (now < postKnobLockUntil && Math.sqrt(pdx * pdx + pdy * pdy) < POST_KNOB_UNLOCK_PAD) {
                    prevPadX = px; prevPadY = py; prevTime = now;
                    return;
                }
                postKnobLockUntil = 0L;
            }

            if (knobHeld && !knobDragUnlocked) {
                double ldx = (double)(px - knobLockPadX) * padScaleX;
                double ldy = (double)(py - knobLockPadY) * padScaleY;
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

            if (strokeTapCandidate) {
                double tdx = (double)(px - downPadX) * padScaleX;
                double tdy = (double)(py - downPadY) * padScaleY;
                if (Math.sqrt(tdx * tdx + tdy * tdy) > TAP_MAX_TRAVEL_PAD) {
                    strokeTapCandidate = false;
                    pendingTap1 = false;
                }
            }
            if (!movedPastDeadzone) {
                double ddx = (double)(px - downPadX) * padScaleX;
                double ddy = (double)(py - downPadY) * padScaleY;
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
            double normDx = (double)rawDx * padScaleX;
            double normDy = (double)rawDy * padScaleY;
            double stepDist = Math.sqrt(normDx * normDx + normDy * normDy);
            double stepDx, stepDy;
            if (stepDist <= MICRO_JITTER_PAD) {
                double tx = microRemX + normDx;
                double ty = microRemY + normDy;
                stepDx = tx * MICRO_JITTER_ALPHA;
                stepDy = ty * MICRO_JITTER_ALPHA;
                microRemX = tx - stepDx;
                microRemY = ty - stepDy;
            } else {
                stepDx = normDx + microRemX;
                stepDy = normDy + microRemY;
                microRemX = 0.0;
                microRemY = 0.0;
            }

            double scale = ((double)width / (double)pad) * gain;
            fx = clipD(fx + stepDx * scale, (double)(width - 1));
            fy = clipD(fy + stepDy * scale, (double)(height - 1));
            x = (int)Math.round(fx);
            y = (int)Math.round(fy);

            recordHistory(now);

            if (knobHeld) {
                if (sent == 0 || x != firstX || y != firstY) {
                    contact(1, x, y, 0, 0);
                }
            }
            return;
        }

        /* 2-finger gesture disambiguation: Swipe/Scroll/Pan (1-contact) vs Pinch-to-Zoom (2-contact). */
        /* Landing settle window: re-anchor BOTH centroid and span baseline while fingers flatten
         * (32 ms on direct 2F landing, 16 ms when staggered from 1F->2F), capped at 1 follow-up
         * sample so a burst of queued TouchEvents after a brief HMI stall cannot swallow a pinch. */
        if (p2Mode == P2_UNDECIDED && p2SettleSamples < P2_SETTLE_MAX_SAMPLES
                && now >= p2StartTime && (now - p2StartTime) < p2SettleMs) {
            p2SettleSamples++;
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

        double normDx = (double)(px - startPadX) * padScaleX;
        double normDy = (double)(py - startPadY) * padScaleY;
        double centerMove = Math.sqrt(normDx * normDx + normDy * normDy);

        if (distance > 0 && p2BaseDist <= 0) {
            p2BaseDist = distance;
            p2RefDist = distance;
        }
        double deltaDist = (distance > 0 && p2BaseDist > 0)
            ? (double)Math.abs(distance - p2BaseDist) * padScaleDist : 0.0;

        if (p2Mode == P2_UNDECIDED) {
            if (pairInput && deltaDist >= PINCH_HYSTERESIS
                && deltaDist > PINCH_DOMINANCE_RATIO * centerMove) {
                p2Mode = P2_PINCH;
                p2Zooming = true;
                p2RefDist = distance;
            } else if (centerMove >= SWIPE_ENGAGE_PAD
                && !(pairInput && deltaDist >= PINCH_HOLD_DELTA
                    && deltaDist > PINCH_HOLD_RATIO * centerMove)) {
                p2Mode = P2_SWIPE;
                /* Anchor 2-finger swipe/scroll/pan directly at the fixed cursor position. */
                swipeOriginX = originX;
                swipeOriginY = originY;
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
            double stepDx = (double)(px - swipePrevPadX) * padScaleX;
            double stepDy = (double)(py - swipePrevPadY) * padScaleY;
            swipePrevPadX = px;
            swipePrevPadY = py;
            double scale = (double)width / (double)pad;
            swipeCurFx = clipD(swipeCurFx + stepDx * scale * SWIPE_GAIN_X, (double)(width - 1));
            swipeCurFy = clipD(swipeCurFy + stepDy * scale * SWIPE_GAIN_Y, (double)(height - 1));
            int sx = (int)Math.round(swipeCurFx);
            int sy = (int)Math.round(swipeCurFy);
            if (sx != firstX || sy != firstY) contact(1, sx, sy, 0, 0);
            return;
        }

        int panDx = (int)Math.round(normDx * ((double)width / (double)pad) * PAN_GAIN);
        int panDy = (int)Math.round(normDy * ((double)width / (double)pad) * PAN_GAIN);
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
                double deltaDist = (double)Math.abs(distance - p2BaseDist) * padScaleDist;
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
