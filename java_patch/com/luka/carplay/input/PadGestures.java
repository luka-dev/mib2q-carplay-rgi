package com.luka.carplay.input;

/** All positions sent to the phone are local to its negotiated video viewport. */
public final class PadGestures {
    public interface Output {
        void click(int x, int y);
        boolean hasPairInput();
        void touch(int count, int x, int y, int secondX, int secondY, boolean pair);
    }
    private final int width, height, pad;
    private final boolean rightDock;
    private final Output output;
    private int x, y, startX, startY, originX, originY;
    private boolean pairInput;
    private int halfX, halfY;
    private int fingers, sent, firstX, firstY, secondX, secondY;
    private long downAt, ignoreHardwareTapUntil = -1;
    private boolean blocked, tap, hardwareClicked;

    public PadGestures(int w, int h, int resolution, boolean rhd, Output out) {
        width = w; height = h; pad = resolution; rightDock = rhd; output = out;
        x = w / 2; y = h / 2;
    }

    private static int clip(int v, int max) { return Math.max(0, Math.min(max, v)); }
    private int pixels(int delta) { return delta * width / pad; }
    public int x() { return dock(true); }
    public int y() { return dock(false); }
    public boolean touching() { return fingers > 0 && !blocked; }

    // Mild attraction near the three app slots. Raw motion stays continuous
    // underneath, so crossing a dock icon never traps the pointer.
    private int dock(boolean horizontal) {
        int edge = height / 14;
        int dockX = rightDock ? width - 1 - edge : edge;
        int raw = horizontal ? x : y;
        if (fingers == 2 || Math.abs(x - dockX) > edge / 2) return raw;
        for (int i = 0; i < 3; i++) {
            int dockY = height * (30 + 17 * i) / 100;
            if (Math.abs(y - dockY) <= height / 26)
                return (raw + (horizontal ? dockX : dockY)) / 2;
        }
        return raw;
    }

    public void cancel() {
        release();
        if (fingers != 0) blocked = true;
        tap = false;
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

    public boolean hardwareTap(long now) {
        if (blocked || fingers > 1 || now <= ignoreHardwareTapUntil || (fingers == 1 && hardwareClicked))
            return false;
        output.click(x(), y());
        hardwareClicked = fingers == 1;
        tap = false;
        return true;
    }

    public void sample(int count, int px, int py, int distance, int angle, boolean palm, long now) {
        if (count == 0) {
            if (fingers != 0) {
                if (!palm && !blocked && fingers == 1 && tap && now >= downAt && now - downAt <= 280) {
                    output.click(x(), y());
                    ignoreHardwareTapUntil = now + 280;
                } else if (hardwareClicked || blocked || fingers > 1 || palm) {
                    ignoreHardwareTapUntil = now + 280;
                }
            }
            release();
            fingers = 0; blocked = false; tap = false;
            return;
        }
        if (palm || count < 0 || count > 2 || px < 0 || px >= pad || py < 0 || py >= pad) {
            cancel(); blocked = true; fingers = count; return;
        }
        if (blocked) return;
        if (count != fingers) {
            if (fingers == 2) { cancel(); return; } // trailing finger cannot click
            // Start a two-finger gesture exactly where the pointer was displayed.
            if (count == 2) { int snappedX = x(); y = y(); x = snappedX; }
            hardwareClicked = false;
            ignoreHardwareTapUntil = -1;
            originX = x; originY = y; startX = px; startY = py;
            if (count == 2) {
                pairInput = output.hasPairInput();
                halfX = halfY = 0;
            }
            downAt = now;
            tap = count == 1; fingers = count;
            if (count == 1) return;
        }
        int dx = pixels(px - startX), dy = pixels(py - startY);
        if (count == 1) {
            if (Math.max(Math.abs(dx), Math.abs(dy)) > 8) tap = false;
            x = clip(originX + dx, width - 1); y = clip(originY + dy, height - 1);
            // Re-anchor at an edge, so reversing direction moves immediately.
            if (x != originX + dx) { originX = x; startX = px; }
            if (y != originY + dy) { originY = y; startY = py; }
            return;
        }

        int cx = clip(originX + dx, width - 1), cy = clip(originY + dy, height - 1);
        if (pairInput) {
            updatePair(cx, cy, distance, angle);
        } else {
            // Older hooks have no two-contact device. Preserve their DSI drag.
            if (sent == 0) {
                if (Math.max(Math.abs(dx), Math.abs(dy)) < 12) return;
                contact(1, originX, originY, 0, 0);
            }
            if (cx != firstX || cy != firstY) contact(1, cx, cy, 0, 0);
        }
    }

    private void updatePair(int cx, int cy, int distance, int angle) {
        if (distance > 0) {
            // MU1316 TouchpadDebugController: half-span = distance * 10/7,
            // angle unit = 1.5 degrees. The panel supplies an unoriented axis.
            double radius = Math.min(distance, pad * 2) * (10.0 / 7.0) * width / pad;
            double radians = (angle % 120) * (Math.PI / 120.0);
            int hx = (int)Math.round(radius * Math.cos(radians));
            int hy = (int)Math.round(radius * Math.sin(radians));
            // Keep each HID slot on the nearest trajectory across an angle wrap.
            if (hx * halfX + hy * halfY < 0) { hx = -hx; hy = -hy; }
            halfX = hx;
            halfY = hy;
        } else if (sent == 0) {
            return; // The first two-finger sample can lack its separation.
        }
        int ax = clip(cx - halfX, width - 1), ay = clip(cy - halfY, height - 1);
        int bx = clip(cx + halfX, width - 1), by = clip(cy + halfY, height - 1);
        if (sent == 0 || ax != firstX || ay != firstY || bx != secondX || by != secondY)
            contact(2, ax, ay, bx, by);
    }
}
