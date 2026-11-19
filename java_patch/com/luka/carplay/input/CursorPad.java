package com.luka.carplay.input;

import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.framework.Log;
import de.audi.app.terminalmode.ITerminalModeConfiguration;
import de.audi.app.terminalmode.dsi.carplay.DSICarplaySafe;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.HMIService;
import de.audi.atip.hmi.event.RunnableEvent;
import de.audi.atip.hmi.event.TouchEvent;
import de.audi.atip.hmi.modelaccess.VirtualButtonModelGUI;
import de.audi.atip.hmi.view.IPartialPopupManager;
import de.audi.atip.hmi.view.IScreenManager;
import de.audi.atip.hmi.view.Screen;
import de.audi.atip.model.ICoreTerminalModeModelBank;

/** Optional MU1316 input source. The widget calls these methods on Audi's HMI dispatcher. */
public final class CursorPad implements PadGestures.Output, Runnable {
    private static CursorPad current;
    private final IFrameworkAccess fw;
    private final DSICarplaySafe destination;
    private final CarPlayCursorRing ring = new CarPlayCursorRing();
    private final PadGestures gestures;
    private final HMIService hmi;
    private final PinchTransport pinch = PinchTransport.get();
    private final int ox, oy;
    private boolean captured, visible, scheduled, failed, moving;
    private long lastInput, lastPaint;
    private Runnable pendingClickUp;
    private int clickX, clickY;
    private boolean paintQueued;
    private final Runnable paint = new Runnable() {
        public void run() {
            synchronized (CursorPad.class) {
                paintQueued = false;
                if (current != CursorPad.this || !visible) return;
                try {
                    Screen screen = foreground();
                    if (screen != null) visible = draw(screen, 1.0F);
                    else { gestures.cancel(); finishClick(); visible = false; ring.clear(); }
                } catch (RuntimeException e) { fail(e); }
                catch (LinkageError e) { fail(e); }
            }
        }
    };

    private CursorPad(IFrameworkAccess f, ITerminalModeConfiguration c, DSICarplaySafe d) {
        fw = f; hmi = f.getHMIService(); destination = d;
        ox = c.getScreenOffsetX(); oy = c.getScreenOffsetY();
        gestures = new PadGestures(c.getWindowResolutionX(), c.getWindowResolutionY(),
            c.getTouchPadResolutionX(), c.isRightHandDrive(), this);
    }

    public static synchronized boolean start(IFrameworkAccess fw, ITerminalModeConfiguration c, DSICarplaySafe d) {
        if (current != null) stop(current.destination);
        try {
            if (!c.hasTouchpad() || c.hasTouchscreen() || fw.getKombiType() == 4
                    || c.getTouchPadResolutionX() != 1024 || c.getTouchPadResolutionY() != 1024
                    || c.getWindowResolutionX() != 1024 || c.getWindowResolutionY() != 480) return false;
            current = new CursorPad(fw, c, d);
            return true;
        } catch (RuntimeException e) {
            Log.w("CursorPad", "Stock input selected: " + e);
        } catch (LinkageError e) {
            Log.w("CursorPad", "Stock input selected: " + e);
        }
        return false;
    }

    public static synchronized void disconnect() {
        if (current != null) stop(current.destination);
    }

    public static synchronized void ending(DSICarplaySafe d) {
        if (current != null && current.destination == d) {
            try { current.gestures.cancel(); }
            catch (RuntimeException e) { Log.w("CursorPad", "Touch release during teardown: " + e); }
            finally { stop(d); }
        }
    }

    public static synchronized void stop(DSICarplaySafe d) {
        if (current != null && current.destination == d) {
            CursorPad old = current;
            try { old.finishClick(); }
            catch (RuntimeException e) { Log.w("CursorPad", "Tap release during teardown: " + e); }
            old.pinch.release();
            current = null;
            // Abandon the old phone. A pending UI tick disposes only this instance's ring.
            old.captured = false;
        }
    }

    public static synchronized void stockInput(DSICarplaySafe d) {
        if (current != null && current.destination == d) {
            current.visible = false;
            try { current.finishClick(); current.gestures.cancel(); }
            catch (RuntimeException e) { Log.w("CursorPad", "Touch release during knob takeover: " + e); }
        }
    }

    private Screen foreground() {
        if (!CarPlayApp.isActive()) return null;
        Screen screen = hmi.getRootWindow(0).getCurrentScreen();
        if (screen == null || screen.getID() != 3200000 || hmi.getDisplayManager().getCurrentContextID(0) != 78)
            return null;
        IScreenManager screens = hmi.getScreenManager(0);
        if (screens.getCurrentConnectedScreen() != screen || screens.isScreenChangePending()
                || hmi.getPopupManager(0).isPopupVisible()) return null;
        IPartialPopupManager popups = hmi.getHMITerminal(0).getPartialPopupManager();
        if (popups.hasVisiblePopupInSlot(4) || popups.hasVisiblePopupInSlot(8)
                || popups.hasVisiblePopupInSlot(9)) return null;
        return screen;
    }

    private void singleTouch(int count, int x, int y) {
        org.dsi.ifc.carplay.TouchEvent a = new org.dsi.ifc.carplay.TouchEvent(x, y);
        destination.postTouchEvent(1, count, new org.dsi.ifc.carplay.TouchEvent[]{a});
    }

    private void finishClick() {
        if (pendingClickUp == null) return;
        pendingClickUp = null;
        singleTouch(0, clickX, clickY);
    }

    public void click(int x, int y) {
        finishClick();
        clickX = x; clickY = y;
        pendingClickUp = new Runnable() {
            public void run() {
                synchronized (CursorPad.class) {
                    if (pendingClickUp == this) {
                        try { finishClick(); }
                        catch (RuntimeException e) { fail(e); }
                    }
                }
            }
        };
        try {
            singleTouch(1, x, y);
            hmi.getEventDispatcher().postEvent(new RunnableEvent(pendingClickUp), 45L);
        } catch (RuntimeException e) {
            finishClick();
            throw e;
        }
    }

    public boolean hasPairInput() { return pinch.available(); }

    public void touch(int count, int x, int y, int bx, int by, boolean pair) {
        finishClick();
        if (pair) {
            pinch.touch(count, x, y, bx, by);
            return;
        }
        singleTouch(count, x, y);
    }

    private void schedule() {
        if (scheduled) return;
        hmi.getEventDispatcher().postEvent(new RunnableEvent(this), 80L);
        scheduled = true;
    }

    private boolean draw(Screen screen, float opacity) {
        lastPaint = fw.getMonotonicTime();
        moving = CarPlayApp.cursorVehicleMoving();
        return ring.draw(screen, ox + gestures.x(), oy + gestures.y(), moving, opacity);
    }

    public void run() {
        synchronized (CursorPad.class) {
            scheduled = false;
            try {
                Screen screen = current == this && (visible || gestures.touching()) ? foreground() : null;
                long elapsed = fw.getMonotonicTime() - lastInput;
                // A lost pad-up must not refresh an old gesture indefinitely.
                if (current == this && gestures.touching() && elapsed > 3000) gestures.cancel();
                long idle = gestures.touching() ? 0 : elapsed;
                if (screen == null || idle >= 850) {
                    if (current == this) gestures.cancel();
                    visible = false; ring.clear();
                } else {
                    pinch.renew();
                    if (visible && (idle > 600 || moving != CarPlayApp.cursorVehicleMoving()))
                        draw(screen, Math.min(1.0F, (850 - idle) / 250.0F));
                    schedule();
                }
            } catch (RuntimeException e) { fail(e); }
            catch (LinkageError e) { fail(e); }
        }
    }

    private void fail(Throwable e) {
        failed = true; visible = false;
        try { finishClick(); } catch (RuntimeException ignored) { }
        try { gestures.cancel(); } catch (RuntimeException ignored) { }
        try { ring.clear(); } catch (RuntimeException ignored) { } catch (LinkageError ignored) { }
        Log.w("CursorPad", "Using stock input for this session: " + e);
    }

    private static synchronized boolean handle(VirtualButtonModelGUI m, int terminal, TouchEvent event, int phase) {
        CursorPad pad = current;
        if (pad == null || terminal != 0
                || (m.getID() != ICoreTerminalModeModelBank.TERMINAL_MODE_TOUCH_MEDIA_HANDLER_VIRTUAL_BUTTON
                    && m.getID() != ICoreTerminalModeModelBank.TERMINAL_MODE_VIRTUAL_BUTTON)) return false;
        if (event == null) return false;
        int id = event.getID();
        boolean hardwareTap = phase == 0 &&
            (id == TouchEvent.TOUCH_PAD_TAPPED || id == TouchEvent.TOUCH_PAD_DOUBLETAPPED);
        boolean owned = pad.captured;
        if (phase == 1 && (id == TouchEvent.TOUCH_PAD_MOVED_REL || id == TouchEvent.TOUCH_PAD_SCROLL))
            return owned; // companion to the absolute stream during a captured gesture
        if (!hardwareTap && id != (phase == 0 ? TouchEvent.TOUCH_PAD_PRESSED
                : phase == 2 ? TouchEvent.TOUCH_PAD_RELEASED : TouchEvent.TOUCH_PAD_MOVED_ABS)) return false;
        try {
            if (pad.failed) return false;
            Screen screen = pad.foreground();
            if (screen == null || event.isConsumed()) {
                pad.gestures.cancel(); pad.finishClick(); pad.visible = false;
                return owned;
            }
            if (hardwareTap) {
                long now = pad.fw.getMonotonicTime();
                if (!event.isPalm() && pad.gestures.hardwareTap(now)) {
                    pad.lastInput = now;
                    pad.visible = pad.draw(screen, 1.0F);
                    pad.schedule();
                }
                return true;
            }
            if (phase == 0) {
                if (event.isPalm()) { pad.gestures.cancel(); return owned; }
                if (!owned && event.getFingerCount() == 1 && !pad.draw(screen, 1.0F)) return false;
                pad.captured = true;
            } else if (!pad.captured) return false;
            pad.lastInput = pad.fw.getMonotonicTime();
            pad.gestures.sample(phase == 2 ? 0 : event.getFingerCount(), event.getX(), event.getY(),
                event.getDistance(), event.getAngle(), event.isPalm(), pad.lastInput);
            if (event.getFingerCount() == 2 && phase != 2) {
                if (pad.visible) pad.ring.clear();
                pad.visible = false;
            } else if (phase != 2 && pad.gestures.touching()) {
                pad.visible = true;
                if (phase == 1 && event.getFingerCount() == 1 && !pad.paintQueued) {
                    long delay = 16L - (pad.lastInput - pad.lastPaint);
                    if (delay <= 0) pad.visible = pad.draw(screen, 1.0F);
                    else {
                        pad.paintQueued = true;
                        pad.hmi.getEventDispatcher().postEvent(new RunnableEvent(pad.paint), delay);
                    }
                }
            }
            pad.schedule();
            return true;
        } catch (RuntimeException e) {
            pad.fail(e);
            return owned;
        } catch (LinkageError e) {
            pad.fail(e);
            return owned;
        } finally {
            if (phase == 2) {
                pad.captured = false;
                // Also clear a suppressed contact whose release arrived under a popup.
                pad.gestures.sample(0,0,0,0,0,true,0);
            }
        }
    }

    public static void touchPadPressed(VirtualButtonModelGUI m, int x, int y, int t, TouchEvent e) {
        if (!handle(m,t,e,0)) m.touchPadPressed(x,y,t);
    }
    public static void touchPadPositionMoved(VirtualButtonModelGUI m, int sx, int sy, int x, int y, int t, TouchEvent e) {
        if (!handle(m,t,e,1)) m.touchPadPositionMoved(sx,sy,x,y,t);
    }
    public static void touchPadReleased(VirtualButtonModelGUI m, int x, int y, int t, TouchEvent e) {
        if (!handle(m,t,e,2)) m.touchPadReleased(x,y,t);
    }
}
