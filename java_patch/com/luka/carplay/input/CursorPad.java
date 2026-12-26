package com.luka.carplay.input;

import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.framework.Log;
import de.audi.app.terminalmode.ITerminalModeConfiguration;
import de.audi.app.terminalmode.dsi.carplay.DSICarplaySafe;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.HMIService;
import de.audi.atip.hmi.HMITerminal;
import de.audi.atip.hmi.KbdService;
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
 *  - Deliberate 1-finger slide (>= ~2.25 mm) or 2-finger gesture wakes the hidden cursor;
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
    /** Minimum 1-finger slide (pad units, ~2.25 mm on 48 mm B9 touchwheel) required to wake a hidden cursor. */
    private static final double WAKE_MOVE_PAD = 42.0;
    /** Ignore rim-to-top brush right after rotating/clicking the physical knob. */
    private static final long STOCK_INPUT_WAKE_GUARD_MS = 250L;
    /** A knob press arriving immediately after cursor wake was an accidental brush during knob click. */
    private static final long WAKE_CLICK_GUARD_MS = 200L;

    private static final int KBDTYPE_MISSING = -1;

    private static CursorPad current;
    /** Survives stop()/restart if a DDS_SELECT press was consumed before teardown so the
     *  matching release is still swallowed instead of leaking an orphan release to stock. */
    private static boolean pendingKnobReleaseAfterStop;
    /** True from the moment CursorPad withholds a physical TOUCH_PAD_PRESSED (phase 0)
     *  from stock until TOUCH_PAD_RELEASED (phase 2) arrives or a fresh TOUCH_PAD_PRESSED
     *  is handed to stock. Independent of cursor visibility, wake, knob takeover, or idle. */
    private static boolean withheldPressActive;
    /** Dual of withheldPressActive: true when the current physical TOUCH_PAD_PRESSED was
     *  forwarded to stock (e.g. under a popup, off-foreground, or in D-pad mode) until lift
     *  or a new press. Allows a provisional (KBDTYPE_UNKONWN) session to keep silent stock
     *  tracking intact across foreground return without dropping mid-stroke samples. */
    private static boolean forwardedStockPressActive;
    /** Survives stop()/teardown while withheldPressActive is true, swallowing unmatched
     *  MOVE/RELEASE tail until lift or a genuine fresh touch-down. */
    private static boolean pendingTouchTailAfterStop;
    private final IFrameworkAccess fw;
    private final DSICarplaySafe destination;
    private final PadGestures gestures;
    private final HMIService hmi;
    private final PinchTransport pinch = PinchTransport.get();
    private final NativeCursorTransport nativeCursor = NativeCursorTransport.get();
    private final int ox, oy;
    private boolean captured, visible, wakePending, scheduled, failed, moving, knobPressConsumed;
    private int wakeDownX, wakeDownY;
    private double wakeScaleX = 1.0, wakeScaleY = 1.0;
    private long lastInput, wakeTime, stockInputGuardUntil;
    private Runnable pendingClickUp;
    private int clickX, clickY;
    private final boolean resolvedAtStart;
    private int detectedKbdType = KbdService.KBDTYPE_UNKONWN;
    /** Last logged input owner: 0 = not logged yet, 1 = cursor, 2 = cursor unavailable (DPAD off), 3 = DPAD. */
    private int loggedOwner;

    private CursorPad(IFrameworkAccess f, ITerminalModeConfiguration c, DSICarplaySafe d) {
        this(f, c, d, c.getTouchPadResolutionX(),
            isSupported1024KeyboardType(snapshotKeyboardType(f)), snapshotKeyboardType(f));
    }

    private CursorPad(IFrameworkAccess f, ITerminalModeConfiguration c, DSICarplaySafe d,
                      int padResolution, boolean resolved, int kbdTypeSnapshot) {
        fw = f; hmi = f.getHMIService(); destination = d;
        resolvedAtStart = resolved;
        ox = c.getScreenOffsetX(); oy = c.getScreenOffsetY();
        boolean rhd = c.isRightHandDrive();
        gestures = new PadGestures(c.getWindowResolutionX(), c.getWindowResolutionY(),
            padResolution, rhd, this);
        detectedKbdType = (kbdTypeSnapshot == KBDTYPE_MISSING)
            ? KbdService.KBDTYPE_UNKONWN : kbdTypeSnapshot;
        gestures.setRectangularPad(resolveRectangularPad());
        gestures.setGain(CarPlaySettingsUi.cursorGain());
        gestures.setDoubleTapEnabled(CarPlaySettingsUi.isCursorDoubleTapEnabled());
        PadTrace.init(f.getMonotonicTime(), c.getWindowResolutionX(), c.getWindowResolutionY(),
            padResolution, rhd, false, pinch.available());
    }

    /** Single-read snapshot of terminal 0 KbdService keyboard type, or KBDTYPE_MISSING (-1)
     *  if HMI/terminal/KbdService is absent or throws. Used so service configuration and
     *  CursorPad admission share one consistent value without multi-read races or NPEs. */
    public static int snapshotKeyboardType(IFrameworkAccess fw) {
        return (fw != null) ? detectKeyboardType(fw.getHMIService()) : KBDTYPE_MISSING;
    }

    /** Exact stock AbstractTerminalModeConfiguration.getSquareTouchPadResolution() mapping
     *  for a single KbdService keyboard type snapshot (5/6 -> 1024, everything else -> 256). */
    public static int touchpadResolutionForType(int kbdType) {
        return isSupported1024KeyboardType(kbdType) ? 1024 : 256;
    }

    private static int detectKeyboardType(HMIService hmi) {
        if (hmi == null) return KBDTYPE_MISSING;
        try {
            HMITerminal term = hmi.getHMITerminal(0);
            KbdService kbd = (term != null) ? term.getKbdService() : null;
            return (kbd != null) ? kbd.getCurrentKeyboardType() : KBDTYPE_MISSING;
        } catch (Throwable t) {
            return KBDTYPE_MISSING;
        }
    }

    private static boolean isSupported1024KeyboardType(int kbdType) {
        return kbdType == KbdService.KBDTYPE_AU_TOUCHWHEEL
            || kbdType == KbdService.KBDTYPE_AU_ALLINTOUCH;
    }

    /** Re-queries KbdService when startup saw KBDTYPE_UNKONWN (0). Returns false and
     *  cleanly tears down (releasing any held DSI contact and preserving orphan
     *  DDS_SELECT release suppression across teardown/restart) if late initialization
     *  reveals unsupported hardware (e.g. 256x256 AB3 keypanel). */
    private boolean refreshKeyboardTypeIfUnknown() {
        if (detectedKbdType != KbdService.KBDTYPE_UNKONWN) return true;
        int kbdType = detectKeyboardType(hmi);
        if (kbdType == KBDTYPE_MISSING || kbdType == KbdService.KBDTYPE_UNKONWN) return true;
        detectedKbdType = kbdType;
        if (!resolvedAtStart && !isSupported1024KeyboardType(kbdType)) {
            Log.i("CursorPad", "Late KbdService resolved unsupported keypanel type "
                + kbdType + "; disabling touch cursor");
            disableUnsupported();
            return false;
        }
        if (!resolvedAtStart && CarPlaySettingsUi.isTouchpadCursorMode()) {
            TouchpadController.getInstance().onTouchEnd();
        }
        gestures.setRectangularPad(resolveRectangularPad());
        return true;
    }

    /** Unwind all active touch contacts/visuals and stop immediately when late KbdService
     *  resolves unsupported hardware. Any consumed DDS_SELECT press or active touchpad
     *  contact tail is handed off inside stop() so stock never sees an orphan release or
     *  unmatched mid-stroke movement. */
    private void disableUnsupported() {
        stop(destination);
    }

    private boolean resolveRectangularPad() {
        int pref = CarPlaySettingsUi.getTouchpadType();
        if (pref == CarPlaySettingsUi.TOUCHPAD_TYPE_RECTANGULAR) return true;
        if (pref == CarPlaySettingsUi.TOUCHPAD_TYPE_ROUND) return false;
        return detectedKbdType == KbdService.KBDTYPE_AU_ALLINTOUCH;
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

    /** Live update from MMI CarPlay Settings ("Touchpad Type": Auto / Round / Rectangular). */
    public static synchronized void padTypeChanged() {
        CursorPad pad = current;
        if (pad == null || pad.failed) return;
        if (!pad.refreshKeyboardTypeIfUnknown()) return;
        pad.gestures.setRectangularPad(pad.resolveRectangularPad());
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
        return start(fw, c, d, snapshotKeyboardType(fw));
    }

    public static synchronized boolean start(IFrameworkAccess fw, ITerminalModeConfiguration c, DSICarplaySafe d,
                                             int kbdTypeSnapshot) {
        if (current != null) stop(current.destination);
        try {
            if (!c.hasTouchpad() || c.hasTouchscreen() || fw.getKombiType() == 4
                    || c.getWindowResolutionX() != 1024 || c.getWindowResolutionY() != 480) return false;
            int padX;
            int padY;
            if (c instanceof de.audi.app.terminalmode.AbstractTerminalModeConfiguration) {
                /* Derive stock touchpad resolution from the single KbdService snapshot so
                 * startup never re-reads volatile KbdListener state or NPEs on null KbdService. */
                padX = touchpadResolutionForType(kbdTypeSnapshot);
                padY = padX;
            } else {
                padX = c.getTouchPadResolutionX();
                padY = c.getTouchPadResolutionY();
            }
            boolean resolved = isSupported1024KeyboardType(kbdTypeSnapshot);
            if (padX == 1024 && padY == 1024) {
                /* Reject known unsupported keyboard type even if a non-stock config claims 1024. */
                if (kbdTypeSnapshot != KBDTYPE_MISSING
                        && kbdTypeSnapshot != KbdService.KBDTYPE_UNKONWN
                        && !resolved) {
                    return false;
                }
            } else if (padX == 256 && padY == 256 && kbdTypeSnapshot == KbdService.KBDTYPE_UNKONWN) {
                /* Stock AbstractTerminalModeConfiguration maps KBDTYPE_UNKONWN (0) to 256
                 * before DSIKeyPanel delivers the real keypanel type (5 or 6). Start with
                 * 1024 logical scaling and validate once KbdService resolves. */
                padX = 1024;
                padY = 1024;
                resolved = false;
            } else {
                return false;
            }
            current = new CursorPad(fw, c, d, padX, resolved, kbdTypeSnapshot);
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

    /** True while CursorPad is active provisionally before KBDTYPE_UNKONWN resolves. */
    public static synchronized boolean isProvisional() {
        return current != null && current.isProvisionalInstance();
    }

    private boolean isProvisionalInstance() {
        return !failed && !resolvedAtStart && detectedKbdType == KbdService.KBDTYPE_UNKONWN;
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
        stop(d);
    }

    public static synchronized void stop(DSICarplaySafe d) {
        if (current != null && current.destination == d) {
            CursorPad old = current;
            if (old.knobPressConsumed) {
                pendingKnobReleaseAfterStop = true;
            }
            if (withheldPressActive) {
                pendingTouchTailAfterStop = true;
            }
            try { old.finishClick(); }
            catch (RuntimeException e) { Log.w("CursorPad", "Tap release during teardown: " + e); }
            try { old.gestures.cancel(); }
            catch (RuntimeException e) { Log.w("CursorPad", "Touch release during teardown: " + e); }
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
     * Physical BACK hard key: keeps an already-visible touch cursor awake across
     * CarPlay back navigation instead of hiding it via stockInput().
     *  - While hidden: no-op (never wakes cursor or resets idle recenter timer).
     *  - While visible: unwinds any held knob drag, pending click, or 2-finger contact
     *    cleanly (keeping knobPressConsumed armed so a subsequent DDS_SELECT release stays
     *    swallowed), cancels any armed single-tap pair, refreshes idle fade timer, and
     *    redraws full opacity if still foreground.
     */
    public static synchronized void backKey(DSICarplaySafe d, boolean pressed) {
        CursorPad pad = current;
        if (pad == null || pad.destination != d || pad.failed) return;
        try {
            if (!pad.refreshKeyboardTypeIfUnknown()) return;
            if (!pad.visible) return;
            if (!pad.cursorUsable() || pad.foreground() == null) {
                pad.captured = false;
                pad.release();
                return;
            }
            long now = pad.fw.getMonotonicTime();
            if (pressed) {
                pad.finishClick();
                if (pad.gestures.knobHeld()) {
                    pad.gestures.knobUp(now);
                }
                if (pad.gestures.isTwoFingers()) {
                    pad.gestures.cancel(now);
                    /* Drop capture so trailing motion stays swallowed while a lost lift
                     * followed by a fresh touch-down still triggers clearStaleBlock(). */
                    pad.captured = false;
                } else {
                    pad.gestures.clearTapCandidate(now);
                }
            }
            pad.lastInput = now;
            if (pad.draw(1.0F, now)) {
                pad.schedule();
            } else {
                pad.captured = false;
                pad.release();
            }
        } catch (RuntimeException e) {
            pad.fail(e);
        } catch (LinkageError e) {
            pad.fail(e);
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
        if (pressed) {
            pendingKnobReleaseAfterStop = false;
        } else if (pendingKnobReleaseAfterStop
                && (pad == null || pad.destination != d || pad.failed
                    || (!pad.gestures.knobHeld() && !pad.knobPressConsumed))) {
            pendingKnobReleaseAfterStop = false;
            if (pad != null && pad.destination == d && !pad.failed) {
                try { pad.refreshKeyboardTypeIfUnknown(); }
                catch (RuntimeException e) { pad.fail(e); }
                catch (LinkageError e) { pad.fail(e); }
            }
            return true;
        }
        if (pad == null || pad.destination != d || pad.failed) return false;
        try {
            if (pressed) {
                /* A fresh physical press invalidates any stale held contact or consumed-press flag
                 * left behind if a prior release was lost across a focus/screen transition. */
                if (pad.gestures.knobHeld()) {
                    pad.gestures.knobUp(pad.fw.getMonotonicTime());
                }
                pad.knobPressConsumed = false;
                if (!pad.refreshKeyboardTypeIfUnknown()) {
                    return false;
                }
                if (!pad.cursorUsable()) { pad.release(); return false; }
                Screen screen = pad.foreground();
                if (screen == null) {
                    pad.release();
                    return false;
                }
                /* Swallow accidental knob push during an active or BACK-cancelled 2-finger
                 * gesture while the cursor is visible (and its matching release) until lift. */
                if (pad.visible && (pad.gestures.isTwoFingers() || pad.gestures.isBlockedMultiFinger())) {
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
                    if (!pad.refreshKeyboardTypeIfUnknown()) {
                        PadTrace.knob(now, false, true, pad.gestures.x(), pad.gestures.y(), 0, 0);
                        return true;
                    }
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
                    pad.refreshKeyboardTypeIfUnknown();
                    return true;
                }
                if (!pad.refreshKeyboardTypeIfUnknown()) {
                    return false;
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
                if (!refreshKeyboardTypeIfUnknown()) return;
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
        if (knobPressConsumed) {
            pendingKnobReleaseAfterStop = true;
            knobPressConsumed = false;
        }
        failed = true; visible = false; wakePending = false; wakeTime = 0L;
        try { finishClick(); } catch (RuntimeException ignored) { }
        try { gestures.cancel(); } catch (RuntimeException ignored) { }
        try { hideVisual(); } catch (RuntimeException ignored) { } catch (LinkageError ignored) { }
        Log.w("CursorPad", "Cursor session failed (DPAD stays off while Cursor mode is selected): " + e);
    }

    private static synchronized boolean handle(VirtualButtonModelGUI m, int terminal, TouchEvent event, int phase) {
        if (terminal != 0
                || (m.getID() != ICoreTerminalModeModelBank.TERMINAL_MODE_TOUCH_MEDIA_HANDLER_VIRTUAL_BUTTON
                    && m.getID() != ICoreTerminalModeModelBank.TERMINAL_MODE_VIRTUAL_BUTTON)) return false;
        if (event == null) return false;
        int id = event.getID();
        boolean hardwareTap = phase == 0 &&
            (id == TouchEvent.TOUCH_PAD_TAPPED || id == TouchEvent.TOUCH_PAD_DOUBLETAPPED);
        boolean isPress = phase == 0 && !hardwareTap && id == TouchEvent.TOUCH_PAD_PRESSED;
        boolean isRelease = phase == 2 && id == TouchEvent.TOUCH_PAD_RELEASED;
        boolean isPadMotionOrRelease =
            (phase == 1 && (id == TouchEvent.TOUCH_PAD_MOVED_ABS
                || id == TouchEvent.TOUCH_PAD_MOVED_REL || id == TouchEvent.TOUCH_PAD_SCROLL))
            || isRelease
            || hardwareTap;
        boolean consumed = handleBody(m, event, phase, id, hardwareTap, isPress, isRelease, isPadMotionOrRelease);
        if (isPress) {
            withheldPressActive = consumed;
            forwardedStockPressActive = !consumed;
            if (!consumed) {
                CursorPad active = current;
                if (active != null) {
                    active.captured = false;
                    active.gestures.clearStaleBlock();
                }
            }
        } else if (isRelease) {
            withheldPressActive = false;
            forwardedStockPressActive = false;
            pendingTouchTailAfterStop = false;
        }
        return consumed;
    }

    private static boolean handleBody(VirtualButtonModelGUI m, TouchEvent event, int phase, int id,
                                      boolean hardwareTap, boolean isPress, boolean isRelease,
                                      boolean isPadMotionOrRelease) {
        if (pendingTouchTailAfterStop) {
            if (isPress) {
                /* Genuine new touch-down (prior lift was lost): clear tail suppression. */
                pendingTouchTailAfterStop = false;
                withheldPressActive = false;
                forwardedStockPressActive = false;
            } else if (isPadMotionOrRelease) {
                CursorPad active = current;
                if (active != null && !active.failed) {
                    try { active.refreshKeyboardTypeIfUnknown(); }
                    catch (RuntimeException e) { active.fail(e); }
                    catch (LinkageError e) { active.fail(e); }
                }
                return true;
            }
        }
        CursorPad pad = current;
        if (pad == null) return false;
        boolean cursorMode = CarPlaySettingsUi.isTouchpadCursorMode();
        boolean owned = pad.captured;
        boolean hadTail = withheldPressActive;
        if (!pad.refreshKeyboardTypeIfUnknown()) {
            /* Swallow the tail of any withheld gesture instead of handing unmatched
             * MOVE/RELEASE to stock; let fresh touch-downs go to stock. */
            if (isPress) {
                pendingTouchTailAfterStop = false;
                return false;
            }
            return hadTail && isPadMotionOrRelease;
        }
        if (forwardedStockPressActive && !owned && !isPress && pad.isProvisionalInstance()
                && isPadMotionOrRelease) {
            /* A genuine stock press (e.g. started under a popup or off-foreground) continues
             * through the provisional silent tracker even if foreground returns before lift,
             * so late AB3 handoff never drops move 1 or replays muted ticks. */
            return false;
        }
        if (phase == 1 && (id == TouchEvent.TOUCH_PAD_MOVED_REL || id == TouchEvent.TOUCH_PAD_SCROLL)) {
            if (owned || withheldPressActive) return true;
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
                 * A genuine fresh 1-finger down always goes to stock (retiring any stale capture
                 * from a lost lift); only the tail of an in-flight withheld stroke is swallowed. */
                pad.cursorUsable();
                if (owned || pad.visible) pad.release();
                if (isPress && event.getFingerCount() <= 1) {
                    pad.captured = false;
                    pad.gestures.clearStaleBlock();
                    return false;
                }
                return owned || (withheldPressActive && isPadMotionOrRelease);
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
                if (isPress && event.getFingerCount() <= 1) {
                    pad.captured = false;
                    pad.gestures.clearStaleBlock();
                    return false;
                }
                return owned || (withheldPressActive && isPadMotionOrRelease);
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
                    pad.wakeScaleX = pad.gestures.padScaleX();
                    pad.wakeScaleY = pad.gestures.padScaleY();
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
                    double wdx = (double)(event.getX() - pad.wakeDownX) * pad.wakeScaleX;
                    double wdy = (double)(event.getY() - pad.wakeDownY) * pad.wakeScaleY;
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
