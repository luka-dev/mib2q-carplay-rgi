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
import de.audi.atip.hmi.view.IPartialPopupController;
import de.audi.atip.hmi.view.IPartialPopupManager;
import de.audi.atip.hmi.view.IScreenManager;
import de.audi.atip.hmi.view.Screen;
import de.audi.atip.model.ICoreTerminalModeModelBank;

/**
 * MU1316/MHI2Q touch-cursor controller.
 *  - Deliberate 1-finger slide (>= ~1.85 mm) or 2-finger gesture wakes the hidden cursor;
 *    bare touch-down / knob-click finger squish / capacitive tap while hidden never pop up
 *    the cursor, so pressing the physical knob always lands on the stock CarPlay focus.
 *  - Physical knob press (DDS_SELECT) clicks / click-and-drags while visible (after a brief
 *    post-wake brush guard).
 *  - Physical knob turn (updateRotary) or other hard keys hide cursor immediately.
 *
 * The cursor has exactly one visual: the native QNX Screen overlay (displayable 97 in
 * main context 78, hook/touch_cursor/cursor_overlay.c).  There is no Java-drawn
 * fallback and no silent fallback to DPAD when Cursor mode is selected:
 *  - Touchpad Mode = Cursor: DPAD is strictly OFF; if the native overlay is not ready,
 *    touchpad events on the CarPlay screen are swallowed rather than routed to DPAD.
 *  - Touchpad Mode = D-pad: touchpad events go to the stock path (TouchpadController).
 */
public final class CursorPad implements PadGestures.Output, Runnable {
    private static final long IDLE_FADE_START_MS = 3800L;
    private static final long IDLE_HIDE_MS = 4500L;
    /** After 10 s of inactivity, next wake starts cleanly from the screen center. */
    private static final long RECENTER_IDLE_MS = 10000L;
    /** Minimum 1-finger slide (pad units, ~1.85 mm on 45 mm B9 pad) required to wake a hidden cursor. */
    private static final double WAKE_MOVE_PAD = 42.0;
    /** Ignore rim-to-top brush right after rotating/clicking the physical knob. */
    private static final long STOCK_INPUT_WAKE_GUARD_MS = 250L;
    /** A knob press arriving immediately after cursor wake was an accidental brush during knob click. */
    private static final long WAKE_CLICK_GUARD_MS = 200L;

    private static CursorPad current;
    private final IFrameworkAccess fw;
    private final DSICarplaySafe destination;
    private final PadGestures gestures;
    private final HMIService hmi;
    private final PinchTransport pinch = PinchTransport.get();
    private final NativeCursorTransport nativeCursor = NativeCursorTransport.get();
    private final int ox, oy;
    private boolean captured, visible, wakePending, scheduled, failed, moving, knobPressConsumed;
    private int wakeDownX, wakeDownY;
    private long lastInput, wakeTime, stockInputGuardUntil;
    private Runnable pendingClickUp;
    private int clickX, clickY;
    /** Last logged input owner: 0 = not logged yet, 1 = cursor, 2 = cursor unavailable (DPAD off), 3 = DPAD. */
    private int loggedOwner;

    private CursorPad(IFrameworkAccess f, ITerminalModeConfiguration c, DSICarplaySafe d) {
        fw = f; hmi = f.getHMIService(); destination = d;
        ox = c.getScreenOffsetX(); oy = c.getScreenOffsetY();
        boolean rhd = c.isRightHandDrive();
        gestures = new PadGestures(c.getWindowResolutionX(), c.getWindowResolutionY(),
            c.getTouchPadResolutionX(), rhd, this);
        gestures.setGain(CarPlaySettingsUi.cursorGain());
        gestures.setDoubleTapEnabled(CarPlaySettingsUi.isCursorDoubleTapEnabled());
        PadTrace.init(f.getMonotonicTime(), c.getWindowResolutionX(), c.getWindowResolutionY(),
            c.getTouchPadResolutionX(), rhd, false, pinch.available());
    }

    /**
     * True while the pad actively drives the cursor: Cursor mode is selected and the native
     * overlay is composited (EVT_CURSOR_READY=1).
     */
    private boolean cursorUsable() {
        boolean cursorMode = CarPlaySettingsUi.isTouchpadCursorMode();
        boolean usable = cursorMode && nativeCursor.available();
        int owner = usable ? 1 : (cursorMode ? 2 : 3);
        if (owner != loggedOwner) {
            loggedOwner = owner;
            Log.i("CursorPad", usable ? "Touchpad input: cursor"
                : cursorMode ? "Touchpad input: cursor unavailable (native overlay not ready; DPAD disabled)"
                : "Touchpad input: DPAD (selected in settings)");
        }
        return usable;
    }

    /** Drop the cursor and any touch it holds. */
    private void release() {
        visible = false;
        wakePending = false;
        wakeTime = 0L;
        finishClick();
        gestures.cancel();
        hideVisual();
    }

    /** Live update from MMI CarPlay Settings ("Cursor Speed"). */
    public static synchronized void cursorSpeedChanged() {
        CursorPad pad = current;
        if (pad == null || pad.failed) return;
        pad.gestures.setGain(CarPlaySettingsUi.cursorGain());
    }

    /** Live update from MMI CarPlay Settings ("Physical Click" / "Double-Tap to Click"). */
    public static synchronized void clickSettingsChanged() {
        CursorPad pad = current;
        if (pad == null || pad.failed) return;
        pad.gestures.setDoubleTapEnabled(CarPlaySettingsUi.isCursorDoubleTapEnabled());
    }

    /** Reset cursor back to center when waking after >= 10 s of inactivity. */
    private boolean maybeRecenterOnWake(long now) {
        if (!visible && lastInput > 0L && now >= lastInput && (now - lastInput) >= RECENTER_IDLE_MS) {
            gestures.recenter();
            return true;
        }
        return false;
    }

    /** Live toggle from MMI CarPlay Settings ("Touchpad Mode": Cursor / D-pad). */
    public static synchronized void touchpadModeChanged() {
        if (CarPlaySettingsUi.isTouchpadCursorMode()) {
            TouchpadController.getInstance().onTouchEnd();
        }
        CursorPad pad = current;
        if (pad == null || pad.failed || pad.cursorUsable()) return;
        try { pad.release(); }
        catch (RuntimeException e) { pad.fail(e); }
        catch (LinkageError e) { pad.fail(e); }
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

    /** True while CursorPad has an active, non-failed instance on supported hardware. */
    public static synchronized boolean isActive() {
        return current != null && !current.failed;
    }

    /** Hide cursor visual and release any held touch without destroying the active instance
     *  (safe across transient TMDevice INVALID -> ACTIVE bounces). */
    public static synchronized void hideOnDeactivate() {
        CursorPad pad = current;
        if (pad == null || pad.failed) return;
        pad.captured = false;
        try { pad.release(); }
        catch (RuntimeException e) { pad.fail(e); }
        catch (LinkageError e) { pad.fail(e); }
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
            old.wakePending = false;
            old.wakeTime = 0L;
            old.captured = false;
            old.knobPressConsumed = false;
            try { old.hideVisual(); }
            catch (RuntimeException ignored) { } catch (LinkageError ignored) { }
            PadTrace.close();
            current = null;
            old.captured = false;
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
            current.wakePending = false;
            current.wakeTime = 0L;
            current.captured = false;
            try {
                long now = current.fw.getMonotonicTime();
                current.stockInputGuardUntil = now + STOCK_INPUT_WAKE_GUARD_MS;
                PadTrace.stockInput(now);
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
                /* A fresh physical press invalidates any stale consumed-press flag left behind
                 * if a prior release was lost across a focus/screen transition. */
                pad.knobPressConsumed = false;
                if (!pad.cursorUsable()) { pad.release(); return false; }
                Screen screen = pad.foreground();
                if (screen == null) {
                    pad.release();
                    return false;
                }
                /* Swallow accidental knob push during 2-finger swipe/pinch (and its matching release). */
                if (pad.gestures.isTwoFingers()) {
                    pad.knobPressConsumed = true;
                    return true;
                }
                long now = pad.fw.getMonotonicTime();
                if (!CarPlaySettingsUi.isCursorPhysicalClickEnabled()) {
                    /* Physical Click disabled in settings: let DDS_SELECT act as stock CarPlay
                     * rotary select, drop any visible cursor/tap state, and guard against lift rebound. */
                    pad.captured = false;
                    pad.stockInputGuardUntil = now + STOCK_INPUT_WAKE_GUARD_MS;
                    pad.release();
                    PadTrace.knob(now, true, false, pad.gestures.x(), pad.gestures.y(), 0, 0);
                    return false;
                }
                if (!pad.visible) {
                    /* Pressing the knob while cursor is hidden must stay on stock focus and
                     * cancel any pre-wake touch so finger squish/lift cannot pop up the cursor. */
                    pad.wakePending = false;
                    pad.captured = false;
                    pad.stockInputGuardUntil = now + STOCK_INPUT_WAKE_GUARD_MS;
                    pad.gestures.cancel();
                    return false;
                }
                if (pad.wakeTime > 0L && now >= pad.wakeTime && (now - pad.wakeTime) < WAKE_CLICK_GUARD_MS) {
                    /* Cursor only just woke from a finger brush while reaching to press the knob:
                     * drop the accidental wake and let stock CarPlay focus handle the click. */
                    pad.captured = false;
                    pad.stockInputGuardUntil = now + STOCK_INPUT_WAKE_GUARD_MS;
                    pad.release();
                    PadTrace.knob(now, true, false, pad.gestures.x(), pad.gestures.y(), 0, 0);
                    return false;
                }
                if (!pad.gestures.knobDown(now)) {
                    PadTrace.knob(now, true, false, pad.gestures.x(), pad.gestures.y(), 0, 0);
                    return false;
                }
                pad.knobPressConsumed = true;
                pad.lastInput = now;
                if (pad.draw(1.0F, now)) {
                    pad.visible = true;
                    PadTrace.knob(now, true, true, pad.gestures.x(), pad.gestures.y(), 0, 0);
                    pad.schedule();
                } else {
                    /* Overlay vanished right as knob was pressed: release the touch just sent
                     * while keeping knobPressConsumed=true so the matching release stays swallowed. */
                    pad.release();
                    PadTrace.knob(now, true, true, pad.gestures.x(), pad.gestures.y(), 0, 0);
                }
                return true;
            } else {
                if (pad.gestures.knobHeld()) {
                    pad.knobPressConsumed = false;
                    long now = pad.fw.getMonotonicTime();
                    pad.gestures.knobUp(now);
                    pad.lastInput = now;
                    Screen screen = pad.foreground();
                    if (screen != null && pad.visible) {
                        if (!pad.draw(1.0F, now)) pad.release();
                    } else {
                        pad.release();
                    }
                    PadTrace.knob(now, false, true, pad.gestures.x(), pad.gestures.y(), 0, 0);
                    if (pad.visible || pad.gestures.touching() || pad.gestures.knobHeld()) pad.schedule();
                    return true;
                }
                if (pad.knobPressConsumed) {
                    pad.knobPressConsumed = false;
                    return true;
                }
                /* Stock knob click released: keep a brief guard against finger-lift rebound waking cursor. */
                if (!pad.visible) {
                    pad.wakePending = false;
                    pad.captured = false;
                    pad.stockInputGuardUntil = pad.fw.getMonotonicTime() + STOCK_INPUT_WAKE_GUARD_MS;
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

    /**
     * Non-interactive partial popups verified across US MU1316 / EU MU1329 / CN MU1003:
     *  - SLOT_DEFAULT_POPUPS (0): 52 (VolumePopup), 61 (TrafficAnnouncement), 64 (Diagnosis)
     *    have greyOutBackground=false and never consume touchpad or DDS_SELECT.
     *  - SLOT_USER_HINTS (10): 75/76/78/80/81/98 (HINT_IA_* toasts) propagate input,
     *    whereas 96/97/103/105/400118 consume DDS_SELECT and TouchPad so they must block.
     * Always guard getCurrentVisiblePopup(slot) with hasVisiblePopupInSlot(slot) because stock
     * AbstractPartialPopupManager.getCurrentVisiblePopup does not null-check its slot array.
     * Fail-closed: any unknown or null popup controller blocks the cursor.
     */
    private static boolean isNonInteractiveDefaultPopup(int id) {
        return id == 52 || id == 61 || id == 64;
    }

    private static boolean isNonInteractiveUserHint(int id) {
        return id == 75 || id == 76 || id == 78 || id == 80 || id == 81 || id == 98;
    }

    static boolean hasBlockingPartialPopup(IPartialPopupManager popups) {
        if (popups == null) return false;
        if (popups.hasVisiblePopupInSlot(IPartialPopupManager.SLOT_DEFAULT_POPUPS)) {
            IPartialPopupController p = popups.getCurrentVisiblePopup(IPartialPopupManager.SLOT_DEFAULT_POPUPS);
            if (p == null || !isNonInteractiveDefaultPopup(p.getID())) return true;
        }
        if (popups.hasVisiblePopupInSlot(IPartialPopupManager.SLOT_USER_HINTS)) {
            IPartialPopupController p = popups.getCurrentVisiblePopup(IPartialPopupManager.SLOT_USER_HINTS);
            if (p == null || !isNonInteractiveUserHint(p.getID())) return true;
        }
        return popups.hasVisiblePopupInSlot(IPartialPopupManager.SLOT_POPINS_LEFT)
            || popups.hasVisiblePopupInSlot(IPartialPopupManager.SLOT_POPINS_RIGHT)
            || popups.hasVisiblePopupInSlot(IPartialPopupManager.SLOT_PARKING_POPUPS)
            || popups.hasVisiblePopupInSlot(IPartialPopupManager.SLOT_PARKING_POPUPS_2)
            || popups.hasVisiblePopupInSlot(IPartialPopupManager.SLOT_PARKING_POPUPS_3)
            || popups.hasVisiblePopupInSlot(IPartialPopupManager.SLOT_GREY_OUT_DUMMY_SLOT_G24)
            || popups.hasVisiblePopupInSlot(IPartialPopupManager.SLOT_CONVERSION_MATRIX);
    }

    private Screen foreground() {
        if (!CarPlayApp.isActive()) return null;
        Screen screen = hmi.getRootWindow(0).getCurrentScreen();
        if (screen == null || screen.getID() != 3200000
                || hmi.getDisplayManager().getCurrentContextID(0) != 78)
            return null;
        IScreenManager screens = hmi.getScreenManager(0);
        if (screens.getCurrentConnectedScreen() != screen || screens.isScreenChangePending()
                || hmi.getPopupManager(0).isPopupVisible()) return null;
        IPartialPopupManager popups = hmi.getHMITerminal(0).getPartialPopupManager();
        if (hasBlockingPartialPopup(popups)) return null;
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
                        try {
                            finishClick();
                            if (current == CursorPad.this && visible && !failed && foreground() != null) {
                                if (!draw(1.0F, fw.getMonotonicTime())) release();
                            }
                        } catch (RuntimeException e) { fail(e); }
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

    private void hideVisual() {
        nativeCursor.hide();
    }

    /** Shows the native cursor.  False = it is not on screen, so the caller must not steer it. */
    private boolean draw(float opacity, long now) {
        if (!cursorUsable()) return false;
        moving = CarPlayApp.cursorVehicleMoving();
        boolean pressed = gestures.knobHeld() || gestures.isTwoFingers() || pendingClickUp != null;
        return nativeCursor.show(ox + gestures.x(), oy + gestures.y(), moving, pressed,
            opacity, now);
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
                long idle = (gestures.touching() || gestures.knobHeld() || gestures.isCoasting()) ? 0L : elapsed;
                if (screen == null || idle >= IDLE_HIDE_MS || !cursorUsable()) {
                    release();
                } else {
                    pinch.renew();
                    boolean ok = true;
                    if (visible) {
                        if (moved || idle > IDLE_FADE_START_MS || moving != CarPlayApp.cursorVehicleMoving()) {
                            float alpha = idle > IDLE_FADE_START_MS
                                ? Math.min(1.0F, (IDLE_HIDE_MS - idle) / (float)(IDLE_HIDE_MS - IDLE_FADE_START_MS))
                                : 1.0F;
                            ok = draw(alpha, now);
                        } else {
                            ok = nativeCursor.renew(now);
                        }
                    }
                    if (!ok) {
                        release();
                    } else if (visible || gestures.touching() || gestures.knobHeld() || gestures.isCoasting()) {
                        schedule();
                    }
                }
            } catch (RuntimeException e) { fail(e); }
            catch (LinkageError e) { fail(e); }
        }
    }

    private void fail(Throwable e) {
        failed = true; visible = false; wakePending = false; wakeTime = 0L;
        try { finishClick(); } catch (RuntimeException ignored) { }
        try { gestures.cancel(); } catch (RuntimeException ignored) { }
        try { hideVisual(); } catch (RuntimeException ignored) { } catch (LinkageError ignored) { }
        Log.w("CursorPad", "Cursor session failed (DPAD stays off while Cursor mode is selected): " + e);
    }

    private static synchronized boolean handle(VirtualButtonModelGUI m, int terminal, TouchEvent event, int phase) {
        CursorPad pad = current;
        if (pad == null || terminal != 0
                || (m.getID() != ICoreTerminalModeModelBank.TERMINAL_MODE_TOUCH_MEDIA_HANDLER_VIRTUAL_BUTTON
                    && m.getID() != ICoreTerminalModeModelBank.TERMINAL_MODE_VIRTUAL_BUTTON)) return false;
        if (event == null) return false;
        boolean cursorMode = CarPlaySettingsUi.isTouchpadCursorMode();
        int id = event.getID();
        boolean hardwareTap = phase == 0 &&
            (id == TouchEvent.TOUCH_PAD_TAPPED || id == TouchEvent.TOUCH_PAD_DOUBLETAPPED);
        boolean owned = pad.captured;
        if (phase == 1 && (id == TouchEvent.TOUCH_PAD_MOVED_REL || id == TouchEvent.TOUCH_PAD_SCROLL)) {
            if (owned) return true;
            if (!cursorMode || !CarPlayApp.isActive()) return false;
            try { return pad.foreground() != null; }
            catch (RuntimeException e) { pad.fail(e); return false; }
            catch (LinkageError e) { pad.fail(e); return false; }
        }
        if (!hardwareTap && id != (phase == 0 ? TouchEvent.TOUCH_PAD_PRESSED
                : phase == 2 ? TouchEvent.TOUCH_PAD_RELEASED : TouchEvent.TOUCH_PAD_MOVED_ABS)) return false;
        boolean released = false;
        try {
            if (!cursorMode) {
                /* D-pad mode selected in settings: hand touchpad events to stock TouchpadController.
                 * Only the remainder of a gesture already captured before a live mode switch is swallowed. */
                pad.cursorUsable();
                if (owned || pad.visible) pad.release();
                return owned;
            }
            /* Check foreground CarPlay screen + popup state BEFORE swallowing for failed/unready
             * cursor, so Android Auto / MirrorLink / blocking popups always receive touchpad input. */
            Screen screen = pad.foreground();
            if (screen == null || event.isConsumed()) {
                PadTrace.pad(pad.fw.getMonotonicTime(), phase, id, event.getFingerCount(),
                    event.getX(), event.getY(), event.getDistance(), event.getAngle(),
                    event.isPalm(), event.isConsumed(), screen != null,
                    pad.gestures.x(), pad.gestures.y(), 0, 0, false);
                pad.release();
                return owned;
            }
            /* Cursor mode selected on foreground CarPlay screen: DPAD is strictly OFF. */
            if (pad.failed || !pad.cursorUsable()) {
                if (owned || pad.visible) pad.release();
                return true;
            }
            if (hardwareTap) {
                /* Capacitive tap never wakes a hidden cursor (physical knob clicks emit
                 * TOUCH_PAD_TAPPED on release, which would otherwise pop up a ghost cursor).
                 * When Double-Tap to Click is enabled and cursor is already visible past guards,
                 * TOUCH_PAD_DOUBLETAPPED triggers a click (deduplicated against software double-tap). */
                long now = pad.fw.getMonotonicTime();
                boolean allowDoubleTap = (id == TouchEvent.TOUCH_PAD_DOUBLETAPPED)
                    && pad.visible
                    && !event.isPalm()
                    && event.getFingerCount() <= 1
                    && now >= pad.stockInputGuardUntil
                    && (pad.wakeTime == 0L || now < pad.wakeTime || (now - pad.wakeTime) >= WAKE_CLICK_GUARD_MS);
                boolean woke = pad.visible && !event.isPalm() && pad.gestures.hardwareTap(now, allowDoubleTap);
                if (woke) {
                    pad.lastInput = now;
                    if (pad.draw(1.0F, now)) {
                        pad.visible = true;
                        pad.schedule();
                    } else {
                        pad.release();
                    }
                }
                PadTrace.hardwareTap(now, id, event.getX(), event.getY(), event.isPalm(), woke,
                    pad.gestures.x(), pad.gestures.y());
                return true;
            }
            if (phase == 0) {
                if (event.isPalm()) {
                    long palmNow = pad.fw.getMonotonicTime();
                    PadTrace.pad(palmNow, phase, id, event.getFingerCount(),
                        event.getX(), event.getY(), event.getDistance(), event.getAngle(),
                        true, false, true, pad.gestures.x(), pad.gestures.y(), 0, 0, pad.visible);
                    pad.wakePending = false;
                    pad.gestures.cancel(palmNow); return true;
                }
                if (!owned) {
                    pad.gestures.clearStaleBlock();
                }
                if (!pad.visible && event.getFingerCount() == 1) {
                    /* Defer waking the hidden cursor until deliberate finger travel (>= WAKE_MOVE_PAD),
                     * so touching the top of the knob to press DDS_SELECT never hijacks the knob click. */
                    pad.captured = true;
                    pad.wakePending = true;
                    pad.wakeDownX = event.getX();
                    pad.wakeDownY = event.getY();
                    PadTrace.pad(pad.fw.getMonotonicTime(), phase, id, event.getFingerCount(),
                        event.getX(), event.getY(), event.getDistance(), event.getAngle(),
                        false, false, true, pad.gestures.x(), pad.gestures.y(), 0, 0, false);
                    return true;
                }
                if (!owned && event.getFingerCount() == 1 && !pad.draw(1.0F, pad.fw.getMonotonicTime())) {
                    pad.release();
                    return true;
                }
                pad.wakePending = false;
                pad.captured = true;
            } else if (!pad.captured) return true;
            long now = pad.fw.getMonotonicTime();
            if (pad.wakePending) {
                if (phase == 2) {
                    pad.wakePending = false;
                    released = true;
                    PadTrace.pad(now, phase, id, event.getFingerCount(),
                        event.getX(), event.getY(), event.getDistance(), event.getAngle(),
                        event.isPalm(), false, true, pad.gestures.x(), pad.gestures.y(), 0, 0, false);
                    return true;
                }
                if (event.isPalm()) {
                    pad.wakePending = false;
                    pad.gestures.cancel(now);
                    return true;
                }
                if (event.getFingerCount() == 1) {
                    if (now < pad.stockInputGuardUntil) {
                        /* Re-anchor while the post-knob-turn/click guard is active so brushing
                         * from the knurled rim onto the knob top cannot accumulate wake travel. */
                        pad.wakeDownX = event.getX();
                        pad.wakeDownY = event.getY();
                        return true;
                    }
                    double wdx = (double)(event.getX() - pad.wakeDownX);
                    double wdy = (double)(event.getY() - pad.wakeDownY);
                    if (wdx * wdx + wdy * wdy < WAKE_MOVE_PAD * WAKE_MOVE_PAD) {
                        return true;
                    }
                }
                /* Deliberate 1-finger slide (>= WAKE_MOVE_PAD) or 2-finger gesture: wake cursor now. */
                pad.wakePending = false;
                pad.wakeTime = now;
            }
            boolean wasVisible = pad.visible;
            if (phase != 2) pad.maybeRecenterOnWake(now);
            pad.lastInput = now;
            if (!wasVisible || now < pad.stockInputGuardUntil
                    || (pad.wakeTime > 0L && now >= pad.wakeTime && (now - pad.wakeTime) < WAKE_CLICK_GUARD_MS)) {
                pad.gestures.clearTapCandidate(now);
            }
            pad.gestures.sample(phase == 2 ? 0 : event.getFingerCount(), event.getX(), event.getY(),
                event.getDistance(), event.getAngle(), event.isPalm(), pad.lastInput);
            if (!wasVisible || now < pad.stockInputGuardUntil
                    || (pad.wakeTime > 0L && now >= pad.wakeTime && (now - pad.wakeTime) < WAKE_CLICK_GUARD_MS)) {
                pad.gestures.clearTapCandidate(now);
            }
            if (phase == 2) released = true;
            if (phase == 2) {
                if (pad.visible && !pad.draw(1.0F, now)) pad.release();
            } else if (pad.gestures.touching()) {
                pad.visible = true;
                if (!wasVisible && pad.wakeTime == 0L) pad.wakeTime = now;
                if (!pad.draw(1.0F, now)) {
                    /* The overlay went away mid-gesture: never steer an invisible cursor. */
                    pad.release();
                }
            } else if (pad.visible) {
                /* e.g. trailing finger after 2F cancel: release pressed visual immediately. */
                if (!pad.draw(1.0F, now)) pad.release();
            }
            PadTrace.pad(pad.lastInput, phase, id, event.getFingerCount(),
                event.getX(), event.getY(), event.getDistance(), event.getAngle(),
                event.isPalm(), false, true, pad.gestures.x(), pad.gestures.y(), 0, 0, pad.visible);
            if (pad.visible || pad.gestures.touching() || pad.gestures.knobHeld()) pad.schedule();
            return true;
        } catch (RuntimeException e) {
            pad.fail(e);
            return cursorMode || owned;
        } catch (LinkageError e) {
            pad.fail(e);
            return cursorMode || owned;
        } finally {
            if (phase == 2) {
                pad.captured = false;
                pad.wakePending = false;
                /* Also clear a suppressed contact whose release arrived under a popup
                 * (skip for discrete hardwareTap notifications so tap-1 state is preserved). */
                if (!released && !hardwareTap) {
                    try { pad.gestures.sample(0,0,0,0,0,true,pad.fw.getMonotonicTime()); }
                    catch (RuntimeException ignored) { }
                }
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
