/*
 * DestinationSharingModule -- receives Apple Maps "Share to External Maps"
 * destinations forwarded by hook/destination (CarplayBus EVT_DESTINATION) and
 * presents Audi's native destination confirmation popup (popup 3300001, from
 * de.audi.app.ecall.core.eni.DestinationPopupHandler) before starting native
 * navigation.
 *
 * Stock HMI IDs verified in EU_MU1329_lsd.jar and CN_MU1404_lsd.jar:
 *   Popup:               3300001 (IHMIServiceApp.showPopup / removePopup)
 *   Label name:          3300016
 *   Label line 2:        3300017
 *   Label line 3:        3300019
 *   Button Start Navi:   3300018
 *   Button Cancel:       3300020
 *
 * Navigation is NEVER started without explicit driver confirmation:
 *   - Confirm (button 3300018) -> NaviADBService.setDestination(lon, lat, name)
 *   - Cancel  (button 3300020) -> dismiss popup, do nothing
 *   - If popup 3300001 is unavailable on a unit -> fallback to
 *     NaviADBService.showDestinationInMap(lon, lat, name), which previews the
 *     pin on the MMI map without auto-starting guidance.
 *
 * Java 1.4 / Foundation 1.1 (no generics/autoboxing/enhanced-for).
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.core;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.framework.Log;
import com.luka.carplay.input.ConsoleKeyCarPlay;

import de.audi.atip.hmi.IHMIServiceApp;
import de.audi.atip.hmi.model.DefaultButtonListener;
import de.audi.atip.hmi.modelaccess.ButtonModelApp;
import de.audi.atip.hmi.modelaccess.LabelModelApp;
import de.audi.atip.interapp.NaviADBService;

public final class DestinationSharingModule implements Module, CarplayBus.Listener {
    private static final String TAG = "DestShare";
    private static final long HANDOFF_GAP_MS = 3000L;

    /* Stock Audi MMI destination confirmation popup (EcallApplicationEvo / DestinationPopupHandler). */
    static final int POPUP_DESTINATION_CONFIRM = 3300001;
    static final int LABEL_DEST_NAME           = 3300016;
    static final int LABEL_DEST_LINE2          = 3300017;
    static final int BUTTON_START_NAVI         = 3300018;
    static final int LABEL_DEST_LINE3          = 3300019;
    static final int BUTTON_CANCEL_NAVI        = 3300020;

    /** Seam for host unit tests without OSGi/NaviADBService. */
    interface Sink {
        void setDestination(String lon, String lat, String name);
        void showDestinationInMap(String lon, String lat, String name);
    }

    /** Seam for host unit tests without IHMIServiceApp. */
    interface ConfirmUi {
        boolean showPrompt(String name, String lat, String lon);
        void dismissPrompt();
    }

    private static final class PendingDest {
        final String lon;
        final String lat;
        final String name;
        PendingDest(String lon, String lat, String name) {
            this.lon = lon;
            this.lat = lat;
            this.name = name;
        }
    }

    private final Object stateLock = new Object();
    private volatile boolean running;
    private FrameworkRef activeFw;
    private CarplayBus busOverride;
    private Sink sinkOverride;
    private ConfirmUi uiOverride;

    private PendingDest pending;
    private boolean popupVisible;
    private ButtonModelApp boundStartBtn;
    private ButtonModelApp boundCancelBtn;

    private String lastUid = "";
    private String lastLat = "";
    private String lastLon = "";
    private long lastHandoffMs = 0L;

    public String name() { return "destination-sharing"; }

    void attachForTest(CarplayBus bus, Sink sink, ConfirmUi ui) {
        synchronized (stateLock) {
            busOverride = bus;
            sinkOverride = sink;
            uiOverride = ui;
            pending = null;
            popupVisible = false;
            lastUid = "";
            lastLat = "";
            lastLon = "";
            lastHandoffMs = 0L;
            running = (bus != null);
        }
        if (bus != null) {
            bus.on(CarplayBus.EVT_DESTINATION, this);
        }
    }

    private CarplayBus bus() {
        CarplayBus b = busOverride;
        return b != null ? b : CarplayBus.getInstance();
    }

    public boolean start(FrameworkRef fw) {
        synchronized (stateLock) {
            if (running) return true;
            if (fw == null || !fw.isReady()) return false;
            activeFw = fw;
            running = true;
            pending = null;
            popupVisible = false;
            lastUid = "";
            lastLat = "";
            lastLon = "";
            lastHandoffMs = 0L;
        }
        bus().on(CarplayBus.EVT_DESTINATION, this);
        Log.i(TAG, "listening for CarPlay destination handoffs (confirmation required)");
        return true;
    }

    public void stop() {
        boolean wasRunning;
        synchronized (stateLock) {
            wasRunning = running;
            running = false;
            pending = null;
        }
        if (wasRunning) {
            bus().off(CarplayBus.EVT_DESTINATION);
            dismissPopup();
        }
        synchronized (stateLock) {
            activeFw = null;
        }
    }

    public void onFrame(int type, int flags, byte[] payload, int len) {
        if (type != CarplayBus.EVT_DESTINATION || payload == null || len <= 0) return;
        if ((flags & CarplayBus.FLAG_BINARY) != 0) return;
        if (!running) return;

        String text;
        try {
            text = new String(payload, 0, len, "UTF-8");
        } catch (Throwable t) {
            text = new String(payload, 0, len);
        }
        handlePayload(text);
    }

    void handlePayload(String text) {
        String uid = "";
        String name = "";
        String lat = "";
        String lon = "";

        int pos = 0;
        int n = text.length();
        while (pos < n) {
            int nl = text.indexOf('\n', pos);
            int end = (nl >= 0) ? nl : n;
            String line = text.substring(pos, end);
            pos = (nl >= 0) ? (nl + 1) : n;

            if (line.length() == 0 || line.charAt(0) == '@') continue;
            int c1 = line.indexOf(':');
            if (c1 <= 0) continue;
            int c2 = line.indexOf(':', c1 + 1);
            if (c2 <= c1) continue;

            String key = line.substring(0, c1);
            String val = line.substring(c2 + 1);
            if ("uid".equals(key))       uid = val;
            else if ("name".equals(key)) name = val;
            else if ("lat".equals(key))  lat = val;
            else if ("lon".equals(key))  lon = val;
        }

        if (!isValidCoord(lat, -90.0, 90.0) || !isValidCoord(lon, -180.0, 180.0)) {
            Log.w(TAG, "ignoring destination with invalid coords lat=" + lat + " lon=" + lon);
            return;
        }

        final PendingDest dest = new PendingDest(lon, lat, name);
        final ConfirmUi ui;
        final Sink sink;
        final FrameworkRef fw;
        long now = System.currentTimeMillis();
        synchronized (stateLock) {
            if (!running) return;
            boolean sameUid = uid.length() > 0 && uid.equals(lastUid);
            boolean sameCoords = lat.equals(lastLat) && lon.equals(lastLon);
            if ((sameUid || sameCoords) && (now - lastHandoffMs) < HANDOFF_GAP_MS) {
                Log.i(TAG, "debounced duplicate destination uid=" + uid);
                return;
            }
            lastUid = uid;
            lastLat = lat;
            lastLon = lon;
            lastHandoffMs = now;
            pending = dest;
            ui = uiOverride;
            sink = sinkOverride;
            fw = activeFw;
        }

        if (ui != null) {
            boolean shown = ui.showPrompt(dest.name, dest.lat, dest.lon);
            if (!shown) {
                synchronized (stateLock) { pending = null; }
                if (sink != null) {
                    sink.showDestinationInMap(dest.lon, dest.lat, dest.name);
                }
            }
            return;
        }

        /* Show native confirmation popup off the CarplayBus reader thread. */
        Thread t = new Thread(new Runnable() {
            public void run() {
                if (!showNativeConfirmPopup(fw, dest)) {
                    synchronized (stateLock) {
                        if (pending == dest) pending = null;
                    }
                    dispatchToNavi(fw, dest, false);
                }
            }
        }, "carplay-dest-prompt");
        t.setDaemon(true);
        t.start();
    }

    /** Called when the driver confirms the destination in the popup. */
    void onUserConfirm() {
        final PendingDest dest;
        final Sink sink;
        final FrameworkRef fw;
        synchronized (stateLock) {
            dest = pending;
            pending = null;
            sink = sinkOverride;
            fw = activeFw;
        }
        dismissPopup();
        if (dest == null) return;

        if (sink != null) {
            sink.setDestination(dest.lon, dest.lat, dest.name);
            return;
        }

        Thread t = new Thread(new Runnable() {
            public void run() {
                dispatchToNavi(fw, dest, true);
            }
        }, "carplay-dest-handoff");
        t.setDaemon(true);
        t.start();
    }

    /** Called when the driver cancels the destination in the popup. */
    void onUserCancel() {
        final Sink sink;
        synchronized (stateLock) {
            pending = null;
            sink = sinkOverride;
        }
        dismissPopup();
        if (sink == null) {
            ConsoleKeyCarPlay.resumeCarPlayScreen();
        }
        Log.i(TAG, "destination handoff cancelled by user");
    }

    private boolean showNativeConfirmPopup(FrameworkRef fw, PendingDest dest) {
        if (fw == null || !fw.isReady()) return false;
        IHMIServiceApp hmi = fw.hmiServiceApp();
        if (hmi == null) return false;
        try {
            ButtonModelApp startBtn = hmi.getButtonModel(BUTTON_START_NAVI);
            ButtonModelApp cancelBtn = hmi.getButtonModel(BUTTON_CANCEL_NAVI);
            if (startBtn == null || cancelBtn == null) {
                Log.w(TAG, "destination confirm popup buttons unavailable; falling back to map preview");
                return false;
            }

            LabelModelApp lName = hmi.getLabelModel(LABEL_DEST_NAME);
            LabelModelApp lLine2 = hmi.getLabelModel(LABEL_DEST_LINE2);
            LabelModelApp lLine3 = hmi.getLabelModel(LABEL_DEST_LINE3);
            String title = (dest.name != null && dest.name.length() > 0) ? dest.name : "Apple Maps";
            if (lName != null)  lName.setText(title);
            if (lLine2 != null) lLine2.setText(dest.lat + ", " + dest.lon);
            if (lLine3 != null) lLine3.setText("Apple Maps");

            DefaultButtonListener listener = new DefaultButtonListener() {
                public void keyTyped(int modelId, int x, int y) {
                    if (modelId == BUTTON_START_NAVI) {
                        onUserConfirm();
                    } else if (modelId == BUTTON_CANCEL_NAVI) {
                        onUserCancel();
                    }
                }
            };
            startBtn.setButtonListener(listener);
            cancelBtn.setButtonListener(listener);

            synchronized (stateLock) {
                boundStartBtn = startBtn;
                boundCancelBtn = cancelBtn;
                popupVisible = true;
            }
            hmi.showPopup(POPUP_DESTINATION_CONFIRM);
            Log.i(TAG, "showing native MMI confirmation popup for '" + title + "'");
            return true;
        } catch (Throwable t) {
            Log.w(TAG, "native confirmation popup failed (" + t + "); falling back to map preview");
            return false;
        }
    }

    private void dismissPopup() {
        ConfirmUi ui;
        FrameworkRef fw;
        ButtonModelApp startBtn;
        ButtonModelApp cancelBtn;
        boolean wasVisible;
        synchronized (stateLock) {
            ui = uiOverride;
            fw = activeFw;
            startBtn = boundStartBtn;
            cancelBtn = boundCancelBtn;
            wasVisible = popupVisible;
            boundStartBtn = null;
            boundCancelBtn = null;
            popupVisible = false;
        }
        if (ui != null) {
            ui.dismissPrompt();
            return;
        }
        if (!wasVisible) return;
        try {
            if (cancelBtn != null) cancelBtn.fireEvent(0);
        } catch (Throwable t) { /* ignore */ }
        try {
            if (startBtn != null) startBtn.resetListener();
            if (cancelBtn != null) cancelBtn.resetListener();
        } catch (Throwable t) { /* ignore */ }
        try {
            IHMIServiceApp hmi = (fw != null) ? fw.hmiServiceApp() : null;
            if (hmi != null) hmi.removePopup(POPUP_DESTINATION_CONFIRM);
        } catch (Throwable t) { /* ignore */ }
    }

    private static void dispatchToNavi(FrameworkRef fw, PendingDest dest, boolean startGuidance) {
        if (fw == null || !fw.isReady()) {
            Log.w(TAG, "cannot hand off destination: FrameworkRef not ready");
            return;
        }
        FrameworkRef.ServiceHandle handle = null;
        try {
            handle = fw.getServiceHandle(NaviADBService.class);
            if (handle == null || !(handle.service() instanceof NaviADBService)) {
                Log.w(TAG, "NaviADBService unavailable; destination dropped");
                return;
            }
            NaviADBService navi = (NaviADBService) handle.service();
            if (startGuidance) {
                Log.i(TAG, "user confirmed; starting MMI Navi guidance: name='" + dest.name
                    + "' lat=" + dest.lat + " lon=" + dest.lon);
                /* ADBInterAppService.setDestination expects (longitude, latitude, displayName). */
                navi.setDestination(dest.lon, dest.lat, dest.name);
                if (CarPlaySettingsUi.getDestSharingMode() == CarPlaySettingsUi.DEST_SHARING_AUDI_NAV) {
                    boolean switched = ConsoleKeyCarPlay.openStockNav();
                    Log.i(TAG, "switch to Audi Navigation screen: " + switched);
                } else {
                    boolean resumed = ConsoleKeyCarPlay.resumeCarPlayScreen();
                    Log.i(TAG, "resumed CarPlay screen after popup: " + resumed);
                }
            } else {
                Log.i(TAG, "showing destination on MMI map (no auto-start): name='" + dest.name
                    + "' lat=" + dest.lat + " lon=" + dest.lon);
                navi.showDestinationInMap(dest.lon, dest.lat, dest.name);
            }
        } catch (Throwable t) {
            Log.w(TAG, "NaviADBService handoff failed: " + t);
        } finally {
            if (handle != null) handle.release();
        }
    }

    private static boolean isValidCoord(String s, double min, double max) {
        if (s == null || s.length() == 0) return false;
        try {
            double v = Double.parseDouble(s);
            if (Double.isNaN(v) || Double.isInfinite(v)) return false;
            return v >= min && v <= max;
        } catch (NumberFormatException e) {
            return false;
        }
    }
}
