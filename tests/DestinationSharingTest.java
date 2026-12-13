package com.luka.carplay.core;

import com.luka.carplay.bus.CarplayBus;

/**
 * Host unit tests for DestinationSharingModule:
 *   - parses EVT_DESTINATION text payload and shows confirmation prompt (never auto-starts)
 *   - confirm invokes setDestination with verified (longitude, latitude, name) order
 *   - cancel dismisses prompt and does not start guidance
 *   - unavailable popup falls back to showDestinationInMap (map preview, never auto-starts)
 *   - debounces duplicate uid / coordinates inside the 3 s window
 *   - rejects out-of-range or malformed coordinates.
 */
public final class DestinationSharingTest {
    private static int startCalls;
    private static int previewCalls;
    private static int promptCalls;
    private static int dismissCalls;
    private static boolean allowPrompt = true;
    private static String lastLon;
    private static String lastLat;
    private static String lastName;

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    public static void main(String[] args) throws Exception {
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

        /* 5. Invalid coordinates -> dropped. */
        String bad = "@destination\nuid:s:u4\nname:s:Bad\nlat:s:99.0\nlon:s:2.0\n";
        byte[] bb = bad.getBytes("UTF-8");
        mod.onFrame(CarplayBus.EVT_DESTINATION, 0, bb, bb.length);
        check(promptCalls == 3, "invalid coords should not trigger prompt");

        mod.stop();
        System.out.println("DestinationSharingTest: PASS");
    }
}
