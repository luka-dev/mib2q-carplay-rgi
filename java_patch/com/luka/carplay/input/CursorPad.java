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
    private long lastInput;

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
            old.pinch.release();
            current = null;
            // Abandon the old phone. A pending UI tick disposes only this instance's ring.
            old.captured = false;
        }
    }

    public static synchronized void stockInput(DSICarplaySafe d) {
        if (current != null && current.destination == d) {
            current.visible = false;
            try { current.gestures.cancel(); }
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

    public void touch(int count, int x, int y, int bx, int by, boolean pair) {
        if (pair) {
            pinch.touch(count, x, y, bx, by);
            return;
        }
        org.dsi.ifc.carplay.TouchEvent a = new org.dsi.ifc.carplay.TouchEvent(x, y);
        org.dsi.ifc.carplay.TouchEvent[] points = new org.dsi.ifc.carplay.TouchEvent[]{a};
        destination.postTouchEvent(1, count, points);
    }

    private void schedule() {
        if (scheduled) return;
        hmi.getEventDispatcher().postEvent(new RunnableEvent(this), 80L);
        scheduled = true;
    }

    private boolean draw(Screen screen, float opacity) {
        moving = CarPlayApp.cursorVehicleMoving();
        return ring.draw(screen, ox + gestures.x(), oy + gestures.y(), moving, opacity);
    }

    public void run() {
        synchronized (CursorPad.class) {
            scheduled = false;
            try {
                Screen screen = current == this && visible ? foreground() : null;
                long elapsed = fw.getMonotonicTime() - lastInput;
                // A lost pad-up must not refresh an old gesture indefinitely.
                if (current == this && gestures.touching() && elapsed > 3000) gestures.cancel();
                long idle = gestures.touching() ? 0 : elapsed;
                if (screen == null || idle >= 850) {
                    if (current == this) gestures.cancel();
                    visible = false; ring.clear();
                } else {
                    pinch.renew();
                    if (idle > 600 || moving != CarPlayApp.cursorVehicleMoving())
                        draw(screen, Math.min(1.0F, (850 - idle) / 250.0F));
                    schedule();
                }
            } catch (RuntimeException e) { fail(e); }
            catch (LinkageError e) { fail(e); }
        }
    }

    private void fail(Throwable e) {
        failed = true; visible = false;
        try { gestures.cancel(); } catch (RuntimeException ignored) { }
        try { ring.clear(); } catch (RuntimeException ignored) { } catch (LinkageError ignored) { }
        Log.w("CursorPad", "Using stock input for this session: " + e);
    }

    private static synchronized boolean handle(VirtualButtonModelGUI m, int terminal, TouchEvent event, int phase) {
        CursorPad pad = current;
        if (pad == null || terminal != 0
                || (m.getID() != ICoreTerminalModeModelBank.TERMINAL_MODE_TOUCH_MEDIA_HANDLER_VIRTUAL_BUTTON
                    && m.getID() != ICoreTerminalModeModelBank.TERMINAL_MODE_VIRTUAL_BUTTON)) return false;
        if (event == null || event.getID() != (phase == 0 ? TouchEvent.TOUCH_PAD_PRESSED
                : phase == 2 ? TouchEvent.TOUCH_PAD_RELEASED : TouchEvent.TOUCH_PAD_MOVED_ABS)) return false;
        boolean owned = pad.captured;
        try {
            if (phase == 0 && owned) { pad.gestures.cancel(); pad.gestures.sample(0,0,0,0,true,0); pad.captured = false; }
            if (pad.failed) return owned;
            Screen screen = pad.foreground();
            if (screen == null || event.isConsumed()) {
                pad.gestures.cancel(); pad.visible = false;
                return owned;
            }
            if (phase == 0) {
                if (event.isPalm() || !pad.draw(screen, 1.0F)) return false;
                pad.captured = true;
            } else if (!pad.captured) return false;
            pad.lastInput = pad.fw.getMonotonicTime();
            pad.gestures.sample(phase == 2 ? 0 : event.getFingerCount(), event.getX(), event.getY(),
                event.getDistance(), event.isPalm(), pad.lastInput);
            if (phase != 2 && pad.gestures.touching()) {
                pad.visible = phase == 0 || pad.draw(screen, 1.0F);
                if (!pad.visible) pad.gestures.cancel();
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
                pad.gestures.sample(0,0,0,0,true,0);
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
