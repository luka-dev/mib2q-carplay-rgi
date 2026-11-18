package com.luka.carplay.input;

/** All positions sent to the phone are local to its negotiated video viewport. */
public final class PadGestures {
    public interface Output {
        void touch(int count, int x, int y, int secondX, int secondY, boolean pair);
    }
    private final int width, height, pad;
    private final boolean rightDock;
    private final Output output;
    private int x, y, startX, startY, originX, originY, startDistance;
    private int fingers, sent, firstX, firstY, secondX, secondY;
    private long downAt;
    private boolean blocked, tap;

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

    public void sample(int count, int px, int py, int distance, boolean palm, long now) {
        if (count == 0) {
            if (!palm && !blocked && fingers == 1 && tap && now >= downAt && now - downAt <= 280)
                contact(1, x(), y(), 0, 0);
            release();
            fingers = 0; blocked = false; tap = false;
            return;
        }
        if (palm || count < 0 || count > 2 || px < 0 || px >= pad || py < 0 || py >= pad) {
            cancel(); blocked = true; fingers = count; return;
        }
        if (blocked) return;
        distance = clip(distance, pad * 2);
        if (count != fingers) {
            if (fingers == 2) { cancel(); return; } // trailing finger cannot click
            // Start a two-finger gesture exactly where the pointer was displayed.
            if (count == 2) { int snappedX = x(); y = y(); x = snappedX; }
            originX = x; originY = y; startX = px; startY = py;
            startDistance = distance; downAt = now;
            tap = count == 1; fingers = count;
            return;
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

        int spread = pixels(distance - startDistance);
        if (sent == 0) {
            int motion = Math.max(Math.abs(dx), Math.abs(dy));
            if (Math.max(motion, Math.abs(spread)) < 12) return;
            if (Math.abs(spread) > motion) pinch(0, 0, 0);
            else contact(1, originX, originY, 0, 0);
        }
        if (sent == 2) pinch(dx, dy, spread);
        else contact(1, clip(originX + dx, width - 1), clip(originY + dy, height - 1), 0, 0);
    }

    private void pinch(int dx, int dy, int spread) {
        int half = Math.max(4, Math.min(width / 2 - 1, height / 8 + spread / 2));
        int mid = Math.max(half, Math.min(width - 1 - half, originX + dx));
        int cy = clip(originY + dy, height - 1);
        contact(2, mid - half, cy, mid + half, cy);
    }
}
