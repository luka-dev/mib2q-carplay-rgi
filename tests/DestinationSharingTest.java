package com.luka.carplay.core;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.input.ConsoleKeyCarPlay;
import de.audi.atip.hmi.model.AbstractModelBank;
import de.audi.atip.hmi.model.ButtonListener;
import de.audi.atip.hmi.model.ButtonModel;
import de.audi.atip.hmi.model.DefaultButtonListener;
import de.audi.atip.hmi.model.RgiButtonAccess;
import de.audi.atip.log.LogChannel;
import de.audi.atip.log.LogChannelFactory;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;

/**
 * Host unit tests for DestinationSharingModule:
 *   - parses EVT_DESTINATION text payload and shows confirmation prompt (never auto-starts)
 *   - confirm invokes setDestination with verified (longitude, latitude, name) order
 *   - cancel dismisses prompt and does not start guidance
 *   - cancel resumes CarPlay ONLY if CarPlay was on screen before the popup opened
 *   - unavailable popup falls back to showDestinationInMap (map preview, never auto-starts)
 *   - debounces duplicate uid / coordinates inside the 3 s window
 *   - rejects out-of-range, malformed, and (0.0, 0.0) coordinates
 *   - stale generation confirm/cancel is ignored; rapid double-share supersedes point A with point B
 *   - preserves and restores stock eCall ButtonListeners on buttons 3300018 & 3300020 (even on
 *     double-share and external-dismissal delegation).
 */
public final class DestinationSharingTest {
    private static int startCalls;
    private static int previewCalls;
    private static int promptCalls;
    private static int dismissCalls;
    private static int resumeCalls;
    private static boolean carPlayOnScreen;
    private static boolean allowPrompt = true;
    private static String lastLon;
    private static String lastLat;
    private static String lastName;

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    public static void main(String[] args) throws Exception {
        ConsoleKeyCarPlay.setUiRequester(new ConsoleKeyCarPlay.UiRequester() {
            public void open(int ui) {
                if (ui == 0) resumeCalls++;
            }
        });
        ConsoleKeyCarPlay.setScreenChecker(new ConsoleKeyCarPlay.ScreenChecker() {
            public boolean isCarPlayOnScreen() {
                return carPlayOnScreen;
            }
        });

        try {
            runFlowTests();
            runCancelScreenOwnershipTests();
            runListenerPreservationTests();
            runStockPopupTest(false, DestinationSharingModule.BUTTON_START_NAVI);
            runStockPopupTest(true, DestinationSharingModule.BUTTON_START_NAVI);
            runStockPopupTest(true, DestinationSharingModule.BUTTON_CANCEL_NAVI);
            runStockPopupTest(true, 0);
        } finally {
            ConsoleKeyCarPlay.setUiRequester(null);
            ConsoleKeyCarPlay.setScreenChecker(null);
        }
        System.out.println("DestinationSharingTest: PASS");
    }

    private static void runFlowTests() throws Exception {
        startCalls = 0; previewCalls = 0; promptCalls = 0; dismissCalls = 0;
        allowPrompt = true;
        DestinationSharingModule mod = new DestinationSharingModule();
        DestinationSharingModule.Sink sink = new DestinationSharingModule.Sink() {
            public void setDestination(String lon, String lat, String name) {
                startCalls++;
                lastLon = lon;
                lastLat = lat;
                lastName = name;
            }
            public void showDestinationInMap(String lon, String lat, String name) {
                previewCalls++;
                lastLon = lon;
                lastLat = lat;
                lastName = name;
            }
        };
        DestinationSharingModule.ConfirmUi ui = new DestinationSharingModule.ConfirmUi() {
            public boolean showPrompt(String name, String lat, String lon) {
                promptCalls++;
                return allowPrompt;
            }
            public void dismissPrompt() {
                dismissCalls++;
            }
        };

        mod.attachForTest(CarplayBus.getInstance(), sink, ui);

        /* 1. Valid payload -> shows confirmation prompt, does NOT auto-start guidance. */
        String p1 = "@destination\nuid:s:u1\nname:s:Tour Eiffel\nlat:s:48.8583700\nlon:s:2.2944810\n";
        byte[] b1 = p1.getBytes("UTF-8");
        mod.onFrame(CarplayBus.EVT_DESTINATION, 0, b1, b1.length);
        check(promptCalls == 1, "expected 1 prompt, got " + promptCalls);
        check(startCalls == 0, "must not auto-start before confirmation");

        /* User confirms -> (lon, lat, name) argument order verified. */
        mod.onUserConfirm();
        check(startCalls == 1, "expected 1 start call after confirm, got " + startCalls);
        check(dismissCalls == 1, "expected prompt dismiss after confirm");
        check("2.2944810".equals(lastLon), "lon mismatch: " + lastLon);
        check("48.8583700".equals(lastLat), "lat mismatch: " + lastLat);
        check("Tour Eiffel".equals(lastName), "name mismatch: " + lastName);

        /* 2. Immediate duplicate with same uid -> debounced. */
        mod.onFrame(CarplayBus.EVT_DESTINATION, 0, b1, b1.length);
        check(promptCalls == 1, "duplicate should be debounced, got " + promptCalls);

        /* 3. New destination -> user cancels -> guidance is NOT started. */
        String p2 = "@destination\nuid:s:u2\nname:s:Audi Forum\nlat:s:48.7819000\nlon:s:11.4161000\n";
        byte[] b2 = p2.getBytes("UTF-8");
        mod.onFrame(CarplayBus.EVT_DESTINATION, 0, b2, b2.length);
        check(promptCalls == 2, "expected 2 prompts, got " + promptCalls);
        mod.onUserCancel();
        check(startCalls == 1, "cancel must not start guidance");
        check(dismissCalls == 2, "expected prompt dismiss after cancel");

        /* 4. If popup is unavailable -> falls back to map preview (never auto-starts). */
        allowPrompt = false;
        String p3 = "@destination\nuid:s:u3\nname:s:Munich\nlat:s:48.1351250\nlon:s:11.5819810\n";
        byte[] b3 = p3.getBytes("UTF-8");
        mod.onFrame(CarplayBus.EVT_DESTINATION, 0, b3, b3.length);
        check(previewCalls == 1, "expected 1 map preview fallback, got " + previewCalls);
        check(startCalls == 1, "fallback must not auto-start guidance");
        check("11.5819810".equals(lastLon), "preview lon mismatch: " + lastLon);
        check("48.1351250".equals(lastLat), "preview lat mismatch: " + lastLat);
        allowPrompt = true;

        /* 5. Out-of-range and (0.0, 0.0) sentinel coordinates -> dropped. */
        String badRange = "@destination\nuid:s:u4\nname:s:Bad\nlat:s:99.0\nlon:s:2.0\n";
        byte[] bbr = badRange.getBytes("UTF-8");
        mod.onFrame(CarplayBus.EVT_DESTINATION, 0, bbr, bbr.length);
        check(promptCalls == 3, "invalid range should not trigger prompt");

        String badZero = "@destination\nuid:s:u5\nname:s:NullIsland\nlat:s:0.0\nlon:s:0.0\n";
        byte[] bbz = badZero.getBytes("UTF-8");
        mod.onFrame(CarplayBus.EVT_DESTINATION, 0, bbz, bbz.length);
        check(promptCalls == 3, "(0.0, 0.0) should be rejected");

        /* 6. Rapid double-share supersedes point A; stale generation confirm ignored. */
        String pA = "@destination\nuid:s:u6a\nname:s:Point A\nlat:s:48.1000000\nlon:s:11.1000000\n";
        String pB = "@destination\nuid:s:u6b\nname:s:Point B\nlat:s:48.2000000\nlon:s:11.2000000\n";
        byte[] ba = pA.getBytes("UTF-8");
        byte[] bb = pB.getBytes("UTF-8");
        mod.onFrame(CarplayBus.EVT_DESTINATION, 0, ba, ba.length);
        mod.onFrame(CarplayBus.EVT_DESTINATION, 0, bb, bb.length);
        mod.onUserConfirm(-999); /* stale generation -> must be ignored */
        check(startCalls == 1, "stale generation confirm must be ignored");
        mod.onUserConfirm();
        check(startCalls == 2 && "Point B".equals(lastName), "confirm must dispatch latest destination B");

        mod.stop();
    }

    private static void runCancelScreenOwnershipTests() throws Exception {
        resumeCalls = 0;
        DestinationSharingModule mod = new DestinationSharingModule();
        DestinationSharingModule.ConfirmUi ui = new DestinationSharingModule.ConfirmUi() {
            public boolean showPrompt(String name, String lat, String lon) { return true; }
            public void dismissPrompt() { }
        };
        /* sink=null exercises production onUserCancel screen-restore logic. */
        mod.attachForTest(CarplayBus.getInstance(), null, ui);

        /* CarPlay NOT on screen (e.g. driver in Radio/Media) -> Cancel must NOT yank to CarPlay. */
        carPlayOnScreen = false;
        String p1 = "@destination\nuid:s:c1\nname:s:Home\nlat:s:48.8500000\nlon:s:2.3500000\n";
        byte[] b1 = p1.getBytes("UTF-8");
        mod.onFrame(CarplayBus.EVT_DESTINATION, 0, b1, b1.length);
        mod.onUserCancel();
        check(resumeCalls == 0, "cancel when CarPlay not on screen must not resume CarPlay, got " + resumeCalls);

        /* CarPlay WAS on screen -> Cancel MUST resume CarPlay (even if popup hid it). */
        carPlayOnScreen = true;
        String p2 = "@destination\nuid:s:c2\nname:s:Work\nlat:s:48.8600000\nlon:s:2.3600000\n";
        byte[] b2 = p2.getBytes("UTF-8");
        mod.onFrame(CarplayBus.EVT_DESTINATION, 0, b2, b2.length);
        carPlayOnScreen = false; /* native popup 3300001 temporarily hid CarPlay */
        mod.onUserCancel();
        check(resumeCalls == 1, "cancel when CarPlay was on screen must resume CarPlay, got " + resumeCalls);

        /* Rapid double-share while popup already covers CarPlay preserves original wasCarPlayOnScreen=true. */
        carPlayOnScreen = true;
        String p3 = "@destination\nuid:s:c3\nname:s:First\nlat:s:48.8700000\nlon:s:2.3700000\n";
        String p4 = "@destination\nuid:s:c4\nname:s:Second\nlat:s:48.8800000\nlon:s:2.3800000\n";
        byte[] b3 = p3.getBytes("UTF-8");
        byte[] b4 = p4.getBytes("UTF-8");
        mod.onFrame(CarplayBus.EVT_DESTINATION, 0, b3, b3.length);
        carPlayOnScreen = false; /* first popup now covering CarPlay */
        mod.onFrame(CarplayBus.EVT_DESTINATION, 0, b4, b4.length);
        mod.onUserCancel();
        check(resumeCalls == 2, "double-share cancel must still resume CarPlay, got " + resumeCalls);

        mod.stop();
    }

    private static void runListenerPreservationTests() throws Exception {
        final LogChannel dummyLog = new LogChannel() {
            public void log(int a, String b, Object c, Object d, Object e, Object f, long g, long h, long i, int j, Throwable k) {}
            public void log(int a, int b, Object c, Object d, Object e, Object f, long g, long h, long i, int j, Throwable k) {}
        };
        AbstractModelBank.initLogging((LogChannelFactory) Proxy.newProxyInstance(
            LogChannelFactory.class.getClassLoader(),
            new Class[]{LogChannelFactory.class},
            new InvocationHandler() {
                public Object invoke(Object o, Method m, Object[] a) { return dummyLog; }
            }));

        final int[] stockStartClicks = new int[]{0};
        final int[] stockCancelClicks = new int[]{0};

        ButtonModel startBtn = new ButtonModel(DestinationSharingModule.BUTTON_START_NAVI);
        ButtonModel cancelBtn = new ButtonModel(DestinationSharingModule.BUTTON_CANCEL_NAVI);
        ButtonListener stockStart = new DefaultButtonListener() {
            public void keyTyped(int id, int x, int y) { stockStartClicks[0]++; }
        };
        ButtonListener stockCancel = new DefaultButtonListener() {
            public void keyTyped(int id, int x, int y) { stockCancelClicks[0]++; }
        };
        startBtn.setButtonListener(stockStart);
        cancelBtn.setButtonListener(stockCancel);

        DestinationSharingModule mod = new DestinationSharingModule();
        DestinationSharingModule.ConfirmUi ui = new DestinationSharingModule.ConfirmUi() {
            public boolean showPrompt(String name, String lat, String lon) { return true; }
            public void dismissPrompt() { }
        };
        mod.attachForTest(CarplayBus.getInstance(), null, ui);

        /* Bind twice (simulating rapid double-share) — must NEVER overwrite saved stock listener with our own! */
        mod.bindPopupButtonsForTest(startBtn, cancelBtn, 1);
        mod.bindPopupButtonsForTest(startBtn, cancelBtn, 2);
        check(RgiButtonAccess.getListener(startBtn) != stockStart, "wrapper should be installed");

        /* Dismissing restores the exact stock eCall listeners (not DUMMY_LISTENER). */
        mod.dismissPopup(false);
        check(RgiButtonAccess.getListener(startBtn) == stockStart, "stock start listener must be restored");
        check(RgiButtonAccess.getListener(cancelBtn) == stockCancel, "stock cancel listener must be restored");

        /* Verify stock eCall listeners still fire normally after dismissal. */
        RgiButtonAccess.getListener(startBtn).keyTyped(DestinationSharingModule.BUTTON_START_NAVI, 0, 0);
        RgiButtonAccess.getListener(cancelBtn).keyTyped(DestinationSharingModule.BUTTON_CANCEL_NAVI, 0, 0);
        check(stockStartClicks[0] == 1 && stockCancelClicks[0] == 1, "restored stock listeners must work");

        /* External popup close / stale listener click delegates safely back to stock eCall listener & restores it. */
        mod.bindPopupButtonsForTest(startBtn, cancelBtn, 99); /* pending is null -> stale */
        RgiButtonAccess.getListener(startBtn).keyTyped(DestinationSharingModule.BUTTON_START_NAVI, 0, 0);
        check(stockStartClicks[0] == 2, "stale wrapper click must delegate to stock eCall listener");
        check(RgiButtonAccess.getListener(startBtn) == stockStart, "stale click must restore stock start listener");
        check(RgiButtonAccess.getListener(cancelBtn) == stockCancel, "stale click must restore stock cancel listener");

        mod.stop();
    }

    private static void runStockPopupTest(boolean replace, int click) throws Exception {
        int start = DestinationSharingModule.BUTTON_START_NAVI;
        int cancel = DestinationSharingModule.BUTTON_CANCEL_NAVI;
        de.audi.app.ecall.core.eni.StockPopup stock = new de.audi.app.ecall.core.eni.StockPopup();
        ButtonModel startBtn = new ButtonModel(start);
        ButtonModel cancelBtn = new ButtonModel(cancel);
        stock.buttons.put(start, startBtn);
        stock.buttons.put(cancel, cancelBtn);
        stock.init(DestinationSharingModule.POPUP_DESTINATION_CONFIRM);
        final int[] forwarded = {0};
        ButtonListener listener = new DefaultButtonListener() {
            public void keyTyped(int id, int x, int y) { forwarded[0] = id; }
        };
        startBtn.setButtonListener(listener);
        cancelBtn.setButtonListener(listener);
        DestinationSharingModule mod = new DestinationSharingModule();
        mod.attachForTest(null, new DestinationSharingModule.Sink() {
            public void setDestination(String lon, String lat, String name) { lastName = name; }
            public void showDestinationInMap(String lon, String lat, String name) { throw new AssertionError(); }
        }, null);
        check(mod.start(new FrameworkRef(stock.mock(de.audi.app.terminalmode.IContext.class))), "start");
        lastName = null;
        byte[] data = "@destination\nuid:s:u1\nname:s:Tour Eiffel\nlat:s:48.8583700\nlon:s:2.2944810\n".getBytes("UTF-8");
        mod.onFrame(CarplayBus.EVT_DESTINATION, 0, data, data.length);
        check(stock.shown.await(5, java.util.concurrent.TimeUnit.SECONDS), "missing prompt");
        int label = DestinationSharingModule.LABEL_DEST_NAME;
        check("Tour Eiffel".equals(stock.labels.get(label).getText()), "initial popup");
        if (replace) {
            stock.update("Audi destination B");
            check("Audi destination B".equals(stock.labels.get(label).getText()), "stock update");
        }
        int before = stock.removals;
        if (click != 0) RgiButtonAccess.getListener(stock.buttons.get(click)).keyTyped(click, 0, 0);
        mod.stop();
        check(replace ? lastName == null : "Tour Eiffel".equals(lastName), "wrong destination");
        check(forwarded[0] == (replace ? click : 0), "wrong stock button event");
        check(!replace || stock.removals == before, "dismissed stock popup");
        check(RgiButtonAccess.getListener(startBtn) == listener, "restore start");
        check(RgiButtonAccess.getListener(cancelBtn) == listener, "restore cancel");
    }
}
