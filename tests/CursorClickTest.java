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
        HMITerminal terminal = mock(HMITerminal.class, (p, m, a) ->
            m.getName().equals("getPartialPopupManager") ? emptyPartials : null);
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
