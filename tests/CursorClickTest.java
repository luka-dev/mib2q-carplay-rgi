import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.input.CursorPad;
import de.audi.app.terminalmode.ITerminalModeConfiguration;
import de.audi.app.terminalmode.dsi.carplay.DSICarplaySafe;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.HMIService;
import de.audi.atip.hmi.HMITerminal;
import de.audi.atip.hmi.IRootWindow;
import de.audi.atip.hmi.KbdService;
import de.audi.atip.hmi.event.EventDispatcher;
import de.audi.atip.hmi.event.RunnableEvent;
import de.audi.atip.hmi.modelaccess.VirtualButtonModelGUI;
import de.audi.atip.hmi.view.IDisplayManager;
import de.audi.atip.hmi.view.IPartialPopupController;
import de.audi.atip.hmi.view.IPartialPopupManager;
import de.audi.atip.hmi.view.IPopupManager;
import de.audi.atip.hmi.view.IScreenManager;
import de.audi.atip.hmi.view.Screen;
import de.audi.atip.model.ICoreTerminalModeModelBank;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import org.dsi.ifc.carplay.TouchEvent;

/** Exercises CursorPad DSI output, delayed click release, knobKey press/release, and stockInput hide. */
public class CursorClickTest {
    static <T> T mock(Class<T> type, InvocationHandler handler) {
        return type.cast(Proxy.newProxyInstance(type.getClassLoader(), new Class[]{type}, handler));
    }

    static de.audi.atip.hmi.event.TouchEvent padEvent(int id) {
        return new de.audi.atip.hmi.event.TouchEvent(null, id, 500, 500, 0);
    }

    static de.audi.atip.hmi.event.TouchEvent padTouch(int id, long when, int x, int y, int fingers) {
        return new de.audi.atip.hmi.event.TouchEvent(null, id, when, 0, x, y, fingers);
    }

    public static void main(String[] args) throws Exception {

        List<RunnableEvent> timers = new ArrayList<RunnableEvent>();
        List<String> contacts = new ArrayList<String>();
        EventDispatcher dispatcher = mock(EventDispatcher.class, (p, m, a) -> {
            timers.add((RunnableEvent)a[0]);
            return null;
        });
        Screen carPlayScreen = mock(Screen.class, (p, m, a) -> {
            if (m.getName().equals("getID")) return Integer.valueOf(3200000);
            if (m.getReturnType() == boolean.class) return Boolean.FALSE;
            if (m.getReturnType() == int.class) return Integer.valueOf(0);
            return null;
        });
        IRootWindow rootWindow = mock(IRootWindow.class, (p, m, a) ->
            m.getName().equals("getCurrentScreen") ? carPlayScreen : null);
        IDisplayManager displayManager = mock(IDisplayManager.class, (p, m, a) ->
            m.getName().equals("getCurrentContextID") ? Integer.valueOf(78) : Integer.valueOf(0));
        IScreenManager screenManager = mock(IScreenManager.class, (p, m, a) -> {
            if (m.getName().equals("getCurrentConnectedScreen")) return carPlayScreen;
            if (m.getName().equals("isScreenChangePending")) return Boolean.FALSE;
            if (m.getReturnType() == boolean.class) return Boolean.FALSE;
            return null;
        });
        IPopupManager popupManager = mock(IPopupManager.class, (p, m, a) -> Boolean.FALSE);
        IPartialPopupManager emptyPartials = mock(IPartialPopupManager.class, (p, m, a) -> {
            if (m.getReturnType() == boolean.class) return Boolean.FALSE;
            return null;
        });
        final int[] kbdType = new int[]{ KbdService.KBDTYPE_AU_TOUCHWHEEL };
        KbdService kbdService = mock(KbdService.class, (p, m, a) -> {
            if (m.getName().equals("getCurrentKeyboardType")) return Integer.valueOf(kbdType[0]);
            if (m.getName().equals("getKbdService")) return p;
            return null;
        });
        HMITerminal terminal = mock(HMITerminal.class, (p, m, a) -> {
            if (m.getName().equals("getPartialPopupManager")) return emptyPartials;
            if (m.getName().equals("getKbdService")) return kbdService;
            return null;
        });
        HMIService hmi = mock(HMIService.class, (p, m, a) -> {
            String name = m.getName();
            if (name.equals("getEventDispatcher")) return dispatcher;
            if (name.equals("getRootWindow")) return rootWindow;
            if (name.equals("getDisplayManager")) return displayManager;
            if (name.equals("getScreenManager")) return screenManager;
            if (name.equals("getPopupManager")) return popupManager;
            if (name.equals("getHMITerminal")) return terminal;
            return dispatcher;
        });
        Field fAppActive = CarPlayApp.class.getDeclaredField("active");
        fAppActive.setAccessible(true);
        fAppActive.setBoolean(null, true);
        final long[] clock = new long[]{1000L};
        IFrameworkAccess fw = mock(IFrameworkAccess.class, (p, m, a) -> {
            if (m.getName().equals("getMonotonicTime")) return Long.valueOf(clock[0]);
            return hmi;
        });
        ITerminalModeConfiguration config = mock(ITerminalModeConfiguration.class, (p, m, a) -> {
            if (m.getReturnType() == boolean.class) return Boolean.FALSE;
            if (m.getName().startsWith("getScreenOffset")) return Integer.valueOf(0);
            return Integer.valueOf(m.getName().equals("getWindowResolutionY") ? 480 : 1024);
        });
        DSICarplaySafe dsi = mock(DSICarplaySafe.class, (p, m, a) -> {
            if (!m.getName().equals("postTouchEvent") || !a[0].equals(Integer.valueOf(1)))
                throw new AssertionError(m);
            TouchEvent t = ((TouchEvent[])a[2])[0];
            contacts.add(a[1] + "/" + t.getX() + "/" + t.getY());
            return null;
        });
        Constructor<CursorPad> ctor = CursorPad.class.getDeclaredConstructor(
            IFrameworkAccess.class, ITerminalModeConfiguration.class, DSICarplaySafe.class);
        ctor.setAccessible(true);
        CursorPad pad = ctor.newInstance(fw, config, dsi);

        /* Direct click + stale-timer protection. */
        pad.click(60, 80);
        if (!contacts.equals(Arrays.asList("1/60/80"))) throw new AssertionError(contacts);
        pad.click(90, 100);
        timers.get(0).dispatch();
        if (contacts.size() != 3) throw new AssertionError("stale timer released next click");
        timers.get(1).dispatch();
        if (!contacts.equals(Arrays.asList("1/60/80", "0/60/80", "1/90/100", "0/90/100")))
            throw new AssertionError(contacts);

        /* knobKey when hidden must NOT consume DDS_SELECT. */
        Field fCur = CursorPad.class.getDeclaredField("current");
        fCur.setAccessible(true);
        fCur.set(null, pad);
        if (CursorPad.knobKey(dsi, true)) throw new AssertionError("knobKey consumed press while hidden");

        /* stockInput immediately hides visible cursor and cancels active gesture. */
        Field fVis = CursorPad.class.getDeclaredField("visible");
        fVis.setAccessible(true);
        fVis.setBoolean(pad, true);
        CursorPad.stockInput(dsi);
        if (fVis.getBoolean(pad)) throw new AssertionError("stockInput did not immediately hide cursor");

        /* Touchpad Mode = Cursor: DPAD is strictly OFF with NO fallback even when the native
         * overlay is not ready (EVT_CURSOR_READY never arrived here) — pad events are swallowed,
         * no CarPlay touch is posted, and cursor is never claimed visible.
         * Touchpad Mode = D-pad: pad events reach the stock DPAD path normally. */
        final int[] stock = new int[3];
        VirtualButtonModelGUI model = mock(VirtualButtonModelGUI.class, (p, m, a) -> {
            if (m.getName().equals("getID"))
                return Integer.valueOf(ICoreTerminalModeModelBank.TERMINAL_MODE_VIRTUAL_BUTTON);
            if (m.getName().equals("touchPadPressed")) stock[0]++;
            else if (m.getName().equals("touchPadPositionMoved")) stock[1]++;
            else if (m.getName().equals("touchPadReleased")) stock[2]++;
            else if (m.getReturnType() == boolean.class) return Boolean.FALSE;
            else if (m.getReturnType() == int.class) return Integer.valueOf(0);
            return null;
        });
        Field fMode = CarPlaySettingsUi.class.getDeclaredField("currentTouchpadMode");
        fMode.setAccessible(true);
        int[] modes = { CarPlaySettingsUi.TOUCHPAD_MODE_CURSOR, CarPlaySettingsUi.TOUCHPAD_MODE_DPAD };
        for (int i = 0; i < modes.length; i++) {
            fMode.setInt(null, modes[i]);
            boolean isCursor = (i == 0);
            if (CarPlaySettingsUi.isTouchpadCursorMode() != isCursor) throw new AssertionError("mode getter");
            int before = contacts.size();
            stock[0] = stock[1] = stock[2] = 0;
            CursorPad.touchPadPressed(model, 500, 500, 0, padEvent(
                de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED));
            CursorPad.touchPadPositionMoved(model, 500, 500, 520, 510, 0, padEvent(
                de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS));
            CursorPad.touchPadPositionMoved(model, 500, 500, 525, 512, 0, padEvent(
                de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_REL));
            CursorPad.touchPadReleased(model, 520, 510, 0, padEvent(
                de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED));
            if (isCursor) {
                if (stock[0] != 0 || stock[1] != 0 || stock[2] != 0)
                    throw new AssertionError("Cursor mode fell back to stock DPAD path: "
                        + Arrays.toString(stock));
            } else {
                if (stock[0] != 1 || stock[1] != 2 || stock[2] != 1)
                    throw new AssertionError("D-pad mode did not reach the stock DPAD path: "
                        + Arrays.toString(stock));
            }
            if (contacts.size() != before) throw new AssertionError("CarPlay touch posted without a cursor");
            if (fVis.getBoolean(pad)) throw new AssertionError("cursor claimed visible without native overlay");
            /* A stale visible flag must not let the knob click at an invisible cursor. */
            fVis.setBoolean(pad, true);
            if (CursorPad.knobKey(dsi, true)) throw new AssertionError("knob click consumed without a cursor");
            if (fVis.getBoolean(pad)) throw new AssertionError("knob press left an invisible cursor active");
            if (contacts.size() != before) throw new AssertionError("knob posted a touch without a cursor");
        }
        /* When CarPlay is NOT active (e.g. Android Auto / MirrorLink / post-disconnect),
         * Cursor mode must NOT swallow touchpad events before checking foreground(). */
        fMode.setInt(null, CarPlaySettingsUi.TOUCHPAD_MODE_CURSOR);
        fAppActive.setBoolean(null, false);
        stock[0] = stock[1] = stock[2] = 0;
        CursorPad.touchPadPressed(model, 500, 500, 0, padEvent(
            de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED));
        CursorPad.touchPadPositionMoved(model, 500, 500, 520, 510, 0, padEvent(
            de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS));
        CursorPad.touchPadPositionMoved(model, 500, 500, 525, 512, 0, padEvent(
            de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_REL));
        CursorPad.touchPadReleased(model, 520, 510, 0, padEvent(
            de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED));
        if (stock[0] != 1 || stock[1] != 2 || stock[2] != 1)
            throw new AssertionError("Inactive CarPlay swallowed non-CarPlay touchpad events: "
                + Arrays.toString(stock));
        fAppActive.setBoolean(null, true);

        /* Switching to D-pad in the settings drops a shown cursor at once. */
        fMode.setInt(null, CarPlaySettingsUi.TOUCHPAD_MODE_CURSOR);
        fVis.setBoolean(pad, true);
        fMode.setInt(null, CarPlaySettingsUi.TOUCHPAD_MODE_DPAD);
        CursorPad.touchpadModeChanged();
        if (fVis.getBoolean(pad)) throw new AssertionError("D-pad mode left the cursor visible");
        fMode.setInt(null, CarPlaySettingsUi.TOUCHPAD_MODE_DEFAULT);

        /* Knob-click vs cursor wake tests (with live foreground screen + native overlay ready):
         * 1) Bare touch-down + squish (< 42 u) while hidden must NOT wake cursor; knobKey stays stock.
         * 2) TOUCH_PAD_TAPPED while hidden must NOT wake cursor.
         * 3) Immediate brush (< 250 ms) after stockInput() must NOT wake cursor.
         * 4) Deliberate slide (>= 42 u) wakes cursor; knob press within 200 ms of wake still falls back
         *    to stock (accidental brush while pressing knob), while knob press >= 200 ms clicks cursor. */
        Field fWakePending = CursorPad.class.getDeclaredField("wakePending");
        fWakePending.setAccessible(true);
        Field fWakeTime = CursorPad.class.getDeclaredField("wakeTime");
        fWakeTime.setAccessible(true);
        /* Test wake-click guard directly via knobKey + wakeTime when native overlay is simulated ready:
         * Even if visible=true, a wakeTime < 200 ms ago must hide cursor and return false (stock click). */
        Field fNative = CursorPad.class.getDeclaredField("nativeCursor");
        fNative.setAccessible(true);
        Object nc = fNative.get(pad);
        Field fReady = nc.getClass().getDeclaredField("ready");
        fReady.setAccessible(true);
        boolean origReady = fReady.getBoolean(nc);
        try {
            fReady.setBoolean(nc, true);
            /* Simulate hidden cursor + touch-down + knobKey: must stay hidden and NOT consume DDS_SELECT. */
            fVis.setBoolean(pad, false);
            fWakePending.setBoolean(pad, true);
            clock[0] = 2000L;
            if (CursorPad.knobKey(dsi, true)) throw new AssertionError("knobKey consumed press during wakePending");
            if (fVis.getBoolean(pad) || fWakePending.getBoolean(pad))
                throw new AssertionError("knobKey while hidden did not clear wakePending");
            /* Release of that stock knob click must also return false and stay hidden. */
            clock[0] = 2060L;
            if (CursorPad.knobKey(dsi, false)) throw new AssertionError("knobKey release consumed for stock click");
            if (fVis.getBoolean(pad)) throw new AssertionError("stock knob release woke cursor");

            /* Live Cursor Speed setting propagates to active PadGestures instance. */
            Field fGest = CursorPad.class.getDeclaredField("gestures");
            fGest.setAccessible(true);
            com.luka.carplay.input.PadGestures gestures = (com.luka.carplay.input.PadGestures) fGest.get(pad);
            CarPlaySettingsUi.selectCursorSpeed(CarPlaySettingsUi.CURSOR_SPEED_VERY_SLOW);
            if (Math.abs(gestures.gain() - 0.36) > 1e-6)
                throw new AssertionError("cursorSpeedChanged did not apply Very Slow gain: " + gestures.gain());
            CarPlaySettingsUi.selectCursorSpeed(CarPlaySettingsUi.CURSOR_SPEED_FAST);
            if (Math.abs(gestures.gain() - 0.96) > 1e-6)
                throw new AssertionError("cursorSpeedChanged did not apply Fast gain: " + gestures.gain());
            CarPlaySettingsUi.selectCursorSpeed(CarPlaySettingsUi.CURSOR_SPEED_NORMAL);
            if (Math.abs(gestures.gain() - 0.72) > 1e-6)
                throw new AssertionError("cursorSpeedChanged did not restore Normal gain: " + gestures.gain());

            /* 10-second idle auto-recenter check via real CursorPad.maybeRecenterOnWake():
             * - < 10 s idle preserves last position
             * - visible cursor never recenters
             * - >= 10 s idle while hidden resets cursor back to (512, 240) */
            gestures.sample(1, 200, 200, 0, 0, false, 3000L);
            gestures.sample(1, 220, 200, 0, 0, false, 3020L);
            gestures.sample(1, 420, 320, 0, 0, false, 3060L);
            gestures.sample(0, 420, 320, 0, 0, false, 3080L);
            int offX = gestures.x(), offY = gestures.y();
            if (offX == 512 && offY == 240) throw new AssertionError("setup failed to move cursor off-center");
            Field fLastInput = CursorPad.class.getDeclaredField("lastInput");
            fLastInput.setAccessible(true);
            fLastInput.setLong(pad, 3080L);
            java.lang.reflect.Method mRecenter = CursorPad.class.getDeclaredMethod("maybeRecenterOnWake", long.class);
            mRecenter.setAccessible(true);
            fVis.setBoolean(pad, false);
            if (((Boolean) mRecenter.invoke(pad, Long.valueOf(3080L + 9999L))).booleanValue())
                throw new AssertionError("recentered before 10 s idle");
            if (gestures.x() != offX || gestures.y() != offY)
                throw new AssertionError("cursor moved before 10 s idle");
            fVis.setBoolean(pad, true);
            if (((Boolean) mRecenter.invoke(pad, Long.valueOf(3080L + 15000L))).booleanValue())
                throw new AssertionError("recentered while cursor already visible");
            fVis.setBoolean(pad, false);
            if (!((Boolean) mRecenter.invoke(pad, Long.valueOf(3080L + 10000L))).booleanValue())
                throw new AssertionError("did not recenter at 10 s idle");
            if (gestures.x() != 512 || gestures.y() != 240)
                throw new AssertionError("recenter did not reset cursor to (512,240): " + gestures.x() + "," + gestures.y());

            /* #227 Touchpad click checkboxes: Physical Click (default ON) & Double-Tap to Click (default OFF). */
            if (!CarPlaySettingsUi.isCursorPhysicalClickEnabled())
                throw new AssertionError("Physical Click must default ON");
            if (CarPlaySettingsUi.isCursorDoubleTapEnabled() || gestures.doubleTapEnabled())
                throw new AssertionError("Double-Tap to Click must default OFF");

            /* Reflectively mark CarplayBus connected so NativeCursorTransport.show() succeeds during
             * real CursorPad.knobKey() / touchPad*() checks; restore cleanly in finally before the
             * disconnected NativeCursorTransport tests below. */
            CarplayBus bus = CarplayBus.getInstance();
            Field fBusRun = CarplayBus.class.getDeclaredField("running");
            Field fBusSock = CarplayBus.class.getDeclaredField("sock");
            Field fBusOut = CarplayBus.class.getDeclaredField("out");
            Field fBusGen = CarplayBus.class.getDeclaredField("connectionGeneration");
            Field fBusWq = CarplayBus.class.getDeclaredField("writeQueue");
            Field fBusWh = CarplayBus.class.getDeclaredField("writeHead");
            Field fBusWt = CarplayBus.class.getDeclaredField("writeTail");
            Field fBusWc = CarplayBus.class.getDeclaredField("writeCount");
            Field fNcGen = nc.getClass().getDeclaredField("readyGeneration");
            Field fNcDes = nc.getClass().getDeclaredField("desiredVisible");
            Field fNcLast = nc.getClass().getDeclaredField("lastSentVisible");
            fBusRun.setAccessible(true); fBusSock.setAccessible(true); fBusOut.setAccessible(true);
            fBusGen.setAccessible(true); fBusWq.setAccessible(true); fBusWh.setAccessible(true);
            fBusWt.setAccessible(true); fBusWc.setAccessible(true);
            fNcGen.setAccessible(true); fNcDes.setAccessible(true); fNcLast.setAccessible(true);
            boolean origBusRun = fBusRun.getBoolean(bus);
            Object origBusSock = fBusSock.get(bus);
            Object origBusOut = fBusOut.get(bus);
            int origBusGen = fBusGen.getInt(bus);
            int origNcGen = fNcGen.getInt(nc);
            try {
                fBusRun.setBoolean(bus, true);
                fBusSock.set(bus, new java.net.Socket());
                fBusOut.set(bus, new java.io.ByteArrayOutputStream());
                fBusGen.setInt(bus, 1);
                fReady.setBoolean(nc, true);
                fNcGen.setInt(nc, 1);

                /* Physical Click OFF -> knobKey(true) hides visible cursor and returns false (stock select). */
                CarPlaySettingsUi.selectCursorPhysicalClick(0);
                if (CarPlaySettingsUi.isCursorPhysicalClickEnabled())
                    throw new AssertionError("selectCursorPhysicalClick(0) did not update state");
                fVis.setBoolean(pad, true);
                fWakeTime.setLong(pad, 20000L);
                clock[0] = 20500L;
                int beforePhysOff = contacts.size();
                if (CursorPad.knobKey(dsi, true))
                    throw new AssertionError("knobKey consumed press when Physical Click is OFF");
                if (fVis.getBoolean(pad))
                    throw new AssertionError("knobKey with Physical Click OFF did not hide cursor");
                if (contacts.size() != beforePhysOff)
                    throw new AssertionError("knobKey with Physical Click OFF posted touch");

                /* Mid-drag toggle of Physical Click OFF still unwinds an active knobHeld() on release. */
                CarPlaySettingsUi.selectCursorPhysicalClick(1);
                fVis.setBoolean(pad, true);
                fWakeTime.setLong(pad, 21000L);
                clock[0] = 21500L;
                int beforeDrag = contacts.size();
                if (!CursorPad.knobKey(dsi, true) || !gestures.knobHeld())
                    throw new AssertionError("knobKey press failed with Physical Click ON");
                CarPlaySettingsUi.selectCursorPhysicalClick(0);
                clock[0] = 21560L;
                if (!CursorPad.knobKey(dsi, false) || gestures.knobHeld())
                    throw new AssertionError("knobKey release failed to unwind held drag after toggling Physical Click OFF");
                if (contacts.size() != beforeDrag + 2)
                    throw new AssertionError("mid-drag toggle did not emit press+release pair: " + contacts.size());
                CarPlaySettingsUi.selectCursorPhysicalClick(1);

                /* Double-Tap to Click ON: live propagation + hidden-cursor guard + wake/stock guard + full click. */
                CarPlaySettingsUi.selectCursorDoubleTap(1);
                if (!CarPlaySettingsUi.isCursorDoubleTapEnabled() || !gestures.doubleTapEnabled())
                    throw new AssertionError("selectCursorDoubleTap(1) did not propagate to PadGestures");
                Field fStockGuard = CursorPad.class.getDeclaredField("stockInputGuardUntil");
                fStockGuard.setAccessible(true);
                fStockGuard.setLong(pad, 0L);

                /* Hidden cursor must NEVER click on double-tap or TOUCH_PAD_DOUBLETAPPED. */
                fVis.setBoolean(pad, false);
                fWakePending.setBoolean(pad, false);
                int beforeHiddenDt = contacts.size();
                clock[0] = 25000L;
                CursorPad.touchPadPressed(model, 500, 500, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, 25000L, 500, 500, 1));
                clock[0] = 25040L;
                CursorPad.touchPadReleased(model, 500, 500, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, 25040L, 500, 500, 0));
                clock[0] = 25120L;
                CursorPad.touchPadPressed(model, 502, 500, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, 25120L, 502, 500, 1));
                clock[0] = 25160L;
                CursorPad.touchPadReleased(model, 502, 500, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, 25160L, 502, 500, 0));
                clock[0] = 25180L;
                CursorPad.touchPadPressed(model, 502, 500, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_DOUBLETAPPED, 25180L, 502, 500, 1));
                if (contacts.size() != beforeHiddenDt || fVis.getBoolean(pad))
                    throw new AssertionError("hidden cursor clicked or woke on double-tap");

                /* Visible cursor inside wake guard (<200ms) must NOT click on TOUCH_PAD_DOUBLETAPPED. */
                fVis.setBoolean(pad, true);
                fWakeTime.setLong(pad, 26000L);
                clock[0] = 26100L;
                CursorPad.touchPadPressed(model, 500, 500, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_DOUBLETAPPED, 26100L, 500, 500, 1));
                if (contacts.size() != beforeHiddenDt)
                    throw new AssertionError("TOUCH_PAD_DOUBLETAPPED clicked inside wake guard");

                /* Multi-finger TOUCH_PAD_DOUBLETAPPED must NOT click even past wake guard. */
                clock[0] = 26400L;
                CursorPad.touchPadPressed(model, 500, 500, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_DOUBLETAPPED, 26400L, 500, 500, 2));
                if (contacts.size() != beforeHiddenDt)
                    throw new AssertionError("2-finger TOUCH_PAD_DOUBLETAPPED clicked");

                /* Visible cursor past wake guard: 2 taps with intervening TOUCH_PAD_TAPPED
                 * clicks once, trailing TOUCH_PAD_DOUBLETAPPED dedups, and timer finishes release cleanly. */
                int beforeVisDt = contacts.size();
                int timersBefore = timers.size();
                clock[0] = 26500L;
                CursorPad.touchPadPressed(model, 500, 500, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, 26500L, 500, 500, 1));
                clock[0] = 26540L;
                CursorPad.touchPadReleased(model, 500, 500, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, 26540L, 500, 500, 0));
                /* Intervening TOUCH_PAD_TAPPED (phase=0) must NOT clear tap-1! */
                clock[0] = 26550L;
                CursorPad.touchPadPressed(model, 500, 500, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_TAPPED, 26550L, 500, 500, 0));
                clock[0] = 26640L;
                CursorPad.touchPadPressed(model, 504, 502, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, 26640L, 504, 502, 1));
                clock[0] = 26680L;
                CursorPad.touchPadReleased(model, 504, 502, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, 26680L, 504, 502, 0));
                if (contacts.size() != beforeVisDt + 1)
                    throw new AssertionError("visible cursor double-tap did not emit press: " + contacts.size());
                /* Trailing TOUCH_PAD_DOUBLETAPPED must deduplicate! */
                clock[0] = 26695L;
                CursorPad.touchPadPressed(model, 504, 502, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_DOUBLETAPPED, 26695L, 504, 502, 1));
                if (contacts.size() != beforeVisDt + 1)
                    throw new AssertionError("trailing TOUCH_PAD_DOUBLETAPPED double-clicked");
                /* Dispatch scheduled release timer (snapshot end index) -> emits matching touch-up. */
                int timersEnd = timers.size();
                for (int ti = timersBefore; ti < timersEnd; ti++) {
                    timers.get(ti).dispatch();
                }
                if (contacts.size() != beforeVisDt + 2)
                    throw new AssertionError("double-tap release timer did not complete click: " + contacts.size());

                /* #230 Part 1: Touchpad Type (Auto via KbdService, Round, Rectangular) + scaled wake threshold. */
                if (CarPlaySettingsUi.getTouchpadType() != CarPlaySettingsUi.TOUCHPAD_TYPE_AUTO)
                    throw new AssertionError("Touchpad Type must default to Auto");
                if (gestures.isRectangularPad())
                    throw new AssertionError("Auto with KBDTYPE_AU_TOUCHWHEEL must resolve to Round");
                CarPlaySettingsUi.selectTouchpadType(CarPlaySettingsUi.TOUCHPAD_TYPE_RECTANGULAR);
                if (!gestures.isRectangularPad())
                    throw new AssertionError("explicit Rectangular setting did not apply live");
                /* On Rectangular AIT, 20 raw X units = ~49 normalized units >= 42 -> wakes cursor;
                 * on Round, 20 raw X units < 42 -> stays hidden! */
                fStockGuard.setLong(pad, 0L);
                fVis.setBoolean(pad, false);
                fWakePending.setBoolean(pad, false);
                clock[0] = 28000L;
                CursorPad.touchPadPressed(model, 400, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, 28000L, 400, 400, 1));
                clock[0] = 28030L;
                CursorPad.touchPadPositionMoved(model, 400, 400, 420, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, 28030L, 420, 400, 1));
                if (!fVis.getBoolean(pad))
                    throw new AssertionError("20 raw units on Rectangular AIT must wake cursor");
                clock[0] = 28050L;
                CursorPad.touchPadReleased(model, 420, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, 28050L, 420, 400, 0));

                CarPlaySettingsUi.selectTouchpadType(CarPlaySettingsUi.TOUCHPAD_TYPE_ROUND);
                if (gestures.isRectangularPad())
                    throw new AssertionError("explicit Round setting did not apply live");
                fVis.setBoolean(pad, false);
                fWakePending.setBoolean(pad, false);
                clock[0] = 29000L;
                CursorPad.touchPadPressed(model, 400, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, 29000L, 400, 400, 1));
                clock[0] = 29030L;
                CursorPad.touchPadPositionMoved(model, 400, 400, 420, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, 29030L, 420, 400, 1));
                if (fVis.getBoolean(pad))
                    throw new AssertionError("20 raw units on Round pad must NOT wake cursor");
                clock[0] = 29050L;
                CursorPad.touchPadReleased(model, 420, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, 29050L, 420, 400, 0));

                /* Auto with KBDTYPE_AU_ALLINTOUCH (6) auto-detects Rectangular on fresh CursorPad! */
                CarPlaySettingsUi.selectTouchpadType(CarPlaySettingsUi.TOUCHPAD_TYPE_AUTO);
                kbdType[0] = KbdService.KBDTYPE_AU_ALLINTOUCH;
                CursorPad aitPad = ctor.newInstance(fw, config, dsi);
                com.luka.carplay.input.PadGestures aitGest =
                    (com.luka.carplay.input.PadGestures) fGest.get(aitPad);
                if (!aitGest.isRectangularPad())
                    throw new AssertionError("Auto with KBDTYPE_AU_ALLINTOUCH must auto-detect Rectangular");
                kbdType[0] = KbdService.KBDTYPE_AU_TOUCHWHEEL;

                /* #230 Part 2: CursorPad.backKey() keeps visible cursor awake across BACK presses! */
                fCur.set(null, pad);
                fStockGuard.setLong(pad, 0L);
                fVis.setBoolean(pad, true);
                fLastInput.setLong(pad, 30000L);
                clock[0] = 34000L; /* 4.0 s idle (mid-fade) */
                CursorPad.backKey(dsi, true);
                if (!fVis.getBoolean(pad))
                    throw new AssertionError("backKey(true) hid visible cursor");
                if (fLastInput.getLong(pad) != 34000L)
                    throw new AssertionError("backKey(true) did not refresh lastInput");
                if (fStockGuard.getLong(pad) != 0L)
                    throw new AssertionError("backKey(true) set stockInputGuardUntil");
                clock[0] = 34080L;
                CursorPad.backKey(dsi, false);
                if (!fVis.getBoolean(pad) || fLastInput.getLong(pad) != 34080L)
                    throw new AssertionError("backKey(false) did not keep cursor awake");

                /* backKey while hidden must NOT wake cursor or reset idle recenter timestamp! */
                fVis.setBoolean(pad, false);
                fLastInput.setLong(pad, 34080L);
                clock[0] = 36000L;
                CursorPad.backKey(dsi, true);
                CursorPad.backKey(dsi, false);
                if (fVis.getBoolean(pad) || fLastInput.getLong(pad) != 34080L)
                    throw new AssertionError("backKey while hidden woke cursor or touched lastInput");

                /* backKey mid-knob-drag unwinds held touch contact, keeps cursor visible,
                 * and keeps knobPressConsumed armed so DDS_SELECT release stays swallowed! */
                CarPlaySettingsUi.selectCursorPhysicalClick(1);
                fVis.setBoolean(pad, true);
                fWakeTime.setLong(pad, 36000L);
                clock[0] = 36500L;
                int beforeBackDrag = contacts.size();
                if (!CursorPad.knobKey(dsi, true) || !gestures.knobHeld())
                    throw new AssertionError("setup knob drag before backKey failed");
                clock[0] = 36600L;
                CursorPad.backKey(dsi, true);
                if (!fVis.getBoolean(pad) || gestures.knobHeld())
                    throw new AssertionError("backKey mid-drag must unwind knobHeld while keeping cursor visible");
                if (contacts.size() != beforeBackDrag + 2)
                    throw new AssertionError("backKey mid-drag did not release CarPlay touch contact");
                clock[0] = 36680L;
                if (!CursorPad.knobKey(dsi, false))
                    throw new AssertionError("DDS_SELECT release after backKey mid-drag must stay swallowed");

                /* backKey mid-2F swipe/pinch cancels touch, keeps cursor visible, swallows fresh
                 * DDS_SELECT press+release while fingers remain down, and restores normal click
                 * after lift (and also recovers via clearStaleBlock if lift was lost)! */
                fVis.setBoolean(pad, true);
                fWakeTime.setLong(pad, 36800L);
                clock[0] = 37100L;
                int before2f = contacts.size();
                CursorPad.touchPadPressed(model, 400, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, 37100L, 400, 400, 2));
                clock[0] = 37150L;
                CursorPad.touchPadPositionMoved(model, 400, 400, 500, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, 37150L, 500, 400, 2));
                if (contacts.size() < before2f + 1)
                    throw new AssertionError("setup 2F swipe before backKey failed");
                int beforeBackCancel = contacts.size();
                clock[0] = 37180L;
                CursorPad.backKey(dsi, true);
                if (!fVis.getBoolean(pad) || contacts.size() != beforeBackCancel + 1
                        || !contacts.get(contacts.size() - 1).startsWith("0/"))
                    throw new AssertionError("backKey mid-2F did not release contact while keeping cursor visible");
                /* Trailing 2F motion + fresh DDS_SELECT before lift MUST stay swallowed! */
                clock[0] = 37200L;
                CursorPad.touchPadPositionMoved(model, 400, 400, 520, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, 37200L, 520, 400, 2));
                int beforeKnobBlocked = contacts.size();
                if (!CursorPad.knobKey(dsi, true))
                    throw new AssertionError("DDS_SELECT press leaked to stock while BACK-cancelled 2F fingers still down");
                if (contacts.size() != beforeKnobBlocked)
                    throw new AssertionError("swallowed DDS_SELECT during blocked 2F emitted CarPlay touch");
                clock[0] = 37240L;
                if (!CursorPad.knobKey(dsi, false))
                    throw new AssertionError("DDS_SELECT release leaked to stock after swallowed blocked-2F press");
                /* Lift fingers -> normal DDS_SELECT click resumes! */
                clock[0] = 37280L;
                CursorPad.touchPadReleased(model, 520, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, 37280L, 520, 400, 0));
                clock[0] = 37320L;
                int beforeNormalClick = contacts.size();
                if (!CursorPad.knobKey(dsi, true) || !CursorPad.knobKey(dsi, false))
                    throw new AssertionError("DDS_SELECT did not resume clicking after blocked 2F lift");
                if (contacts.size() != beforeNormalClick + 2)
                    throw new AssertionError("resumed DDS_SELECT did not emit press+release");
                /* Lost lift after BACK-cancelled 2F + idle hide (visible=false) must NOT keep
                 * DDS_SELECT swallowed when cursor is hidden! */
                clock[0] = 37350L;
                CursorPad.touchPadPressed(model, 400, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, 37350L, 400, 400, 2));
                clock[0] = 37370L;
                CursorPad.backKey(dsi, true);
                fVis.setBoolean(pad, false); /* e.g. idle hide ran while lift was lost */
                clock[0] = 37380L;
                if (CursorPad.knobKey(dsi, true) || CursorPad.knobKey(dsi, false))
                    throw new AssertionError("stale blocked 2F swallowed stock DDS_SELECT after cursor hid");
                fVis.setBoolean(pad, true);

                /* Lost lift after BACK-cancelled 2F: a fresh 1F down must clearStaleBlock() and work! */
                clock[0] = 37400L;
                CursorPad.touchPadPressed(model, 400, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, 37400L, 400, 400, 2));
                clock[0] = 37450L;
                CursorPad.backKey(dsi, true);
                clock[0] = 37500L; /* lift lost! fresh 1F press arrives directly */
                CursorPad.touchPadPressed(model, 300, 300, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, 37500L, 300, 300, 1));
                if (!gestures.touching())
                    throw new AssertionError("fresh 1F touch-down after lost blocked-2F lift did not clearStaleBlock");
                clock[0] = 37540L;
                CursorPad.touchPadReleased(model, 300, 300, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, 37540L, 300, 300, 0));

                /* #230 P2 #2 + R2: Real CursorPad.start() with stock EvoTMConfiguration:
                 *  - Single-read KbdService snapshot (mutating type after read #1 cannot reject 5/6 or cache AB3).
                 *  - Null KbdService never throws NPE and cleanly rejects CursorPad with stock 256 resolution.
                 *  - Late AB3 (15) while DDS_SELECT is held MUST release the DSI touch contact (0/...)
                 *    AND keep swallowing the matching DDS_SELECT release (and recover if release is lost).
                 *  - Mid-wakePending live Round->Rectangular toggle must NOT phantom-wake on stationary move. */
                final int[] kbdReadCount = new int[]{0};
                final int[] kbdScript = new int[]{KbdService.KBDTYPE_AU_TOUCHWHEEL};
                final boolean[] returnNullKbd = new boolean[]{false};
                KbdService scriptedKbd = mock(KbdService.class, (p, m, a) -> {
                    if (m.getName().equals("getCurrentKeyboardType")) {
                        int idx = kbdReadCount[0]++;
                        return Integer.valueOf(idx < kbdScript.length ? kbdScript[idx] : kbdScript[kbdScript.length - 1]);
                    }
                    return Integer.valueOf(0);
                });
                HMITerminal scriptedTerm = mock(HMITerminal.class, (p, m, a) -> {
                    if (m.getName().equals("getPartialPopupManager")) return emptyPartials;
                    if (m.getName().equals("getKbdService")) return returnNullKbd[0] ? null : scriptedKbd;
                    return null;
                });
                HMIService scriptedHmi = mock(HMIService.class, (p, m, a) -> {
                    if (m.getName().equals("getHMITerminal")) return scriptedTerm;
                    if (m.getName().equals("getRootWindow")) return rootWindow;
                    if (m.getName().equals("getDisplayManager")) return displayManager;
                    if (m.getName().equals("getScreenManager")) return screenManager;
                    if (m.getName().equals("getPopupManager")) return popupManager;
                    if (m.getName().equals("getEventDispatcher")) return dispatcher;
                    return null;
                });
                de.audi.atip.sysapp.carcoding.Coding mockCoding = mock(de.audi.atip.sysapp.carcoding.Coding.class, (p, m, a) -> {
                    if (m.getReturnType() == byte.class) return Byte.valueOf((byte) 0);
                    if (m.getReturnType() == boolean.class) return Boolean.FALSE;
                    if (m.getReturnType() == int.class) return Integer.valueOf(0);
                    return null;
                });
                de.audi.atip.sysapp.carcoding.ISysConstManager mockSysConst = mock(de.audi.atip.sysapp.carcoding.ISysConstManager.class, (p, m, a) -> {
                    if (m.getName().equals("getCarCoding")) return mockCoding;
                    if (m.getReturnType() == boolean.class) return Boolean.FALSE;
                    if (m.getReturnType() == int.class) return Integer.valueOf(0);
                    return null;
                });
                IFrameworkAccess scriptedFw = mock(IFrameworkAccess.class, (p, m, a) -> {
                    String mn = m.getName();
                    if (mn.equals("getHMIService")) return scriptedHmi;
                    if (mn.equals("getSysConstManager")) return mockSysConst;
                    if (mn.equals("getMonotonicTime")) return Long.valueOf(clock[0]);
                    if (mn.equals("getKombiType")) return Integer.valueOf(1);
                    if (mn.equals("getSysConst")) return Integer.valueOf(0);
                    if (m.getReturnType() == boolean.class) return Boolean.FALSE;
                    if (m.getReturnType() == int.class) return Integer.valueOf(0);
                    return null;
                });
                de.audi.app.terminalmode.evo.EvoTMConfiguration evoCfg =
                    new de.audi.app.terminalmode.evo.EvoTMConfiguration(scriptedFw);

                /* Null KbdService -> snapshot returns -1, stock resolution 256, start returns false (zero NPE). */
                returnNullKbd[0] = true;
                int nullSnap = CursorPad.snapshotKeyboardType(scriptedFw);
                if (CursorPad.touchpadResolutionForType(nullSnap) != 256
                        || CursorPad.start(scriptedFw, evoCfg, dsi, nullSnap))
                    throw new AssertionError("null KbdService must yield 256 and reject CursorPad.start cleanly");
                returnNullKbd[0] = false;

                /* Known unsupported AB3 (15) MUST be rejected at start() with exactly 1 KbdService read! */
                kbdReadCount[0] = 0;
                kbdScript[0] = KbdService.KBDTYPE_AU_AB3;
                int ab3Snap = CursorPad.snapshotKeyboardType(scriptedFw);
                if (CursorPad.start(scriptedFw, evoCfg, dsi, ab3Snap) || kbdReadCount[0] != 1)
                    throw new AssertionError("AB3 start failed or read KbdService more than once: reads=" + kbdReadCount[0]);

                /* Single-read snapshot: if type changes right after snapshot (0 -> 15), constructor MUST
                 * keep 0 (not cache 15 as supported!) so the very next refresh cleanly disables CursorPad. */
                final int[] seq0Then15 = new int[]{KbdService.KBDTYPE_UNKONWN, KbdService.KBDTYPE_AU_AB3};
                KbdService seqKbd = mock(KbdService.class, (p, m, a) -> {
                    if (m.getName().equals("getCurrentKeyboardType")) {
                        int idx = kbdReadCount[0]++;
                        return Integer.valueOf(idx < seq0Then15.length ? seq0Then15[idx] : seq0Then15[seq0Then15.length - 1]);
                    }
                    return Integer.valueOf(0);
                });
                HMITerminal seqTerm = mock(HMITerminal.class, (p, m, a) -> {
                    if (m.getName().equals("getPartialPopupManager")) return emptyPartials;
                    if (m.getName().equals("getKbdService")) return seqKbd;
                    return null;
                });
                HMIService seqHmi = mock(HMIService.class, (p, m, a) -> {
                    if (m.getName().equals("getHMITerminal")) return seqTerm;
                    if (m.getName().equals("getRootWindow")) return rootWindow;
                    if (m.getName().equals("getDisplayManager")) return displayManager;
                    if (m.getName().equals("getScreenManager")) return screenManager;
                    if (m.getName().equals("getPopupManager")) return popupManager;
                    if (m.getName().equals("getEventDispatcher")) return dispatcher;
                    return null;
                });
                IFrameworkAccess seqFw = mock(IFrameworkAccess.class, (p, m, a) -> {
                    String mn = m.getName();
                    if (mn.equals("getHMIService")) return seqHmi;
                    if (mn.equals("getSysConstManager")) return mockSysConst;
                    if (mn.equals("getMonotonicTime")) return Long.valueOf(clock[0]);
                    if (mn.equals("getKombiType")) return Integer.valueOf(1);
                    if (m.getReturnType() == boolean.class) return Boolean.FALSE;
                    if (m.getReturnType() == int.class) return Integer.valueOf(0);
                    return null;
                });
                de.audi.app.terminalmode.evo.EvoTMConfiguration seqEvo =
                    new de.audi.app.terminalmode.evo.EvoTMConfiguration(seqFw);
                kbdReadCount[0] = 0;
                int snap0 = CursorPad.snapshotKeyboardType(seqFw);
                if (!CursorPad.start(seqFw, seqEvo, dsi, snap0) || kbdReadCount[0] != 1)
                    throw new AssertionError("0->15 start read KbdService more than once: reads=" + kbdReadCount[0]);
                CursorPad.padTypeChanged();
                if (CursorPad.isActive())
                    throw new AssertionError("0->15 transition cached AB3 as supported instead of disabling");

                /* Late KBDTYPE_UNKONWN (0) resolving to ALLINTOUCH (6) activates Rectangular cleanly! */
                CarPlaySettingsUi.selectTouchpadType(CarPlaySettingsUi.TOUCHPAD_TYPE_AUTO);
                kbdReadCount[0] = 0;
                kbdScript[0] = KbdService.KBDTYPE_UNKONWN;
                if (!CursorPad.start(scriptedFw, evoCfg, dsi) || !CursorPad.isActive() || kbdReadCount[0] != 1)
                    throw new AssertionError("pending KBDTYPE_UNKONWN start failed or read >1 times");
                kbdScript[0] = KbdService.KBDTYPE_AU_ALLINTOUCH;
                CursorPad.padTypeChanged();
                CursorPad lateAit = (CursorPad) fCur.get(null);
                com.luka.carplay.input.PadGestures lateAitGest =
                    (com.luka.carplay.input.PadGestures) fGest.get(lateAit);
                if (!lateAitGest.isRectangularPad())
                    throw new AssertionError("late KbdService resolution to ALLINTOUCH did not activate Rectangular");

                /* Late AB3 (15) during held DDS_SELECT via padTypeChanged, TOUCH_PAD_MOVED_REL, and
                 * fresh TOUCH_PAD_PRESSED: MUST emit DSI up (0/...), report isActive()==false, AND
                 * swallow the matching DDS_SELECT release (plus recover cleanly if release is lost)! */
                CarPlaySettingsUi.selectCursorPhysicalClick(1);
                for (int mode = 0; mode < 4; mode++) {
                    kbdScript[0] = KbdService.KBDTYPE_UNKONWN;
                    if (!CursorPad.start(scriptedFw, evoCfg, dsi))
                        throw new AssertionError("late-AB3-held start failed mode=" + mode);
                    clock[0] = 39000L + mode * 1000L;
                    CursorPad.touchPadPressed(model, 300, 400, 0,
                        padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0], 300, 400, 1));
                    clock[0] += 50L;
                    CursorPad.touchPadPositionMoved(model, 300, 400, 400, 400, 0,
                        padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0], 400, 400, 1));
                    clock[0] += 50L;
                    CursorPad.touchPadReleased(model, 400, 400, 0,
                        padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, clock[0], 400, 400, 0));
                    clock[0] += 300L;
                    int beforeHeld = contacts.size();
                    if (!CursorPad.knobKey(dsi, true) || contacts.size() != beforeHeld + 1
                            || !contacts.get(contacts.size() - 1).startsWith("1/"))
                        throw new AssertionError("setup held knob press failed mode=" + mode);
                    kbdScript[0] = KbdService.KBDTYPE_AU_AB3;
                    if (mode == 0 || mode == 3) {
                        CursorPad.padTypeChanged();
                    } else if (mode == 1) {
                        CursorPad.touchPadPositionMoved(model, 0, 0, 10, 0, 0,
                            padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_REL, clock[0] + 10L, 10, 0, 1));
                    } else {
                        CursorPad.touchPadPressed(model, 300, 400, 0,
                            padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0] + 10L, 300, 400, 1));
                    }
                    if (CursorPad.isActive())
                        throw new AssertionError("late AB3 during held knob stayed active mode=" + mode);
                    if (contacts.size() != beforeHeld + 2 || !contacts.get(contacts.size() - 1).startsWith("0/"))
                        throw new AssertionError("late AB3 during held knob stranded DSI down contact mode=" + mode);
                    if (mode == 3) {
                        /* Lost release recovery: fresh DDS_SELECT press must fall through to stock. */
                        if (CursorPad.knobKey(dsi, true))
                            throw new AssertionError("fresh DDS_SELECT press after lost release did not fall through");
                    } else {
                        if (!CursorPad.knobKey(dsi, false))
                            throw new AssertionError("orphan DDS_SELECT release leaked to stock mode=" + mode);
                    }
                    if (fCur.get(null) != null)
                        throw new AssertionError("unsupported teardown did not clear current mode=" + mode);
                }

                /* #230 R3 P2 #1a: Captured 1F finger on visible cursor + type->15 + DDS_SELECT press
                 * MUST validate immediately, disable CursorPad with ZERO new DSI down, and pass
                 * both press and release to stock! */
                kbdScript[0] = KbdService.KBDTYPE_UNKONWN;
                if (!CursorPad.start(scriptedFw, evoCfg, dsi))
                    throw new AssertionError("R3 1F-touch+AB3 start failed");
                clock[0] = 43100L;
                CursorPad.touchPadPressed(model, 300, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0], 300, 400, 1));
                clock[0] += 50L;
                CursorPad.touchPadPositionMoved(model, 300, 400, 400, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0], 400, 400, 1));
                clock[0] += 50L;
                CursorPad.touchPadReleased(model, 400, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, clock[0], 400, 400, 0));
                clock[0] += 300L;
                CursorPad.touchPadPressed(model, 400, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0], 400, 400, 1));
                int beforeTouchAb3 = contacts.size();
                kbdScript[0] = KbdService.KBDTYPE_AU_AB3;
                if (CursorPad.knobKey(dsi, true) || CursorPad.isActive()
                        || contacts.size() != beforeTouchAb3 || CursorPad.knobKey(dsi, false))
                    throw new AssertionError("captured 1F + late AB3 generated DSI click or split knob pair");

                /* #230 R3 P2 #1b: Captured 2F swipe + type->15 + MOVED_REL/MOVED_ABS MUST emit 0/...
                 * touch-up, disable CursorPad, and swallow the unmatched tail! */
                kbdScript[0] = KbdService.KBDTYPE_UNKONWN;
                if (!CursorPad.start(scriptedFw, evoCfg, dsi))
                    throw new AssertionError("R3 2F-swipe+AB3 start failed");
                clock[0] = 43500L;
                CursorPad.touchPadPressed(model, 400, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0], 400, 400, 2));
                clock[0] += 50L;
                CursorPad.touchPadPositionMoved(model, 400, 400, 500, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0], 500, 400, 2));
                int before2fAb3 = contacts.size();
                kbdScript[0] = KbdService.KBDTYPE_AU_AB3;
                CursorPad.touchPadPositionMoved(model, 0, 0, 10, 0, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_REL, clock[0] + 10L, 10, 0, 2));
                if (CursorPad.isActive() || contacts.size() != before2fAb3 + 1
                        || !contacts.get(contacts.size() - 1).startsWith("0/"))
                    throw new AssertionError("captured 2F swipe + late AB3 did not end touch and disable");

                /* #230 R3 P2 #2a: Lost DDS_SELECT release while held + type->15 + fresh DDS_SELECT press
                 * MUST release stale DSI contact (0/...), disable CursorPad, and pass BOTH edges to stock! */
                kbdScript[0] = KbdService.KBDTYPE_UNKONWN;
                if (!CursorPad.start(scriptedFw, evoCfg, dsi))
                    throw new AssertionError("R3 lost-release+AB3 start failed");
                clock[0] = 43700L;
                CursorPad.touchPadPressed(model, 300, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0], 300, 400, 1));
                clock[0] += 50L;
                CursorPad.touchPadPositionMoved(model, 300, 400, 400, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0], 400, 400, 1));
                clock[0] += 50L;
                CursorPad.touchPadReleased(model, 400, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, clock[0], 400, 400, 0));
                clock[0] += 300L;
                int beforeLostRel = contacts.size();
                if (!CursorPad.knobKey(dsi, true))
                    throw new AssertionError("R3 lost-release setup press failed");
                kbdScript[0] = KbdService.KBDTYPE_AU_AB3; /* release lost! */
                if (CursorPad.knobKey(dsi, true) || CursorPad.isActive()
                        || contacts.size() != beforeLostRel + 2
                        || !contacts.get(contacts.size() - 1).startsWith("0/")
                        || CursorPad.knobKey(dsi, false))
                    throw new AssertionError("lost release + late AB3 stranded DSI down or split stock pair");

                /* #230 R3 P2 #2b: Service stop/restart while consumed DDS_SELECT release is still
                 * outstanding MUST still swallow that orphan release instead of leaking it to stock! */
                kbdScript[0] = KbdService.KBDTYPE_UNKONWN;
                if (!CursorPad.start(scriptedFw, evoCfg, dsi))
                    throw new AssertionError("R3 restart+release start failed");
                clock[0] = 43900L;
                CursorPad.touchPadPressed(model, 300, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0], 300, 400, 1));
                clock[0] += 50L;
                CursorPad.touchPadPositionMoved(model, 300, 400, 400, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0], 400, 400, 1));
                clock[0] += 50L;
                CursorPad.touchPadReleased(model, 400, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, clock[0], 400, 400, 0));
                clock[0] += 300L;
                if (!CursorPad.knobKey(dsi, true))
                    throw new AssertionError("R3 restart setup press failed");
                kbdScript[0] = KbdService.KBDTYPE_AU_AB3;
                CursorPad.padTypeChanged();
                CursorPad.ending(dsi);
                CursorPad.start(scriptedFw, evoCfg, dsi); /* returns false at 15 */
                if (!CursorPad.knobKey(dsi, false))
                    throw new AssertionError("restart during held DDS_SELECT leaked orphan release to stock");

                /* #230 R4 P2 #1: Hidden wake -> late AB3 -> rejecting move + ALL subsequent moves & lift
                 * MUST be swallowed until lift (zero stock model calls), then fresh press passes to stock! */
                kbdScript[0] = KbdService.KBDTYPE_UNKONWN;
                if (!CursorPad.start(scriptedFw, evoCfg, dsi))
                    throw new AssertionError("R4 tail-swallow start failed");
                final int[] stockTail = new int[3];
                VirtualButtonModelGUI countModel = mock(VirtualButtonModelGUI.class, (p, m, a) -> {
                    if (m.getName().equals("getID"))
                        return Integer.valueOf(ICoreTerminalModeModelBank.TERMINAL_MODE_VIRTUAL_BUTTON);
                    if (m.getName().equals("touchPadPressed")) stockTail[0]++;
                    else if (m.getName().equals("touchPadPositionMoved")) stockTail[1]++;
                    else if (m.getName().equals("touchPadReleased")) stockTail[2]++;
                    else if (m.getReturnType() == boolean.class) return Boolean.FALSE;
                    else if (m.getReturnType() == int.class) return Integer.valueOf(0);
                    return null;
                });
                clock[0] = 43950L;
                CursorPad.touchPadPressed(countModel, 20, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0], 20, 100, 1));
                kbdScript[0] = KbdService.KBDTYPE_AU_AB3;
                CursorPad.touchPadPositionMoved(countModel, 20, 100, 30, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0] + 20L, 30, 100, 1));
                if (CursorPad.isActive())
                    throw new AssertionError("R4 tail-swallow did not disable CursorPad on rejecting move");
                CursorPad.touchPadPositionMoved(countModel, 20, 100, 40, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0] + 40L, 40, 100, 1));
                CursorPad.touchPadPositionMoved(countModel, 20, 100, 240, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0] + 60L, 240, 100, 1));
                CursorPad.touchPadReleased(countModel, 240, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, clock[0] + 80L, 240, 100, 0));
                if (stockTail[0] != 0 || stockTail[1] != 0 || stockTail[2] != 0)
                    throw new AssertionError("R4 leaked unmatched touch tail to stock: "
                        + stockTail[0] + "/" + stockTail[1] + "/" + stockTail[2]);
                /* Genuine fresh stroke after lift MUST pass to stock cleanly! */
                CursorPad.touchPadPressed(countModel, 20, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0] + 120L, 20, 100, 1));
                CursorPad.touchPadReleased(countModel, 20, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, clock[0] + 140L, 20, 100, 0));
                if (stockTail[0] != 1 || stockTail[2] != 1)
                    throw new AssertionError("R4 blocked genuine fresh stock stroke after tail lift");

                /* #230 R4 P2 #2 + Low: Direct repeat start() while DDS_SELECT is held MUST release
                 * DSI touch contact (0/...) AND preserve orphan-release suppression; and an old
                 * pending release arriving during a new provisional swipe MUST also validate late AB3! */
                kbdScript[0] = KbdService.KBDTYPE_AU_TOUCHWHEEL;
                if (!CursorPad.start(scriptedFw, evoCfg, dsi))
                    throw new AssertionError("R4 repeat-start setup failed");
                clock[0] = 44100L;
                CursorPad.touchPadPressed(model, 300, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0], 300, 400, 1));
                clock[0] += 50L;
                CursorPad.touchPadPositionMoved(model, 300, 400, 400, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0], 400, 400, 1));
                clock[0] += 50L;
                CursorPad.touchPadReleased(model, 400, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, clock[0], 400, 400, 0));
                clock[0] += 300L;
                int beforeRepeat = contacts.size();
                if (!CursorPad.knobKey(dsi, true))
                    throw new AssertionError("R4 repeat-start knob press failed");
                kbdScript[0] = KbdService.KBDTYPE_UNKONWN;
                if (!CursorPad.start(scriptedFw, evoCfg, dsi))
                    throw new AssertionError("R4 repeat-start at UNKNOWN failed");
                if (contacts.size() != beforeRepeat + 2 || !contacts.get(contacts.size() - 1).startsWith("0/"))
                    throw new AssertionError("R4 repeat start() stranded held DSI down contact");
                /* Start a 2F swipe in the new provisional session, flip to AB3, deliver old release! */
                clock[0] += 50L;
                CursorPad.touchPadPressed(model, 400, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0], 400, 400, 2));
                clock[0] += 50L;
                CursorPad.touchPadPositionMoved(model, 400, 400, 500, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0], 500, 400, 2));
                int beforeOldRel = contacts.size();
                kbdScript[0] = KbdService.KBDTYPE_AU_AB3;
                if (!CursorPad.knobKey(dsi, false))
                    throw new AssertionError("R4 old pending release leaked to stock in new session");
                if (CursorPad.isActive() || contacts.size() != beforeOldRel + 1
                        || !contacts.get(contacts.size() - 1).startsWith("0/"))
                    throw new AssertionError("R4 old pending release did not validate late AB3 on new provisional swipe");
                /* Clean lift clears pendingTouchTailAfterStop before subsequent tests. */
                CursorPad.touchPadReleased(model, 500, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, clock[0] + 40L, 500, 400, 0));

                /* #230 R5 P2: Hidden wake at UNKNOWN (0) -> stock DDS_SELECT press clears capture ->
                 * type->15 -> DDS_SELECT release tears down -> same finger ABS 40, 240 + lift MUST
                 * stay swallowed (zero stock moves/release), then fresh press passes to stock! */
                kbdScript[0] = KbdService.KBDTYPE_UNKONWN;
                if (!CursorPad.start(scriptedFw, evoCfg, dsi))
                    throw new AssertionError("R5 knob-takeover tail start failed");
                stockTail[0] = 0; stockTail[1] = 0; stockTail[2] = 0;
                clock[0] = 44500L;
                CursorPad.touchPadPressed(countModel, 20, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0], 20, 100, 1));
                if (stockTail[0] != 0)
                    throw new AssertionError("R5 hidden wake press leaked to stock");
                if (CursorPad.knobKey(dsi, true))
                    throw new AssertionError("R5 hidden DDS_SELECT press should go to stock");
                kbdScript[0] = KbdService.KBDTYPE_AU_AB3;
                if (CursorPad.knobKey(dsi, false) || CursorPad.isActive())
                    throw new AssertionError("R5 DDS_SELECT release should go to stock and disable AB3");
                CursorPad.touchPadPositionMoved(countModel, 20, 100, 40, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0] + 40L, 40, 100, 1));
                CursorPad.touchPadPositionMoved(countModel, 40, 100, 240, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0] + 60L, 240, 100, 1));
                CursorPad.touchPadReleased(countModel, 240, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, clock[0] + 80L, 240, 100, 0));
                if (stockTail[0] != 0 || stockTail[1] != 0 || stockTail[2] != 0)
                    throw new AssertionError("R5 knob-takeover leaked touch tail to stock: "
                        + stockTail[0] + "/" + stockTail[1] + "/" + stockTail[2]);
                CursorPad.touchPadPressed(countModel, 20, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0] + 120L, 20, 100, 1));
                CursorPad.touchPadReleased(countModel, 20, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, clock[0] + 140L, 20, 100, 0));
                if (stockTail[0] != 1 || stockTail[2] != 1)
                    throw new AssertionError("R5 fresh stroke after knob-takeover lift did not reach stock");

                /* #230 R5 Low: Old withheld touch tail across provisional restart MUST also validate
                 * late AB3 on the new pad while swallowing the old tail! */
                kbdScript[0] = KbdService.KBDTYPE_AU_TOUCHWHEEL;
                if (!CursorPad.start(scriptedFw, evoCfg, dsi))
                    throw new AssertionError("R5 restart-tail setup failed");
                stockTail[0] = 0; stockTail[1] = 0; stockTail[2] = 0;
                CursorPad.touchPadPressed(countModel, 20, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0] + 200L, 20, 100, 1));
                kbdScript[0] = KbdService.KBDTYPE_UNKONWN;
                if (!CursorPad.start(scriptedFw, evoCfg, dsi))
                    throw new AssertionError("R5 provisional restart failed");
                kbdScript[0] = KbdService.KBDTYPE_AU_AB3;
                CursorPad.touchPadPositionMoved(countModel, 0, 0, 10, 0, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_REL, clock[0] + 220L, 10, 0, 1));
                CursorPad.touchPadReleased(countModel, 20, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, clock[0] + 240L, 20, 100, 0));
                if (CursorPad.isActive() || stockTail[0] != 0 || stockTail[1] != 0 || stockTail[2] != 0)
                    throw new AssertionError("R5 old touch tail skipped provisional AB3 validation or leaked");

                /* #230 R6 P2 #1: Resting finger after 4560 ms idle hide (real scheduled 80 ms
                 * ticks past softTimeout + IDLE_HIDE_MS) MUST still wake & move cursor without lift! */
                kbdScript[0] = KbdService.KBDTYPE_AU_TOUCHWHEEL;
                CarPlaySettingsUi.selectTouchpadType(CarPlaySettingsUi.TOUCHPAD_TYPE_AUTO);
                if (!CursorPad.start(scriptedFw, evoCfg, dsi))
                    throw new AssertionError("R6 idle-resume start failed");
                CursorPad idlePad = (CursorPad) fCur.get(null);
                com.luka.carplay.input.PadGestures idleGest =
                    (com.luka.carplay.input.PadGestures) fGest.get(idlePad);
                clock[0] = 45000L;
                CursorPad.touchPadPressed(model, 300, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0], 300, 100, 1));
                clock[0] += 50L;
                CursorPad.touchPadPositionMoved(model, 300, 100, 400, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0], 400, 100, 1));
                clock[0] += 50L;
                CursorPad.touchPadReleased(model, 400, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, clock[0], 400, 100, 0));
                clock[0] += 300L;
                int idleStartX = idleGest.x();
                CursorPad.touchPadPressed(model, 400, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0], 400, 100, 1));
                for (int step = 0; step < 57; step++) { /* 57 * 80 ms = 4560 ms -> hides after 4500 ms */
                    clock[0] += 80L;
                    int n = timers.size();
                    for (int ti = 0; ti < n; ti++) timers.remove(0).dispatch();
                }
                if (fVis.getBoolean(idlePad))
                    throw new AssertionError("R6 idle pad did not hide at 4560 ms");
                for (int mx = 500; mx <= 700; mx += 100) {
                    clock[0] += 50L;
                    CursorPad.touchPadPositionMoved(model, mx - 100, 100, mx, 100, 0,
                        padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0], mx, 100, 1));
                }
                if (!fVis.getBoolean(idlePad) || idleGest.x() <= idleStartX)
                    throw new AssertionError("R6 resting finger failed to resume after 4560 ms idle hide: vis="
                        + fVis.getBoolean(idlePad) + " x=" + idleGest.x());
                CursorPad.touchPadReleased(model, 700, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, clock[0] + 40L, 700, 100, 0));

                /* #230 R6 P2 #2: Stale blocked 2F after lost lift + D-pad switch + fresh stock 1F press
                 * + late AB3 (or disconnect) MUST NOT swallow the moves/release of that fresh stock stroke! */
                kbdScript[0] = KbdService.KBDTYPE_UNKONWN;
                if (!CursorPad.start(scriptedFw, evoCfg, dsi))
                    throw new AssertionError("R6 stale-2f-dpad start failed");
                clock[0] = 52000L;
                CursorPad.touchPadPressed(countModel, 400, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0], 400, 100, 2));
                clock[0] += 50L;
                CursorPad.touchPadPositionMoved(countModel, 400, 100, 500, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0], 500, 100, 2));
                CursorPad.hideOnDeactivate(); /* old lift lost! */
                fMode.setInt(null, CarPlaySettingsUi.TOUCHPAD_MODE_DPAD);
                stockTail[0] = 0; stockTail[1] = 0; stockTail[2] = 0;
                clock[0] += 50L;
                CursorPad.touchPadPressed(countModel, 20, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0], 20, 100, 1));
                kbdScript[0] = KbdService.KBDTYPE_AU_AB3;
                CursorPad.touchPadPositionMoved(countModel, 20, 100, 40, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0] + 40L, 40, 100, 1));
                CursorPad.touchPadPositionMoved(countModel, 40, 100, 240, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0] + 80L, 240, 100, 1));
                CursorPad.touchPadReleased(countModel, 240, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, clock[0] + 120L, 240, 100, 0));
                fMode.setInt(null, CarPlaySettingsUi.TOUCHPAD_MODE_CURSOR);
                if (stockTail[0] != 1 || stockTail[1] != 2 || stockTail[2] != 1)
                    throw new AssertionError("R6 stale blocked 2F swallowed fresh stock stroke: "
                        + stockTail[0] + "/" + stockTail[1] + "/" + stockTail[2]);

                /* #230 R9 P2: Provisional (0) press started off-foreground -> foreground returns
                 * BEFORE move 1 -> move 1 MUST keep forwarding to stock (so silent tracker updates)
                 * instead of being swallowed at !pad.captured, and AB3 on move 2 gets full [1,2,1]! */
                kbdScript[0] = KbdService.KBDTYPE_UNKONWN;
                if (!CursorPad.start(scriptedFw, evoCfg, dsi))
                    throw new AssertionError("R9 fg-return start failed");
                stockTail[0] = 0; stockTail[1] = 0; stockTail[2] = 0;
                fAppActive.setBoolean(null, false);
                clock[0] = 52400L;
                CursorPad.touchPadPressed(countModel, 20, 100, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, clock[0], 20, 100, 1));
                fAppActive.setBoolean(null, true); /* foreground returns BEFORE move 1! */
                CursorPad.touchPadPositionMoved(countModel, 20, 100, 120, 220, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0] + 50L, 120, 220, 1));
                kbdScript[0] = KbdService.KBDTYPE_AU_AB3;
                CursorPad.touchPadPositionMoved(countModel, 120, 220, 240, 220, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, clock[0] + 100L, 240, 220, 1));
                CursorPad.touchPadReleased(countModel, 240, 220, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, clock[0] + 150L, 240, 220, 0));
                if (CursorPad.isActive() || stockTail[0] != 1 || stockTail[1] != 2 || stockTail[2] != 1)
                    throw new AssertionError("R9 foreground return dropped move 1: active="
                        + CursorPad.isActive() + " stock=" + stockTail[0] + "/" + stockTail[1] + "/" + stockTail[2]);

                /* #230 R3 Low: Custom 1024 ITerminalModeConfiguration starting at UNKNOWN (0)
                 * MUST still reject late AB3 (15) on refresh! */
                ITerminalModeConfiguration custom1024 = mock(ITerminalModeConfiguration.class, (p, m, a) -> {
                    String mn = m.getName();
                    if (mn.equals("hasTouchpad")) return Boolean.TRUE;
                    if (mn.equals("hasTouchscreen")) return Boolean.FALSE;
                    if (mn.equals("getWindowResolutionX") || mn.equals("getTouchPadResolutionX")
                            || mn.equals("getTouchPadResolutionY")) return Integer.valueOf(1024);
                    if (mn.equals("getWindowResolutionY")) return Integer.valueOf(480);
                    if (m.getReturnType() == boolean.class) return Boolean.FALSE;
                    return Integer.valueOf(0);
                });
                kbdScript[0] = KbdService.KBDTYPE_UNKONWN;
                if (!CursorPad.start(scriptedFw, custom1024, dsi))
                    throw new AssertionError("custom 1024 start at UNKNOWN failed");
                kbdScript[0] = KbdService.KBDTYPE_AU_AB3;
                CursorPad.padTypeChanged();
                if (CursorPad.isActive())
                    throw new AssertionError("custom 1024 config cached late AB3 as supported");

                /* Low #1: Hidden Round cursor wakePending must snapshot wake scale on down so a
                 * live Round->Rectangular toggle does not phantom-wake on a stationary repeat. */
                fCur.set(null, pad);
                CarPlaySettingsUi.selectTouchpadType(CarPlaySettingsUi.TOUCHPAD_TYPE_ROUND);
                fVis.setBoolean(pad, false);
                fStockGuard.setLong(pad, 0L);
                clock[0] = 44000L;
                CursorPad.touchPadPressed(model, 400, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_PRESSED, 44000L, 400, 400, 1));
                clock[0] = 44030L;
                CursorPad.touchPadPositionMoved(model, 400, 400, 420, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, 44030L, 420, 400, 1));
                if (fVis.getBoolean(pad))
                    throw new AssertionError("20u Round move unexpectedly woke cursor");
                CarPlaySettingsUi.selectTouchpadType(CarPlaySettingsUi.TOUCHPAD_TYPE_RECTANGULAR);
                clock[0] = 44060L;
                CursorPad.touchPadPositionMoved(model, 400, 400, 420, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_MOVED_ABS, 44060L, 420, 400, 1));
                if (fVis.getBoolean(pad))
                    throw new AssertionError("stationary move after live Round->Rect switch phantom-woke hidden cursor");
                clock[0] = 44090L;
                CursorPad.touchPadReleased(model, 420, 400, 0,
                    padTouch(de.audi.atip.hmi.event.TouchEvent.TOUCH_PAD_RELEASED, 44090L, 420, 400, 0));
                CarPlaySettingsUi.selectTouchpadType(CarPlaySettingsUi.TOUCHPAD_TYPE_AUTO);
                kbdType[0] = KbdService.KBDTYPE_AU_TOUCHWHEEL;
                fCur.set(null, pad);

                /* backKey when CarPlay is NOT foreground must hide visible cursor cleanly. */
                fAppActive.setBoolean(null, false);
                clock[0] = 38000L;
                CursorPad.backKey(dsi, true);
                if (fVis.getBoolean(pad))
                    throw new AssertionError("backKey off-foreground did not hide cursor");
                fAppActive.setBoolean(null, true);
            } finally {
                fBusRun.setBoolean(bus, origBusRun);
                fBusSock.set(bus, origBusSock);
                fBusOut.set(bus, origBusOut);
                fBusGen.setInt(bus, origBusGen);
                java.util.Arrays.fill((Object[]) fBusWq.get(bus), null);
                fBusWh.setInt(bus, 0);
                fBusWt.setInt(bus, 0);
                fBusWc.setInt(bus, 0);
                fNcGen.setInt(nc, origNcGen);
                fNcDes.setBoolean(nc, false);
                fNcLast.setBoolean(nc, false);
            }
        } finally {
            CarPlaySettingsUi.selectCursorSpeed(CarPlaySettingsUi.CURSOR_SPEED_DEFAULT);
            CarPlaySettingsUi.selectCursorPhysicalClick(CarPlaySettingsUi.CURSOR_PHYSICAL_CLICK_DEFAULT);
            CarPlaySettingsUi.selectCursorDoubleTap(CarPlaySettingsUi.CURSOR_DOUBLE_TAP_DEFAULT);
            CarPlaySettingsUi.selectTouchpadType(CarPlaySettingsUi.TOUCHPAD_TYPE_DEFAULT);
            fReady.setBoolean(nc, origReady);
        }

        try {
            Class.forName("com.luka.carplay.input.CarPlayCursorRing");
            throw new AssertionError("Java EAL cursor ring fallback is still shipped");
        } catch (ClassNotFoundException expected) { }

        /* Partial-popup classification (regression tests for VolumePopup=52 in SLOT_DEFAULT_POPUPS,
         * interactive UserHints 96/97/103/105/400118 in SLOT_USER_HINTS, and slots 12/13):
         * Also verify getCurrentVisiblePopup is NEVER called for slots where hasVisiblePopupInSlot is false! */
        Method mHasBlocking = CursorPad.class.getDeclaredMethod("hasBlockingPartialPopup", IPartialPopupManager.class);
        mHasBlocking.setAccessible(true);
        final int[] activeSlot = new int[]{-1};
        final int[] activePopupId = new int[]{-1};
        final boolean[] returnNullPopup = new boolean[]{false};
        IPartialPopupManager popups = mock(IPartialPopupManager.class, (p, m, a) -> {
            if (m.getName().equals("hasVisiblePopupInSlot")) {
                int s = ((Integer) a[0]).intValue();
                return Boolean.valueOf(s == activeSlot[0]);
            }
            if (m.getName().equals("getCurrentVisiblePopup")) {
                int s = ((Integer) a[0]).intValue();
                if (s != activeSlot[0]) {
                    throw new AssertionError("getCurrentVisiblePopup called without hasVisiblePopupInSlot guard on slot " + s);
                }
                if (returnNullPopup[0]) return null;
                final int id = activePopupId[0];
                return mock(IPartialPopupController.class, (pp, pm, pa) ->
                    pm.getName().equals("getID") ? Integer.valueOf(id) : Integer.valueOf(0));
            }
            return null;
        });
        /* Empty -> not blocked */
        if (((Boolean) mHasBlocking.invoke(null, popups)).booleanValue())
            throw new AssertionError("empty popup manager blocked cursor");
        /* SLOT_DEFAULT_POPUPS (0): 52 (VolumePopup), 61 (TrafficAnnouncement), 64 (Diagnosis) allowed */
        activeSlot[0] = IPartialPopupManager.SLOT_DEFAULT_POPUPS;
        int[] allowedDefault = { 52, 61, 64 };
        for (int i = 0; i < allowedDefault.length; i++) {
            activePopupId[0] = allowedDefault[i];
            if (((Boolean) mHasBlocking.invoke(null, popups)).booleanValue())
                throw new AssertionError("non-interactive default popup " + allowedDefault[i] + " blocked cursor");
        }
        /* SLOT_DEFAULT_POPUPS (0): interactive/modal popups or null controller MUST block */
        int[] blockedDefault = { 67, 184, 600298, 3200007 };
        for (int i = 0; i < blockedDefault.length; i++) {
            activePopupId[0] = blockedDefault[i];
            if (!((Boolean) mHasBlocking.invoke(null, popups)).booleanValue())
                throw new AssertionError("interactive default popup " + blockedDefault[i] + " failed to block cursor");
        }
        returnNullPopup[0] = true;
        if (!((Boolean) mHasBlocking.invoke(null, popups)).booleanValue())
            throw new AssertionError("null default popup controller failed to block cursor");
        returnNullPopup[0] = false;
        /* SLOT_USER_HINTS (10): 75/76/78/80/81/98 allowed; 96/97/103/105/400118/null MUST block */
        activeSlot[0] = IPartialPopupManager.SLOT_USER_HINTS;
        int[] allowedHints = { 75, 76, 78, 80, 81, 98 };
        for (int i = 0; i < allowedHints.length; i++) {
            activePopupId[0] = allowedHints[i];
            if (((Boolean) mHasBlocking.invoke(null, popups)).booleanValue())
                throw new AssertionError("non-interactive UserHint " + allowedHints[i] + " blocked cursor");
        }
        int[] blockedHints = { 96, 97, 103, 105, 400118 };
        for (int i = 0; i < blockedHints.length; i++) {
            activePopupId[0] = blockedHints[i];
            if (!((Boolean) mHasBlocking.invoke(null, popups)).booleanValue())
                throw new AssertionError("interactive UserHint " + blockedHints[i] + " failed to block cursor");
        }
        returnNullPopup[0] = true;
        if (!((Boolean) mHasBlocking.invoke(null, popups)).booleanValue())
            throw new AssertionError("null UserHint controller failed to block cursor");
        returnNullPopup[0] = false;
        /* Modal slots: POPINS, PARKING, GREY_OUT_DUMMY_SLOT_G24, CONVERSION_MATRIX MUST block; OSD allowed */
        int[] blockedSlots = {
            IPartialPopupManager.SLOT_POPINS_LEFT,
            IPartialPopupManager.SLOT_POPINS_RIGHT,
            IPartialPopupManager.SLOT_PARKING_POPUPS,
            IPartialPopupManager.SLOT_PARKING_POPUPS_2,
            IPartialPopupManager.SLOT_PARKING_POPUPS_3,
            IPartialPopupManager.SLOT_GREY_OUT_DUMMY_SLOT_G24,
            IPartialPopupManager.SLOT_CONVERSION_MATRIX
        };
        for (int i = 0; i < blockedSlots.length; i++) {
            activeSlot[0] = blockedSlots[i];
            if (!((Boolean) mHasBlocking.invoke(null, popups)).booleanValue())
                throw new AssertionError("modal slot " + blockedSlots[i] + " failed to block cursor");
        }
        activeSlot[0] = IPartialPopupManager.SLOT_OSD;
        if (((Boolean) mHasBlocking.invoke(null, popups)).booleanValue())
            throw new AssertionError("SLOT_OSD unexpectedly blocked cursor");

        /* Stale knobPressConsumed (e.g. lost release across focus change) must NOT eat the
         * release of a subsequent stock knob press while the cursor is hidden. */
        Field fKnobConsumed = CursorPad.class.getDeclaredField("knobPressConsumed");
        fKnobConsumed.setAccessible(true);
        fVis.setBoolean(pad, false);
        fKnobConsumed.setBoolean(pad, true);
        if (CursorPad.knobKey(dsi, true))
            throw new AssertionError("stock knob press consumed when cursor hidden");
        if (fKnobConsumed.getBoolean(pad))
            throw new AssertionError("stale knobPressConsumed was not cleared on new press");
        if (CursorPad.knobKey(dsi, false))
            throw new AssertionError("stale knobPressConsumed ate stock knob release");

        /* NativeCursorTransport: EVT_CURSOR_READY (0 or 1) resets lastSentVisible while
         * preserving desiredVisible so renew() resyncs (or returns false when unavailable). */
        Field fDesired = nc.getClass().getDeclaredField("desiredVisible");
        fDesired.setAccessible(true);
        Field fLastSent = nc.getClass().getDeclaredField("lastSentVisible");
        fLastSent.setAccessible(true);
        Method mOnFrame = nc.getClass().getDeclaredMethod("onFrame", int.class, int.class, byte[].class, int.class);
        mOnFrame.setAccessible(true);
        Method mRenew = nc.getClass().getDeclaredMethod("renew", long.class);
        mRenew.setAccessible(true);
        fDesired.setBoolean(nc, true);
        fLastSent.setBoolean(nc, true);
        mOnFrame.invoke(nc, Integer.valueOf(CarplayBus.EVT_CURSOR_READY),
            Integer.valueOf(CarplayBus.FLAG_BINARY), new byte[]{1}, Integer.valueOf(1));
        if (fLastSent.getBoolean(nc))
            throw new AssertionError("EVT_CURSOR_READY=1 did not reset lastSentVisible");
        if (!fDesired.getBoolean(nc))
            throw new AssertionError("EVT_CURSOR_READY=1 unexpectedly cleared desiredVisible");
        /* Even right after a sticky READY=1 replay, renew() must attempt resync (and fail
         * cleanly here since CarplayBus is disconnected, clearing desiredVisible). */
        if (((Boolean) mRenew.invoke(nc, Long.valueOf(100L))).booleanValue())
            throw new AssertionError("renew skipped resync after sticky READY=1 replay");
        if (fDesired.getBoolean(nc) || fLastSent.getBoolean(nc))
            throw new AssertionError("failed renew did not clear desiredVisible/lastSentVisible");
        fDesired.setBoolean(nc, true);
        fLastSent.setBoolean(nc, true);
        mOnFrame.invoke(nc, Integer.valueOf(CarplayBus.EVT_CURSOR_READY),
            Integer.valueOf(CarplayBus.FLAG_BINARY), new byte[]{0}, Integer.valueOf(1));
        if (fLastSent.getBoolean(nc))
            throw new AssertionError("EVT_CURSOR_READY=0 did not reset lastSentVisible");
        if (((Boolean) mRenew.invoke(nc, Long.valueOf(5000L))).booleanValue())
            throw new AssertionError("renew succeeded while transport unavailable");
        if (fDesired.getBoolean(nc) || fLastSent.getBoolean(nc))
            throw new AssertionError("failed renew did not clear visibility flags");

        fCur.set(null, null);

        System.out.println("CursorClickTest PASS (DSI press, scheduled release, rapid retap, knobKey gate, instant stockInput hide, "
            + "no DPAD fallback in Cursor mode, D-pad mode stock path, wake-defer/knob-priority guard, "
            + "popup allow/block matrix, stale knobPressConsumed clear, NativeCursorTransport ready/renew, no EAL ring)");
    }
}
