package com.luka.carplay.input;

import de.esolutions.hmi.widgets.audi.evo.high.RedrawContextHigh;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.ScreenRendererHigh;

import de.audi.atip.hmi.view.Screen;
import de.esolutions.hmi.widgets.audi.base.AbstractScreenWidget;
import de.esolutions.hmi.widgets.audi.base.eal.*;

/** Lives on the TerminalMode screen root, below Audi's popup layers. HMI thread only. */
final class CarPlayCursorRing {
    private final RedrawContextHigh context = new RedrawContextHigh();
    private EALManager manager;
    private IWrappedNode3D parent;
    private IWrappedNode3DQuickDraw ring;
    private int lastX, lastY;
    private float lastAlpha = -1.0F;
    private boolean lastMoving, lastPressed;
    private static final int SIZE = 64;

    public boolean draw(Screen screen, int x, int y, boolean moving, boolean pressed, float alpha) {
        if (!(screen instanceof AbstractScreenWidget)
                || !(((AbstractScreenWidget)screen).getRenderer() instanceof ScreenRendererHigh)) return false;
        ScreenRendererHigh renderer = (ScreenRendererHigh)((AbstractScreenWidget)screen).getRenderer();
        context.parentNode = null;
        renderer.prepareRedrawContextForChildren(context, null);
        IWrappedNode3D root = context.parentNode;
        if (root == null || !root.isValid()) return false;
        if (ring == null || !ring.isValid() || parent != root) {
            clear();
            parent = root;
            manager = ((HMITerminalEAL)screen.getTerminal()).getEALManager();
            ring = manager.createQuickDrawNode3D(parent, "CarPlayPadRing", SIZE, SIZE, 0);
            if (ring == null) return false;
            ring.setLineWidth(3.0F);
            ring.setLineColor(EALManager.createColorCode(-1));
            for (int i = 0; i <= 48; i++) {
                double angle = i * Math.PI / 24;
                ring.add((float)(32 + 21 * Math.cos(angle)), (float)(32 + 21 * Math.sin(angle)));
            }
        }
        if (x == lastX && y == lastY && moving == lastMoving && pressed == lastPressed && alpha == lastAlpha) return true;
        float scale = moving ? 1.25F : 0.85F;
        if (pressed) scale *= 0.82F;
        if (lastAlpha < 0 || moving != lastMoving || pressed != lastPressed) ring.setScale(scale, scale, 1.0F);
        // The QuickDraw mesh is centred on its local origin (WrappedNode3DQuickDraw.add).
        if (lastAlpha < 0 || x != lastX || y != lastY) ring.setPosition(x, y, 0.0F);
        if (lastAlpha < 0) ring.setVisible(true);
        if (alpha != lastAlpha) ring.setOpacity(alpha);
        lastX = x; lastY = y; lastMoving = moving; lastPressed = pressed; lastAlpha = alpha;
        manager.getScreensLayer().setInvalid(true);
        manager.fireRenderEvent();
        return true;
    }

    public void clear() {
        if (ring != null && ring.isValid()) {
            ring.setVisible(false);
            manager.destroy(ring);
            manager.getScreensLayer().setInvalid(true);
            manager.fireRenderEvent();
        }
        lastAlpha = -1.0F;
        ring = null; parent = null; manager = null;
    }
}
