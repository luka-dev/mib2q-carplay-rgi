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

    /* Audi B9 45 mm circular pad calibration (1024 units = 45 mm = 22.76 u/mm).
     * Tuned for comfortable physical 1:1 slow aiming (~5.7 px/mm on the 188x88 mm MMI
     * screen, ~1 mm on pad ~= 1 mm on screen) and effortless full-screen flick (~785 px). */
    private static final double DEADZONE_PAD = 14.0;        /* ~0.62 mm wake-tap jitter guard */
    private static final double V_LOW_UPS = 320.0;          /* ~14.1 mm/s slow precision ceiling */
    private static final double V_HIGH_UPS = 3000.0;        /* ~132 mm/s fast flick floor */
    private static final double GAIN_MIN = 0.25;            /* ~5.7 px/mm slow precision */
    private static final double GAIN_MAX = 1.15;            /* ~26.2 px/mm full-screen flick */
    private static final double GAIN_EXP = 1.15;
    private static final double MAGNET_MAX_SPEED = 650.0;   /* disable snap on brisk flicks */

    /* 2-finger gesture disambiguation:
     *  - Fingers moving together -> P2_SWIPE: single-contact (count=1) drag from safe
     *    interior so iOS CarPlay flips Home pages, scrolls lists, and pans Maps natively!
     *  - Fingers spreading/pinching -> P2_PINCH: two-contact (count=2) Pinch-to-Zoom! */
    private static final int P2_UNDECIDED = 0;
    private static final int P2_SWIPE = 1;
    private static final int P2_PINCH = 2;
    private static final double SWIPE_ENGAGE_PAD = 18.0;    /* ~0.8 mm move commits swipe */
    private static final double SWIPE_GAIN = 2.2;           /* 15 mm swipe -> ~750 px CarPlay page flip */
    private static final double PAN_GAIN = 1.35;
    private static final double BASE_PINCH_RADIUS = 80.0;   /* 160 px virtual span */
    private static final double MIN_PINCH_RADIUS = 22.0;
    private static final double MAX_PINCH_RADIUS = 215.0;
    private static final double PINCH_HYSTERESIS = 28.0;    /* ~1.2 mm spread commits pinch */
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

    /* Sub-pixel raw cursor state (never trapped by magnetism). */
    private double fx, fy;
    private int x, y;

    /* 1-finger tracking state. */
    private int downPadX, downPadY, prevPadX, prevPadY;
    private long prevTime;
    private boolean movedPastDeadzone;
    private double filtDx, filtDy, filtSpeed;
    private double lastStepDx, lastStepDy;
    private long lastMoveTime, magnetEscapeUntil;
    private boolean cvMagnetEnabled = true;

    /* 2-finger tracking state. */
    private int originX, originY, swipeOriginX, swipeOriginY, startPadX, startPadY;
    private boolean pairInput;
    private int halfX, halfY;
    private int p2BaseDist, p2RefDist, p2Mode;
    private boolean p2Zooming;

    /* Contact / knob state. */
    private int fingers, sent, firstX, firstY, secondX, secondY;
    private boolean blocked, knobHeld;

    /* Last resolved magnetic target (for pointer morphing). */
    private int magX, magY, magW, magH;
    private boolean magActive;

    public PadGestures(int w, int h, int resolution, boolean rhd, Output out) {
        width = w; height = h; pad = resolution; rightDock = rhd; output = out;
        int dx = w * 52 / 1024;
        dockX = rhd ? (w - 1 - dx) : dx;
        dockHalf = Math.max(26, w * 40 / 1024);
        dockBox = Math.max(44, w * 62 / 1024);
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

    /** Enable/disable Tier 2 CV UI magnetism (MMI setting; Tier 1 Dock stays always on). */
    public void setCvMagnetEnabled(boolean enabled) {
        cvMagnetEnabled = enabled;
        if (!enabled) dynTargetCount = 0;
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
            updateMagnet();
            return;
        }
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
     * 2-tier iPadOS-style soft magnetism with Directional Breakaway & Auto-Escape:
     *  - Tier 1 (CarPlay Dock) is always enabled (0 ms, 100% deterministic).
     *  - Tier 2 (CV UI boxes) is strictly inside-only (no exterior bleed) and
     *    opt-in via MMI CarPlay Settings.
     *  - Directional Breakaway: moving AWAY from a target center immediately drops
     *    magnetic pull to 0 so the user NEVER fights a rubber band.
     *  - Auto-Escape: reversing direction near a target suppresses magnetism for
     *    1.5 s so fine-aiming next to any edge is 100% raw 1:1.
     */
    private void updateMagnet() {
        magActive = false;
        magX = x; magY = y; magW = 0; magH = 0;
        if (fingers == 2 || knobHeld || filtSpeed > MAGNET_MAX_SPEED) return;
        if (lastMoveTime > 0L && lastMoveTime < magnetEscapeUntil) return;

        /* Tier 1: exact iOS 26.6.2 CarPlay Dock (always on, zero allocation). */
        if (Math.abs(x - dockX) <= dockHalf) {
            int bestY = -1;
            int bestDist = dockHalf + 1;
            int d0 = Math.abs(y - dockY0); if (d0 <= dockHalf && d0 < bestDist) { bestDist = d0; bestY = dockY0; }
            int d1 = Math.abs(y - dockY1); if (d1 <= dockHalf && d1 < bestDist) { bestDist = d1; bestY = dockY1; }
            int d2 = Math.abs(y - dockY2); if (d2 <= dockHalf && d2 < bestDist) { bestDist = d2; bestY = dockY2; }
            int d3 = Math.abs(y - dockY3); if (d3 <= dockHalf && d3 < bestDist) { bestDist = d3; bestY = dockY3; }
            if (bestY >= 0) {
                int toX = dockX - x;
                int toY = bestY - y;
                int distSq = toX * toX + toY * toY;
                int maxSq = (dockHalf * dockHalf * 115) / 100;
                if (distSq <= maxSq) {
                    /* Directional Breakaway: if finger is moving away from Dock icon, zero pull! */
                    double dot = lastStepDx * toX + lastStepDy * toY;
                    boolean movingAway = (lastStepDx != 0.0 || lastStepDy != 0.0) && dot < -0.5;
                    if (!movingAway) {
                        double norm = Math.sqrt((double)distSq) / (double)dockHalf;
                        double pull = 0.82 * (1.0 - smoothstep(norm * 0.90));
                        magX = clip((int)Math.round(x + toX * pull), width - 1);
                        magY = clip((int)Math.round(y + toY * pull), height - 1);
                        magW = dockBox;
                        magH = dockBox;
                        magActive = true;
                        return;
                    }
                }
            }
        }

        if (!cvMagnetEnabled || dynTargetCount == 0) return;

        /* Tier 2: opt-in CV UI targets — strictly INSIDE box (zero exterior bleed),
         * gentle 0.28 pull + Directional Breakaway so user never fights it. */
        int bestI = -1;
        double bestScore = 1.0e9;
        for (int i = 0; i < dynTargetCount; i++) {
            int o = i * 4;
            int cx = dynTargets[o];
            int hw = dynTargets[o + 2];
            int dx = Math.abs(x - cx);
            if (dx > hw || hw < 12) continue;
            int cy = dynTargets[o + 1];
            int hh = dynTargets[o + 3];
            int dy = Math.abs(y - cy);
            if (dy > hh || hh < 12) continue;
            double score = (double)(dx * dx) / (double)(hw * hw)
                         + (double)(dy * dy) / (double)(hh * hh);
            if (score < bestScore) {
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
            int toX = cx - x;
            int toY = cy - y;
            double dot = lastStepDx * toX + lastStepDy * toY;
            boolean movingAway = (lastStepDx != 0.0 || lastStepDy != 0.0) && dot < -0.5;
            if (!movingAway) {
                double pull = 0.78 * (1.0 - smoothstep(Math.sqrt(bestScore) * 0.85));
                magX = clip((int)Math.round(x + toX * pull), width - 1);
                magY = clip((int)Math.round(y + toY * pull), height - 1);
                magW = Math.min(220, hw * 2 + 6);
                magH = Math.min(140, hh * 2 + 6);
                magActive = true;
            }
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
            lastStepDx = 0.0; lastStepDy = 0.0;
            p2Zooming = false; p2BaseDist = 0; p2RefDist = 0; p2Mode = P2_UNDECIDED;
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
                /* Anchor 2-finger swipe inside the interactive canvas (away from Dock/edges)
                 * so a swipe from anywhere reliably flips Home pages and scrolls lists. */
                int safeX = Math.min(180, width / 4);
                int safeY = Math.min(110, height / 4);
                swipeOriginX = clipRange(originX, safeX, width - 1 - safeX);
                swipeOriginY = clipRange(originY, safeY, height - 1 - safeY);
                startPadX = px; startPadY = py;
                pairInput = output.hasPairInput();
                halfX = halfY = 0;
                p2Zooming = false;
                p2Mode = P2_UNDECIDED;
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

            /* Auto-Escape on reversal: reversing direction quickly while magnetized
             * ("no, let me aim right here!") suppresses magnetism for 1.5 s. */
            if (magActive && (lastStepDx != 0.0 || lastStepDy != 0.0)
                    && (lastStepDx * rawDx + lastStepDy * rawDy) < 0.0
                    && now >= lastMoveTime && (now - lastMoveTime) <= 400L) {
                magnetEscapeUntil = now + 1500L;
            }
            lastStepDx = rawDx;
            lastStepDy = rawDy;
            lastMoveTime = now;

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

        /* 2-finger gesture disambiguation: Swipe/Scroll (1-contact) vs Pinch-to-Zoom (2-contact). */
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
                contact(1, swipeOriginX, swipeOriginY, 0, 0);
            } else {
                return;
            }
        }

        if (p2Mode == P2_SWIPE) {
            int swipeDx = (int)Math.round((double)rawDx * ((double)width / (double)pad) * SWIPE_GAIN);
            int swipeDy = (int)Math.round((double)rawDy * ((double)width / (double)pad) * SWIPE_GAIN);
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
