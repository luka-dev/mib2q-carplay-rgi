package com.luka.carplay.input;

import com.luka.carplay.connectivity.CarPlaySettingsUi;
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

/**
 * Optional MU1316 touch-cursor controller.
 *  - Capacitive tap/touch-down wakes the cursor without moving or clicking.
 *  - Physical knob press (DDS_SELECT) clicks / click-and-drags while visible.
 *  - Physical knob turn (updateRotary) or other hard keys hide cursor immediately.
 *
 * The cursor has exactly one visual: the native QNX Screen overlay (displayable 97 in
 * main context 78, hook/touch_cursor/cursor_overlay.c).  There is no Java-drawn
 * fallback.  Whenever the pad is not in Cursor mode (MMI CarPlay settings, "Touchpad
 * Mode") or the native overlay is not ready, every pad event is handed back to the
 * stock path, which ends in TouchpadController's DPAD focus movement.
 */
public final class CursorPad implements PadGestures.Output, Runnable {
    private static final long IDLE_FADE_START_MS = 3800L;
    private static final long IDLE_HIDE_MS = 4500L;
    private static final long POPUP_FADE_COOLDOWN_MS = 350L;

    private static CursorPad current;
    private final IFrameworkAccess fw;
    private final DSICarplaySafe destination;
    private final PadGestures gestures;
    private final HMIService hmi;
    private final PinchTransport pinch = PinchTransport.get();
    private final NativeCursorTransport nativeCursor = NativeCursorTransport.get();
    private final int ox, oy;
    private boolean captured, visible, scheduled, failed, moving, knobPressConsumed;
    private int targetsSeq;
    private long lastInput;
    private long popupCooldownUntil;
    private Runnable pendingClickUp;
    private int clickX, clickY;
    /** Last logged input owner: 0 = not logged yet, 1 = cursor, 2 = DPAD. */
    private int loggedOwner;

    private CursorPad(IFrameworkAccess f, ITerminalModeConfiguration c, DSICarplaySafe d) {
        fw = f; hmi = f.getHMIService(); destination = d;
        ox = c.getScreenOffsetX(); oy = c.getScreenOffsetY();
        boolean rhd = c.isRightHandDrive();
        nativeCursor.setRightHandDrive(rhd);
        gestures = new PadGestures(c.getWindowResolutionX(), c.getWindowResolutionY(),
            c.getTouchPadResolutionX(), rhd, this);
        boolean cvMag = CarPlaySettingsUi.isCursorMagnetEnabled();
        gestures.setCvMagnetEnabled(cvMag);
        PadTrace.init(f.getMonotonicTime(), c.getWindowResolutionX(), c.getWindowResolutionY(),
            c.getTouchPadResolutionX(), rhd, cvMag, pinch.available());
    }

    /**
     * True while the pad drives the cursor: Cursor mode is selected and the native overlay
     * is composited (EVT_CURSOR_READY=1).  False hands the pad to the stock DPAD path.
     */
    private boolean cursorUsable() {
        boolean cursorMode = CarPlaySettingsUi.isTouchpadCursorMode();
        boolean usable = cursorMode && nativeCursor.available();
        int owner = usable ? 1 : 2;
        if (owner != loggedOwner) {
            loggedOwner = owner;
            Log.i("CursorPad", usable ? "Touchpad input: cursor"
                : cursorMode ? "Touchpad input: DPAD (native cursor overlay not ready)"
                : "Touchpad input: DPAD (selected in settings)");
        }
        return usable;
    }

    /** Drop the cursor and any touch it holds; the next pad event goes to the stock path. */
    private void release() {
        visible = false;
        finishClick();
        gestures.cancel();
        hideVisual();
    }

    /** Live toggle from MMI CarPlay Settings ("Touchpad Mode": Cursor / D-pad). */
    public static synchronized void touchpadModeChanged() {
        CursorPad pad = current;
        if (pad == null || pad.failed || pad.cursorUsable()) return;
        try { pad.release(); }
        catch (RuntimeException e) { pad.fail(e); }
        catch (LinkageError e) { pad.fail(e); }
    }

    /** Live toggle from MMI CarPlay Settings ("Cursor Snapping"). */
    public static synchronized void setCvMagnetEnabled(boolean enabled) {
        if (current != null) current.gestures.setCvMagnetEnabled(enabled);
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
            old.visible = false;
            try { old.hideVisual(); }
            catch (RuntimeException ignored) { } catch (LinkageError ignored) { }
            PadTrace.close();
            current = null;
            old.captured = false;
        }
    }

    /**
     * Immediately hide the cursor overlay whenever a native HMI popup (volume,
     * climate, OPS, user hint) opens over CarPlay so Display 4 returns to stock
     * 2-layer hardware blending ({16, 59}) before the popup composites.
     */
    public static synchronized void hideForPopup() {
        CursorPad pad = current;
        if (pad != null) {
            boolean wasActive = pad.visible || pad.captured || pad.gestures.touching() || pad.gestures.knobHeld();
            pad.visible = false;
            try {
                long now = pad.fw.getMonotonicTime();
                pad.popupCooldownUntil = now + POPUP_FADE_COOLDOWN_MS;
                PadTrace.popup(now, "hide");
                pad.setCursorLayer(false);
                if (wasActive) {
                    pad.finishClick();
                    pad.gestures.cancel();
                    pad.hideVisual();
                }
            } catch (RuntimeException ignored) {
            } catch (LinkageError ignored) {
            }
        }
    }

    /** Keep cursor suppressed through a partial popup's fade-out animation. */
    public static synchronized void notePopupHiding() {
        CursorPad pad = current;
        if (pad != null) {
            try {
                long now = pad.fw.getMonotonicTime();
                pad.popupCooldownUntil = now + POPUP_FADE_COOLDOWN_MS;
                PadTrace.popup(now, "hiding");
            } catch (RuntimeException ignored) {
            }
        }
    }

    /**
     * Physical rotary turn or non-DDS_SELECT hard key: immediately hide cursor
     * and release any active touch/drag with zero timer lag.
     */
    public static synchronized void stockInput(DSICarplaySafe d) {
        if (current != null && current.destination == d) {
            boolean wasVisible = current.visible;
            current.visible = false;
            try {
                PadTrace.stockInput(current.fw.getMonotonicTime());
                current.finishClick();
                current.gestures.cancel();
                if (wasVisible) current.hideVisual();
            } catch (RuntimeException e) {
                Log.w("CursorPad", "Touch release during knob takeover: " + e);
            } catch (LinkageError e) {
                Log.w("CursorPad", "Cursor hide during knob takeover: " + e);
            }
        }
    }

    /**
     * Physical rotary push button (DDS_SELECT): while the cursor is visible
     * (or a knob-drag is in progress), pressing the whole knob clicks/drags
     * at the cursor position and swallows the stock focus-select key.
     * Returns true if consumed, false to fall through to stock CarPlay select.
     */
    public static synchronized boolean knobKey(DSICarplaySafe d, boolean pressed) {
        CursorPad pad = current;
        if (pad == null || pad.destination != d || pad.failed) return false;
        try {
            if (pressed) {
                if (!pad.cursorUsable()) { pad.release(); return false; }
                Screen screen = pad.foreground();
                if (screen == null) {
                    pad.gestures.cancel(); pad.finishClick(); pad.visible = false; pad.hideVisual();
                    return false;
                }
                /* Swallow accidental knob push during 2-finger swipe/pinch (and its matching release). */
                if (pad.gestures.isTwoFingers()) {
                    pad.knobPressConsumed = true;
                    return true;
                }
                if (!pad.visible) return false;
                /* Synchronize latest CV targets BEFORE selecting click coordinates (no stale click). */
                long now = pad.fw.getMonotonicTime();
                pad.targetsSeq = pad.nativeCursor.syncTargets(pad.gestures, pad.targetsSeq, now);
                if (!pad.gestures.knobDown(now)) {
                    PadTrace.knob(now, true, false, pad.gestures.x(), pad.gestures.y(),
                        pad.gestures.magnetWidth(), pad.gestures.magnetHeight());
                    return false;
                }
                pad.knobPressConsumed = true;
                pad.lastInput = now;
                pad.visible = pad.draw(1.0F);
                PadTrace.knob(now, true, true, pad.gestures.x(), pad.gestures.y(),
                    pad.gestures.magnetWidth(), pad.gestures.magnetHeight());
                pad.schedule();
                return true;
            } else {
                if (pad.gestures.knobHeld()) {
                    pad.knobPressConsumed = false;
                    long now = pad.fw.getMonotonicTime();
                    pad.gestures.knobUp(now);
                    pad.lastInput = now;
                    Screen screen = pad.foreground();
                    if (screen != null && pad.visible) pad.visible = pad.draw(1.0F);
                    else { pad.visible = false; pad.hideVisual(); }
                    PadTrace.knob(now, false, true, pad.gestures.x(), pad.gestures.y(),
                        pad.gestures.magnetWidth(), pad.gestures.magnetHeight());
                    pad.schedule();
                    return true;
                }
                if (pad.knobPressConsumed) {
                    pad.knobPressConsumed = false;
                    return true;
                }
                return false;
            }
        } catch (RuntimeException e) {
            pad.fail(e);
            return false;
        } catch (LinkageError e) {
            pad.fail(e);
            return false;
        }
    }

    private Screen foreground() {
        if (!CarPlayApp.isActive()) return null;
        if (popupCooldownUntil > 0L && fw.getMonotonicTime() < popupCooldownUntil) return null;
        Screen screen = hmi.getRootWindow(0).getCurrentScreen();
        int ctx = hmi.getDisplayManager().getCurrentContextID(0);
        if (screen == null || screen.getID() != 3200000
                || (ctx != 78 && ctx != de.audi.tghu.fwhmi.DisplayManagerMIB2High.CTX_MAIN_CARPLAY_CURSOR))
            return null;
        IScreenManager screens = hmi.getScreenManager(0);
        if (screens.getCurrentConnectedScreen() != screen || screens.isScreenChangePending()
                || hmi.getPopupManager(0).isPopupVisible()) return null;
        IPartialPopupManager popups = hmi.getHMITerminal(0).getPartialPopupManager();
        if (popups.hasVisiblePopupInSlot(IPartialPopupManager.SLOT_DEFAULT_POPUPS)
                || popups.hasVisiblePopupInSlot(IPartialPopupManager.SLOT_POPINS_LEFT)
                || popups.hasVisiblePopupInSlot(IPartialPopupManager.SLOT_POPINS_RIGHT)
                || popups.hasVisiblePopupInSlot(IPartialPopupManager.SLOT_PARKING_POPUPS)
                || popups.hasVisiblePopupInSlot(IPartialPopupManager.SLOT_PARKING_POPUPS_2)
                || popups.hasVisiblePopupInSlot(IPartialPopupManager.SLOT_PARKING_POPUPS_3)
                || popups.hasVisiblePopupInSlot(IPartialPopupManager.SLOT_USER_HINTS)
                || popups.hasVisiblePopupInSlot(IPartialPopupManager.SLOT_OSD)) return null;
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
        PadTrace.click(fw.getMonotonicTime(), x, y);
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
        PadTrace.touch(fw.getMonotonicTime(), count, x, y, bx, by, pair);
        finishClick();
        if (pair) {
            pinch.touch(count, x, y, bx, by);
            return;
        }
        singleTouch(count, x, y);
    }

    private void schedule() {
        if (scheduled) return;
        long periodMs = gestures.isCoasting() ? 20L : 80L;
        hmi.getEventDispatcher().postEvent(new RunnableEvent(this), periodMs);
        scheduled = true;
    }

    private void setCursorLayer(boolean on) {
        try {
            Object dm = hmi != null ? hmi.getDisplayManager() : null;
            if (dm instanceof de.audi.tghu.fwhmi.DisplayManagerMIB2High) {
                ((de.audi.tghu.fwhmi.DisplayManagerMIB2High) dm).setCarPlayCursorVisible(on);
            }
        } catch (Throwable ignored) {
        }
    }

    private void hideVisual() {
        setCursorLayer(false);
        nativeCursor.hide();
        nativeCursor.clearTargets();
        gestures.setDynamicTargets(null, 0);
    }

    /** Shows the native cursor.  False = it is not on screen, so the caller must not own the pad. */
    private boolean draw(float opacity) {
        if (!cursorUsable()) return false;
        moving = CarPlayApp.cursorVehicleMoving();
        targetsSeq = nativeCursor.syncTargets(gestures, targetsSeq, fw.getMonotonicTime());
        boolean shown = nativeCursor.show(ox + gestures.x(), oy + gestures.y(), moving, gestures.knobHeld(),
            opacity, gestures.magnetWidth(), gestures.magnetHeight());
        if (shown) setCursorLayer(true);
        return shown;
    }

    public void run() {
        synchronized (CursorPad.class) {
            scheduled = false;
            /* Never let a superseded session's runnable touch the shared native overlay. */
            if (current != this) return;
            try {
                boolean active = gestures.touching() || gestures.knobHeld() || gestures.isCoasting();
                Screen screen = (visible || active) ? foreground() : null;
                long now = fw.getMonotonicTime();
                long elapsed = now - lastInput;
                /* Soft resting-finger timeout: releases stale touch without blocking future motion! */
                if (gestures.touching() && !gestures.knobHeld() && elapsed > 3000L)
                    gestures.softTimeout();
                boolean moved = gestures.tick(now);
                if (visible) {
                    int nextSeq = nativeCursor.syncTargets(gestures, targetsSeq, now);
                    if (nextSeq != targetsSeq) {
                        targetsSeq = nextSeq;
                        moved = true;
                    }
                }
                long idle = (gestures.touching() || gestures.knobHeld() || gestures.isCoasting()) ? 0L : elapsed;
                if (screen == null || idle >= IDLE_HIDE_MS || !cursorUsable()) {
                    finishClick(); gestures.cancel();
                    visible = false; hideVisual();
                } else {
                    pinch.renew();
                    if (visible && (moved || idle > IDLE_FADE_START_MS || moving != CarPlayApp.cursorVehicleMoving())) {
                        float alpha = idle > IDLE_FADE_START_MS
                            ? Math.min(1.0F, (IDLE_HIDE_MS - idle) / (float)(IDLE_HIDE_MS - IDLE_FADE_START_MS))
                            : 1.0F;
                        draw(alpha);
                    }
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
        try { hideVisual(); } catch (RuntimeException ignored) { } catch (LinkageError ignored) { }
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
            return owned; /* companion to the absolute stream during a captured gesture */
        if (!hardwareTap && id != (phase == 0 ? TouchEvent.TOUCH_PAD_PRESSED
                : phase == 2 ? TouchEvent.TOUCH_PAD_RELEASED : TouchEvent.TOUCH_PAD_MOVED_ABS)) return false;
        boolean released = false;
        try {
            if (pad.failed) return false;
            if (!pad.cursorUsable()) {
                /* DPAD mode, or no composited native cursor: stock owns the pad.  Only the
                 * rest of a gesture the cursor already captured is swallowed. */
                if (owned || pad.visible) pad.release();
                return owned;
            }
            Screen screen = pad.foreground();
            if (screen == null || event.isConsumed()) {
                PadTrace.pad(pad.fw.getMonotonicTime(), phase, id, event.getFingerCount(),
                    event.getX(), event.getY(), event.getDistance(), event.getAngle(),
                    event.isPalm(), event.isConsumed(), screen != null,
                    pad.gestures.x(), pad.gestures.y(),
                    pad.gestures.magnetWidth(), pad.gestures.magnetHeight(), false);
                pad.gestures.cancel(); pad.finishClick(); pad.visible = false; pad.hideVisual();
                return owned;
            }
            if (hardwareTap) {
                /* Capacitive tap only wakes/shows cursor at current position; never clicks or moves. */
                long now = pad.fw.getMonotonicTime();
                boolean woke = !event.isPalm() && pad.gestures.hardwareTap(now);
                if (woke) {
                    pad.lastInput = now;
                    pad.visible = pad.draw(1.0F);
                    pad.schedule();
                }
                PadTrace.hardwareTap(now, id, event.getX(), event.getY(), event.isPalm(), woke,
                    pad.gestures.x(), pad.gestures.y());
                return true;
            }
            if (phase == 0) {
                if (event.isPalm()) {
                    PadTrace.pad(pad.fw.getMonotonicTime(), phase, id, event.getFingerCount(),
                        event.getX(), event.getY(), event.getDistance(), event.getAngle(),
                        true, false, true, pad.gestures.x(), pad.gestures.y(),
                        pad.gestures.magnetWidth(), pad.gestures.magnetHeight(), pad.visible);
                    pad.gestures.cancel(); return owned;
                }
                if (!owned && event.getFingerCount() == 1 && !pad.draw(1.0F)) return false;
                pad.captured = true;
            } else if (!pad.captured) return false;
            pad.lastInput = pad.fw.getMonotonicTime();
            pad.gestures.sample(phase == 2 ? 0 : event.getFingerCount(), event.getX(), event.getY(),
                event.getDistance(), event.getAngle(), event.isPalm(), pad.lastInput);
            if (phase == 2) released = true;
            if (event.getFingerCount() == 2 && phase != 2) {
                if (pad.visible) pad.hideVisual();
                pad.visible = false;
            } else if (phase == 2) {
                /* Sync visual immediately on lift so captured/magnetized state never desyncs. */
                if (pad.visible) pad.visible = pad.draw(1.0F);
            } else if (pad.gestures.touching()) {
                pad.visible = true;
                if (phase == 1 && event.getFingerCount() == 1 && !pad.draw(1.0F)) {
                    /* The overlay went away mid-gesture: never steer an invisible cursor. */
                    pad.release();
                }
            }
            PadTrace.pad(pad.lastInput, phase, id, event.getFingerCount(),
                event.getX(), event.getY(), event.getDistance(), event.getAngle(),
                event.isPalm(), false, true, pad.gestures.x(), pad.gestures.y(),
                pad.gestures.magnetWidth(), pad.gestures.magnetHeight(), pad.visible);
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
                /* Also clear a suppressed contact whose release arrived under a popup
                 * (without wiping flick coasting started by a normal release above). */
                if (!released) pad.gestures.sample(0,0,0,0,0,true,0);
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
