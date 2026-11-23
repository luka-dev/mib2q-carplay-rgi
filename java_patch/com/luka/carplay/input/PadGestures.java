package com.luka.carplay.input;

/**
 * Audi B9 circular MMI touchpad (44 mm active, 1024x1024 logical) -> CarPlay
 * viewport gesture engine.  Java 1.4 / Foundation 1.1 compatible.
 *
 * UX contract:
 *  - Capacitive tap/touch-down wakes the cursor without moving or clicking.
 *  - 1-finger movement uses Apple-style ballistic S-curve acceleration with
 *    touch-down deadzone and adaptive 1-Euro low-pass smoothing.
 *  - Physical rotary knob push (knobDown / knobUp) drives single-contact click
 *    and click-and-drag at the current magnetized cursor position.
 *  - 2-finger gestures separate Pan (locked virtual span) from Pinch-to-Zoom
 *    (nonlinear span expansion) with edge-safe virtual pair clamping.
 *  - Velocity-gated 2-tier magnetism gently attracts toward iOS 26.6.2 Dock
 *    targets (Tier 1) and dynamic CV-detected UI targets (Tier 2) at low speed.
 */
public final class PadGestures {
    public interface Output {
        void click(int x, int y);
        boolean hasPairInput();
        void touch(int count, int x, int y, int secondX, int secondY, boolean pair);
    }

    /* Audi B9 44 mm circular pad calibration (1024 units = 44 mm = 23.27 u/mm). */
    private static final double DEADZONE_PAD = 12.0;        /* ~0.52 mm wake-tap jitter guard */
    private static final double V_LOW_UPS = 200.0;          /* ~8.6 mm/s slow precision ceiling */
    private static final double V_HIGH_UPS = 2200.0;        /* ~94.5 mm/s fast flick floor */
    private static final double GAIN_MIN = 0.55;            /* ~12.8 px/mm slow precision */
    private static final double GAIN_MAX = 2.65;            /* ~61.7 px/mm full-screen flick */
    private static final double GAIN_EXP = 1.15;
    private static final double MAGNET_MAX_SPEED = 480.0;   /* disable snap on brisk swipes */

    /* 2-finger pan vs pinch calibration for 1024x480 viewport. */
    private static final double PAN_GAIN = 1.35;
    private static final double BASE_PINCH_RADIUS = 80.0;   /* 160 px virtual span */
    private static final double MIN_PINCH_RADIUS = 22.0;
    private static final double MAX_PINCH_RADIUS = 215.0;
    private static final double PINCH_HYSTERESIS = 26.0;    /* ~1.1 mm spread to engage zoom */
    private static final double PINCH_EXP = 1.35;

    /* Dynamic CV targets (Tier 2): packed [cx, cy, halfW, halfH] per target. */
    private static final int MAX_DYNAMIC_TARGETS = 24;
    private final int[] dynTargets = new int[MAX_DYNAMIC_TARGETS * 4];
    private int dynTargetCount;

    private final int width, height, pad;
    private final boolean rightDock;
    private final Output output;

    /* Sub-pixel raw cursor state (never trapped by magnetism). */
    private double fx, fy;
    private int x, y;

    /* 1-finger tracking state. */
    private int downPadX, downPadY, prevPadX, prevPadY;
    private long prevTime;
    private boolean movedPastDeadzone;
    private double filtDx, filtDy, filtSpeed;

    /* 2-finger tracking state. */
    private int originX, originY, startPadX, startPadY;
    private boolean pairInput;
    private int halfX, halfY;
    private int p2BaseDist, p2RefDist;
    private boolean p2Zooming;

    /* Contact / knob state. */
    private int fingers, sent, firstX, firstY, secondX, secondY;
    private boolean blocked, knobHeld;

    /* Last resolved magnetic target (for pointer morphing). */
    private int magX, magY, magW, magH;
    private boolean magActive;

    public PadGestures(int w, int h, int resolution, boolean rhd, Output out) {
        width = w; height = h; pad = resolution; rightDock = rhd; output = out;
        fx = w / 2.0; fy = h / 2.0;
        x = w / 2; y = h / 2;
        updateMagnet();
    }

    private static int clip(int v, int max) { return Math.max(0, Math.min(max, v)); }
    private static double clipD(double v, double max) { return v < 0.0 ? 0.0 : (v > max ? max : v); }
    private int pixels(int delta) { return delta * width / pad; }

    public int x() { return magActive ? magX : x; }
    public int y() { return magActive ? magY : y; }
    public int rawX() { return x; }
    public int rawY() { return y; }
    public boolean magnetActive() { return magActive; }
    public int magnetWidth() { return magActive ? magW : 0; }
    public int magnetHeight() { return magActive ? magH : 0; }
    public boolean touching() { return fingers > 0 && !blocked; }
    public boolean knobHeld() { return knobHeld; }

    /**
     * Install Tier 2 CV-detected UI targets: rects has count*4 ints
     * [cx, cy, halfW, halfH] in viewport pixel coordinates.
     */
    public void setDynamicTargets(int[] rects, int count) {
        int n = (rects == null || count <= 0) ? 0 : Math.min(count, MAX_DYNAMIC_TARGETS);
        if (rects != null && n * 4 > rects.length) n = rects.length / 4;
        for (int i = 0; i < n * 4; i++) dynTargets[i] = rects[i];
        dynTargetCount = n;
        updateMagnet();
    }

    private static double smoothstep(double t) {
        if (t <= 0.0) return 0.0;
        if (t >= 1.0) return 1.0;
        return t * t * (3.0 - 2.0 * t);
    }

    private static double ballisticGain(double speedUps) {
        double t = (speedUps - V_LOW_UPS) / (V_HIGH_UPS - V_LOW_UPS);
        double s = smoothstep(t);
        return GAIN_MIN + (GAIN_MAX - GAIN_MIN) * Math.pow(s, GAIN_EXP);
    }

    /**
     * 2-tier iPadOS-style soft magnetism. Raw (fx, fy) stays continuous underneath
     * so crossing any target never traps the cursor. Disabled during fast swipes,
     * 2-finger gestures, or active knob drag.
     */
    private void updateMagnet() {
        magActive = false;
        magX = x; magY = y; magW = 0; magH = 0;
        if (fingers == 2 || knobHeld || filtSpeed > MAGNET_MAX_SPEED) return;

        /* Tier 1: exact iOS 26.6.2 CarPlay Dock (measured on 1024x480:
         * cx=52, icons cy=166/240/314 (58x58), Home cy=427 (58x58 hit)). */
        int dockX = width * 52 / 1024;
        if (rightDock) dockX = width - 1 - dockX;
        int dockHalf = Math.max(20, width * 32 / 1024);
        int dockBox = Math.max(44, width * 62 / 1024);

        if (Math.abs(x - dockX) <= dockHalf) {
            int[] dockYs = new int[] {
                height * 166 / 480,
                height * 240 / 480,
                height * 314 / 480,
                height * 427 / 480
            };
            int bestIdx = -1;
            int bestDist = dockHalf + 1;
            for (int i = 0; i < dockYs.length; i++) {
                int dy = Math.abs(y - dockYs[i]);
                if (dy <= dockHalf && dy < bestDist) {
                    bestDist = dy;
                    bestIdx = i;
                }
            }
            if (bestIdx >= 0) {
                int ty = dockYs[bestIdx];
                /* Smooth pull: stronger near center, fades cleanly at capture edge. */
                double dist = Math.sqrt((double)(x - dockX) * (x - dockX) + (double)(y - ty) * (y - ty));
                double norm = dist / (double)dockHalf;
                if (norm <= 1.15) {
                    double pull = 0.62 * (1.0 - smoothstep(norm * 0.85));
                    magX = clip((int)Math.round(x + (dockX - x) * pull), width - 1);
                    magY = clip((int)Math.round(y + (ty - y) * pull), height - 1);
                    magW = dockBox;
                    magH = dockBox;
                    magActive = true;
                    return;
                }
            }
        }

        /* Tier 2: dynamic CV-detected UI targets (pills, icons, buttons). */
        int bestI = -1;
        double bestScore = 1.0e9;
        for (int i = 0; i < dynTargetCount; i++) {
            int o = i * 4;
            int cx = dynTargets[o];
            int cy = dynTargets[o + 1];
            int hw = dynTargets[o + 2];
            int hh = dynTargets[o + 3];
            if (hw < 12 || hh < 12) continue;
            int padX = hw + 10;
            int padY = hh + 10;
            int dx = Math.abs(x - cx);
            int dy = Math.abs(y - cy);
            if (dx <= padX && dy <= padY) {
                double score = (double)(dx * dx) / (double)(padX * padX)
                             + (double)(dy * dy) / (double)(padY * padY);
                if (score < bestScore) {
                    bestScore = score;
                    bestI = i;
                }
            }
        }
        if (bestI >= 0) {
            int o = bestI * 4;
            int cx = dynTargets[o];
            int cy = dynTargets[o + 1];
            int hw = dynTargets[o + 2];
            int hh = dynTargets[o + 3];
            double pull = 0.50 * (1.0 - smoothstep(Math.sqrt(bestScore) * 0.75));
            magX = clip((int)Math.round(x + (cx - x) * pull), width - 1);
            magY = clip((int)Math.round(y + (cy - y) * pull), height - 1);
            magW = Math.min(220, hw * 2 + 8);
            magH = Math.min(140, hh * 2 + 8);
            magActive = true;
        }
    }

    public void cancel() {
        release();
        knobHeld = false;
        if (fingers != 0) blocked = true;
        filtSpeed = 0.0;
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
     * Physical rotary push button (DDS_SELECT) pressed while cursor is visible.
     * Starts a single-contact touch down at the current (magnetized) cursor point;
     * moving a finger while held performs click-and-drag.
     */
    public boolean knobDown() {
        if (fingers == 2 || knobHeld) return false;
        int tx = x();
        int ty = y();
        fx = tx; fy = ty; x = tx; y = ty;
        knobHeld = true;
        updateMagnet();
        contact(1, tx, ty, 0, 0);
        return true;
    }

    /** Physical rotary push button (DDS_SELECT) released. */
    public boolean knobUp() {
        if (!knobHeld) return false;
        knobHeld = false;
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
        updateMagnet();
        return true;
    }

    public void sample(int count, int px, int py, int distance, int angle, boolean palm, long now) {
        if (count == 0) {
            /* Capacitive lift never clicks. Only release a 2-finger/pad-owned contact;
             * keep an active physical knob drag alive until knobUp(). */
            if (!knobHeld) release();
            fingers = 0; blocked = false;
            movedPastDeadzone = false;
            filtDx = 0.0; filtDy = 0.0; filtSpeed = 0.0;
            p2Zooming = false; p2BaseDist = 0; p2RefDist = 0;
            updateMagnet();
            return;
        }
        if (palm || count < 0 || count > 2 || px < 0 || px >= pad || py < 0 || py >= pad) {
            cancel(); blocked = true; fingers = count; return;
        }
        if (blocked) return;

        if (count != fingers) {
            if (fingers == 2) {
                /* Lifting one finger of a 2-finger gesture must never jump or click. */
                cancel();
                return;
            }
            if (count == 2) {
                /* Entering 2-finger mode cancels any active knob drag cleanly. */
                if (knobHeld) knobUp();
                int snappedX = x();
                int snappedY = y();
                fx = snappedX; fy = snappedY; x = snappedX; y = snappedY;
                originX = x; originY = y;
                startPadX = px; startPadY = py;
                pairInput = output.hasPairInput();
                halfX = halfY = 0;
                p2Zooming = false;
                p2BaseDist = distance > 0 ? distance : 0;
                p2RefDist = p2BaseDist;
                fingers = 2;
                updateMagnet();
            } else {
                /* 1-finger touch-down: wake cursor at current position with zero movement. */
                downPadX = px; downPadY = py;
                prevPadX = px; prevPadY = py;
                prevTime = now;
                movedPastDeadzone = false;
                filtDx = 0.0; filtDy = 0.0; filtSpeed = 0.0;
                fingers = 1;
                updateMagnet();
                return;
            }
        }

        if (count == 1) {
            if (!movedPastDeadzone) {
                double ddx = (double)(px - downPadX);
                double ddy = (double)(py - downPadY);
                if (Math.sqrt(ddx * ddx + ddy * ddy) < DEADZONE_PAD) {
                    prevPadX = px; prevPadY = py; prevTime = now;
                    return;
                }
                /* Crossed deadzone: anchor at current sample so cursor never jumps. */
                movedPastDeadzone = true;
                prevPadX = px; prevPadY = py; prevTime = now;
                return;
            }

            int rawDx = px - prevPadX;
            int rawDy = py - prevPadY;
            long dtMs = now - prevTime;
            prevPadX = px; prevPadY = py; prevTime = now;
            if (rawDx == 0 && rawDy == 0) return;

            if (dtMs < 5L) dtMs = 16L;
            else if (dtMs > 100L) dtMs = 100L;
            double dt = dtMs / 1000.0;

            double stepDist = Math.sqrt((double)rawDx * rawDx + (double)rawDy * rawDy);
            double instSpeed = stepDist / dt;
            /* Smooth velocity estimate to prevent gain jitter on bursty HID packets. */
            filtSpeed = (filtSpeed <= 0.0) ? instSpeed : (0.55 * instSpeed + 0.45 * filtSpeed);

            /* 1-Euro adaptive low-pass: smooth at low speed, zero lag on fast swipes. */
            double cutoff = 8.0 + 0.025 * filtSpeed;
            double tau = 1.0 / (2.0 * Math.PI * cutoff);
            double alpha = 1.0 / (1.0 + tau / dt);
            filtDx = alpha * rawDx + (1.0 - alpha) * filtDx;
            filtDy = alpha * rawDy + (1.0 - alpha) * filtDy;

            double gain = ballisticGain(filtSpeed);
            double scale = ((double)width / (double)pad) * gain;
            double nextFx = fx + filtDx * scale;
            double nextFy = fy + filtDy * scale;

            fx = clipD(nextFx, (double)(width - 1));
            fy = clipD(nextFy, (double)(height - 1));
            x = (int)Math.round(fx);
            y = (int)Math.round(fy);
            updateMagnet();

            if (knobHeld) {
                int cx = x(), cy = y();
                if (sent == 0 || cx != firstX || cy != firstY) {
                    contact(1, cx, cy, 0, 0);
                }
            }
            return;
        }

        /* 2-finger Pan / Pinch-to-Zoom */
        int panDx = (int)Math.round((px - startPadX) * ((double)width / (double)pad) * PAN_GAIN);
        int panDy = (int)Math.round((py - startPadY) * ((double)width / (double)pad) * PAN_GAIN);
        int cx = clip(originX + panDx, width - 1);
        int cy = clip(originY + panDy, height - 1);
        if (pairInput) {
            updatePair(cx, cy, distance, angle);
        } else {
            /* Fallback for hooks without a registered two-contact HID device. */
            if (sent == 0) {
                if (Math.max(Math.abs(panDx), Math.abs(panDy)) < 12) return;
                contact(1, originX, originY, 0, 0);
            }
            if (cx != firstX || cy != firstY) contact(1, cx, cy, 0, 0);
        }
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
