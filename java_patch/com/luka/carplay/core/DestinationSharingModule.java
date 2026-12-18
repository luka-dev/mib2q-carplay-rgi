/*
 * DestinationSharingModule -- receives Apple Maps "Share to External Maps"
 * destinations forwarded by hook/destination (CarplayBus EVT_DESTINATION) and
 * presents Audi's native destination confirmation popup (popup 3300001, from
 * de.audi.app.ecall.core.eni.DestinationPopupHandler) before starting native
 * navigation.
 *
 * Stock HMI IDs verified in US_MU1316_lsd.jar, EU_MU1329_lsd.jar,
 * CN_MU1003_lsd.jar, and CN_MU1404_lsd.jar:
 *   Popup:               3300001 (IHMIServiceApp.showPopup / removePopup)
 *   Label name:          3300016
 *   Label line 2:        3300017
 *   Label line 3:        3300019
 *   Button Start Navi:   3300018
 *   Button Cancel:       3300020
 *
 * Stock DestinationPopupHandler installs its DestinationButtonsListener once at
 * startup.  We therefore capture and restore the original ButtonListeners on
 * 3300018 and 3300020 via RgiButtonAccess instead of calling resetListener(),
 * preserving stock eCall / Audi connect destination popups across the session.
 *
 * Navigation is NEVER started without explicit driver confirmation:
 *   - Confirm (button 3300018) -> NaviADBService.setDestination(lon, lat, name)
 *   - Cancel  (button 3300020) -> dismiss popup, restore CarPlay only if it was
 *                                 on screen before the popup opened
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

import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.IHMIServiceApp;
import de.audi.atip.hmi.model.ButtonListener;
import de.audi.atip.hmi.model.ButtonModel;
import de.audi.atip.hmi.model.DefaultButtonListener;
import de.audi.atip.hmi.model.RgiButtonAccess;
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

    /* Serialize NaviADBService calls: stock ADBInterAppService mutates static
     * unsynchronized state (Util.tmpInternalData). */
    private static final Object NAVI_LOCK = new Object();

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
        final int gen;
        final boolean wasCarPlayOnScreen;

        String title() { return name != null && name.length() > 0 ? name : "Apple Maps"; }
        String address() { return lat + ", " + lon; }

        PendingDest(String lon, String lat, String name, int gen, boolean wasCarPlayOnScreen) {
            this.lon = lon;
            this.lat = lat;
            this.name = name;
            this.gen = gen;
            this.wasCarPlayOnScreen = wasCarPlayOnScreen;
        }
    }

    /** Named listener so we never save our own wrapper as the stock eCall listener,
     *  and so any stale invocation after external popup dismissal delegates safely. */
    private final class PopupButtonListener extends DefaultButtonListener {
        final int expectedGen;
        final PendingDest displayed;
        final LabelModelApp title, address, source;

        PopupButtonListener(int gen, PendingDest dest, LabelModelApp title,
                            LabelModelApp address, LabelModelApp source) {
            this.expectedGen = gen;
            this.displayed = dest;
            this.title = title;
            this.address = address;
            this.source = source;
        }

        /* Stock updateDestination reuses both buttons and rewrites the labels
         * without rebinding its listeners. A generation alone cannot detect it. */
        boolean stillDisplayed() {
            if (displayed == null) return true; // listener-only test
            return displayed.title().equals(title.getText())
                && displayed.address().equals(address.getText())
                && "Apple Maps".equals(source.getText());
        }

        public void keyTyped(int modelId, int x, int y) {
            ButtonListener delegate = null;
            synchronized (popupLock) {
                boolean ours;
                boolean readable = true;
                boolean unchanged;
                try { unchanged = stillDisplayed(); }
                catch (Throwable unavailable) { unchanged = false; readable = false; }
                synchronized (stateLock) {
                    // A delayed event must not unbind a newer Apple prompt.
                    if (boundListener != this || (pending != null && pending.gen != expectedGen)) return;
                    ours = running && popupVisible && pending != null && unchanged;
                    if (!ours) {
                        pending = null;
                        if (readable) {
                            if (modelId == BUTTON_START_NAVI) delegate = savedStartListener;
                            if (modelId == BUTTON_CANCEL_NAVI) delegate = savedCancelListener;
                        }
                    }
                }
                if (ours) {
                    if (modelId == BUTTON_START_NAVI) onUserConfirm(expectedGen);
                    else if (modelId == BUTTON_CANCEL_NAVI) onUserCancel(expectedGen);
                    return;
                }
                restoreBoundListenersOnly();
            }
            if (delegate != null) {
                try { delegate.keyTyped(modelId, x, y); }
                catch (Throwable t) { Log.w(TAG, "stock destination handler failed (" + t + ")"); }
            }
        }
    }

    private PopupButtonListener boundListener;
    private final Object stateLock = new Object();
    private final Object popupLock = new Object();
    private volatile boolean running;
    private FrameworkRef activeFw;
    private CarplayBus busOverride;
    private Sink sinkOverride;
    private ConfirmUi uiOverride;

    private PendingDest pending;
    private int popupGen;
    private boolean popupVisible;
    private ButtonModelApp boundStartBtn;
    private ButtonModelApp boundCancelBtn;
    private ButtonListener savedStartListener;
    private ButtonListener savedCancelListener;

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
            popupGen++;
            popupVisible = false;
            boundListener = null;
            boundStartBtn = null;
            boundCancelBtn = null;
            savedStartListener = null;
            savedCancelListener = null;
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
            popupGen++;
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
            popupGen++;
        }
        if (wasRunning) {
            bus().off(CarplayBus.EVT_DESTINATION);
            dismissPopup(false);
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

        if (!isValidCoords(lat, lon)) {
            Log.w(TAG, "ignoring destination with invalid coords");
            return;
        }

        final PendingDest dest;
        final ConfirmUi ui;
        final Sink sink;
        final FrameworkRef fw;
        long now = System.currentTimeMillis();
        synchronized (stateLock) {
            if (!running) return;
            boolean sameUid = uid.length() > 0 && uid.equals(lastUid);
            boolean sameCoords = lat.equals(lastLat) && lon.equals(lastLon);
            if ((sameUid || sameCoords) && (now - lastHandoffMs) < HANDOFF_GAP_MS) {
                Log.i(TAG, "debounced duplicate destination");
                return;
            }
            /* If a previous confirmation popup is already up, preserve its
             * pre-popup CarPlay ownership flag (popup 3300001 temporarily hides CarPlay). */
            boolean onScreen = (popupVisible && pending != null)
                ? pending.wasCarPlayOnScreen
                : ConsoleKeyCarPlay.isCarPlayOnScreen();
            int gen = ++popupGen;
            dest = new PendingDest(lon, lat, name, gen, onScreen);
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
            if (shown) {
                synchronized (stateLock) {
                    if (pending == dest) popupVisible = true;
                }
            } else {
                boolean stillCurrent;
                synchronized (stateLock) {
                    stillCurrent = (running && pending == dest);
                    if (stillCurrent) {
                        pending = null;
                        popupVisible = false;
                    }
                }
                if (stillCurrent && sink != null) {
                    sink.showDestinationInMap(dest.lon, dest.lat, dest.name);
                }
            }
            return;
        }

        /* Show native confirmation popup off the CarplayBus reader thread. */
        Thread t = new Thread(new Runnable() {
            public void run() {
                if (!showNativeConfirmPopup(fw, dest)) {
                    boolean stillCurrent;
                    synchronized (stateLock) {
                        stillCurrent = (running && pending == dest);
                        if (stillCurrent) pending = null;
                    }
                    if (stillCurrent) {
                        dispatchToNavi(fw, dest, false, CarPlaySettingsUi.DEST_SHARING_AUDI_NAV);
                    }
                }
            }
        }, "carplay-dest-prompt");
        t.setDaemon(true);
        t.start();
    }

    /** Called when the driver confirms the current pending destination. */
    void onUserConfirm() {
        int gen;
        synchronized (stateLock) {
            if (pending == null) return;
            gen = pending.gen;
        }
        onUserConfirm(gen);
    }

    void onUserConfirm(int expectedGen) {
        final PendingDest dest;
        final Sink sink;
        final FrameworkRef fw;
        synchronized (stateLock) {
            if (pending == null || pending.gen != expectedGen) return;
            dest = pending;
            pending = null;
            sink = sinkOverride;
            fw = activeFw;
        }
        dismissPopup(true);

        if (sink != null) {
            sink.setDestination(dest.lon, dest.lat, dest.name);
            return;
        }

        final int mode = CarPlaySettingsUi.getDestSharingMode();
        if (mode == CarPlaySettingsUi.DEST_SHARING_STAY_CARPLAY && dest.wasCarPlayOnScreen) {
            /* Start recovering CarPlay video immediately while NaviADBService resolves coords. */
            ConsoleKeyCarPlay.resumeCarPlayScreen();
        }

        Thread t = new Thread(new Runnable() {
            public void run() {
                dispatchToNavi(fw, dest, true, mode);
            }
        }, "carplay-dest-handoff");
        t.setDaemon(true);
        t.start();
    }

    /** Called when the driver cancels the current pending destination. */
    void onUserCancel() {
        int gen;
        synchronized (stateLock) {
            if (pending == null) return;
            gen = pending.gen;
        }
        onUserCancel(gen);
    }

    void onUserCancel(int expectedGen) {
        final PendingDest dest;
        final Sink sink;
        synchronized (stateLock) {
            if (pending == null || pending.gen != expectedGen) return;
            dest = pending;
            pending = null;
            sink = sinkOverride;
        }
        dismissPopup(false);
        if (sink == null && dest.wasCarPlayOnScreen) {
            ConsoleKeyCarPlay.resumeCarPlayScreen();
        }
        Log.i(TAG, "destination handoff cancelled by user");
    }

    /** Read the stock ButtonListener once without overwriting it with our own wrapper. */
    static ButtonListener captureOriginalListener(ButtonModelApp btn, ButtonListener existingSaved) {
        if (!(btn instanceof ButtonModel)) return existingSaved;
        ButtonListener cur = RgiButtonAccess.getListener((ButtonModel) btn);
        if (cur instanceof PopupButtonListener) return existingSaved;
        return cur;
    }

    /** Restore a previously captured ButtonListener if our wrapper is still installed. */
    static void restoreButtonListener(ButtonModelApp btn, ButtonListener saved) {
        if (btn == null) return;
        if (btn instanceof ButtonModel) {
            ButtonListener cur = RgiButtonAccess.getListener((ButtonModel) btn);
            if (!(cur instanceof PopupButtonListener)) return;
        }
        if (saved != null) {
            btn.setButtonListener(saved);
        } else {
            btn.resetListener();
        }
    }

    /** Package-private seam for tests exercising real ButtonModel listener preservation. */
    void bindPopupButtonsForTest(ButtonModelApp startBtn, ButtonModelApp cancelBtn, int gen) {
        synchronized (stateLock) {
            savedStartListener = captureOriginalListener(startBtn, savedStartListener);
            savedCancelListener = captureOriginalListener(cancelBtn, savedCancelListener);
            PopupButtonListener listener = new PopupButtonListener(gen, null, null, null, null);
            boundListener = listener;
            startBtn.setButtonListener(listener);
            cancelBtn.setButtonListener(listener);
            boundStartBtn = startBtn;
            boundCancelBtn = cancelBtn;
            popupVisible = true;
        }
    }

    private void restoreBoundListenersOnly() {
        ButtonModelApp startBtn;
        ButtonModelApp cancelBtn;
        ButtonListener origStart;
        ButtonListener origCancel;
        synchronized (stateLock) {
            startBtn = boundStartBtn;
            cancelBtn = boundCancelBtn;
            origStart = savedStartListener;
            origCancel = savedCancelListener;
            boundListener = null;
            boundStartBtn = null;
            boundCancelBtn = null;
            savedStartListener = null;
            savedCancelListener = null;
            popupVisible = false;
        }
        try { restoreButtonListener(startBtn, origStart); } catch (Throwable ignored) { }
        try { restoreButtonListener(cancelBtn, origCancel); } catch (Throwable ignored) { }
    }

    private boolean showNativeConfirmPopup(FrameworkRef fw, PendingDest dest) {
        synchronized (popupLock) {
            synchronized (stateLock) {
                /* Superseded by a newer destination or stopped before we got here. */
                if (!running || pending != dest) return true;
            }
            if (fw == null || !fw.isReady()) return false;
            IHMIServiceApp hmi = fw.hmiServiceApp();
            if (hmi == null) return false;

            ButtonModelApp startBtn = null;
            ButtonModelApp cancelBtn = null;
            ButtonListener origStart = null;
            ButtonListener origCancel = null;
            boolean listenersBound = false;
            try {
                startBtn = hmi.getButtonModel(BUTTON_START_NAVI);
                cancelBtn = hmi.getButtonModel(BUTTON_CANCEL_NAVI);
                if (startBtn == null || cancelBtn == null) {
                    Log.w(TAG, "destination confirm popup buttons unavailable; falling back to map preview");
                    return false;
                }

                synchronized (stateLock) {
                    if (!running || pending != dest) return true;
                    origStart = captureOriginalListener(startBtn, savedStartListener);
                    origCancel = captureOriginalListener(cancelBtn, savedCancelListener);
                }

                LabelModelApp lName = hmi.getLabelModel(LABEL_DEST_NAME);
                LabelModelApp lLine2 = hmi.getLabelModel(LABEL_DEST_LINE2);
                LabelModelApp lLine3 = hmi.getLabelModel(LABEL_DEST_LINE3);
                if (lName == null || lLine2 == null || lLine3 == null) return false;
                lName.setText(dest.title());
                lLine2.setText(dest.address());
                lLine3.setText("Apple Maps");

                PopupButtonListener listener = new PopupButtonListener(
                    dest.gen, dest, lName, lLine2, lLine3);
                listenersBound = true;
                startBtn.setButtonListener(listener);
                cancelBtn.setButtonListener(listener);

                synchronized (stateLock) {
                    if (!running || pending != dest) {
                        /* Stopped or superseded while setting labels/listeners. */
                        try { restoreButtonListener(startBtn, origStart); } catch (Throwable ignored) { }
                        try { restoreButtonListener(cancelBtn, origCancel); } catch (Throwable ignored) { }
                        return true;
                    }
                    boundListener = listener;
                    savedStartListener = origStart;
                    savedCancelListener = origCancel;
                    boundStartBtn = startBtn;
                    boundCancelBtn = cancelBtn;
                    popupVisible = true;
                }

                hmi.showPopup(POPUP_DESTINATION_CONFIRM);
                Log.i(TAG, "showing native MMI confirmation popup");
                return true;
            } catch (Throwable t) {
                Log.w(TAG, "native confirmation popup failed (" + t + "); falling back to map preview");
                if (listenersBound) {
                    synchronized (stateLock) {
                        boundListener = null;
                        boundStartBtn = null;
                        boundCancelBtn = null;
                        savedStartListener = null;
                        savedCancelListener = null;
                        popupVisible = false;
                    }
                    try { restoreButtonListener(startBtn, origStart); } catch (Throwable ignored) { }
                    try { restoreButtonListener(cancelBtn, origCancel); } catch (Throwable ignored) { }
                }
                return false;
            }
        }
    }

    void dismissPopup(boolean confirmed) {
        synchronized (popupLock) {
            dismissPopupLocked(confirmed);
        }
    }

    private void dismissPopupLocked(boolean confirmed) {
        PopupButtonListener listener;
        ConfirmUi ui;
        FrameworkRef fw;
        ButtonModelApp startBtn;
        ButtonModelApp cancelBtn;
        ButtonListener origStart;
        ButtonListener origCancel;
        boolean wasVisible;
        synchronized (stateLock) {
            ui = uiOverride;
            fw = activeFw;
            startBtn = boundStartBtn;
            cancelBtn = boundCancelBtn;
            origStart = savedStartListener;
            origCancel = savedCancelListener;
            wasVisible = popupVisible;
            listener = boundListener;
            boundListener = null;
            boundStartBtn = null;
            boundCancelBtn = null;
            savedStartListener = null;
            savedCancelListener = null;
            popupVisible = false;
        }
        if (ui != null) {
            try { restoreButtonListener(startBtn, origStart); } catch (Throwable ignored) { }
            try { restoreButtonListener(cancelBtn, origCancel); } catch (Throwable ignored) { }
            if (wasVisible) ui.dismissPrompt();
            return;
        }
        try {
            // A stop must not dismiss a stock prompt that took over the window.
            if (wasVisible && listener != null && listener.stillDisplayed()) {
                try {
                    ButtonModelApp trigger = confirmed ? startBtn : cancelBtn;
                    if (trigger != null) trigger.fireEvent(0);
                } catch (Throwable ignored) { }
                try {
                    IHMIServiceApp hmi = (fw != null) ? fw.hmiServiceApp() : null;
                    if (hmi != null) hmi.removePopup(POPUP_DESTINATION_CONFIRM);
                } catch (Throwable ignored) { }
            }
        } catch (Throwable unavailable) {
            Log.w(TAG, "destination popup unavailable during dismissal");
        } finally {
            try { restoreButtonListener(startBtn, origStart); } catch (Throwable ignored) { }
            try { restoreButtonListener(cancelBtn, origCancel); } catch (Throwable ignored) { }
        }
    }

    private static void dispatchToNavi(FrameworkRef fw, PendingDest dest, boolean startGuidance, int mode) {
        if (fw == null || !fw.isReady()) {
            Log.w(TAG, "cannot hand off destination: FrameworkRef not ready");
            if (startGuidance && mode == CarPlaySettingsUi.DEST_SHARING_STAY_CARPLAY
                    && dest.wasCarPlayOnScreen && !ConsoleKeyCarPlay.isCarPlayOnScreen()) {
                ConsoleKeyCarPlay.resumeCarPlayScreen();
            }
            return;
        }
        FrameworkRef.ServiceHandle handle = null;
        boolean setOk = false;
        try {
            handle = fw.getServiceHandle(NaviADBService.class);
            if (handle == null || !(handle.service() instanceof NaviADBService)) {
                Log.w(TAG, "NaviADBService unavailable; destination dropped");
                return;
            }
            NaviADBService navi = (NaviADBService) handle.service();
            if (startGuidance) {
                Log.i(TAG, "user confirmed; starting MMI Navi guidance");
                /* ADBInterAppService.setDestination expects (longitude, latitude, displayName). */
                synchronized (NAVI_LOCK) {
                    navi.setDestination(dest.lon, dest.lat, dest.name);
                }
                setOk = true;
            } else {
                Log.i(TAG, "showing destination on MMI map (no auto-start)");
                synchronized (NAVI_LOCK) {
                    navi.showDestinationInMap(dest.lon, dest.lat, dest.name);
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "NaviADBService handoff failed: " + t);
        } finally {
            if (handle != null) handle.release();
            if (startGuidance) {
                if (mode == CarPlaySettingsUi.DEST_SHARING_AUDI_NAV) {
                    if (setOk) {
                        IFrameworkAccess fwAccess = fw.framework();
                        boolean switched = ConsoleKeyCarPlay.openStockNav(fwAccess);
                        Log.i(TAG, "switch to Audi Navigation screen: " + switched);
                    } else if (dest.wasCarPlayOnScreen && !ConsoleKeyCarPlay.isCarPlayOnScreen()) {
                        ConsoleKeyCarPlay.resumeCarPlayScreen();
                    }
                } else if (dest.wasCarPlayOnScreen && !ConsoleKeyCarPlay.isCarPlayOnScreen()) {
                    boolean resumed = ConsoleKeyCarPlay.resumeCarPlayScreen();
                    Log.i(TAG, "resumed CarPlay screen after handoff: " + resumed);
                }
            }
        }
    }

    static boolean isValidCoords(String latStr, String lonStr) {
        if (latStr == null || latStr.length() == 0 || lonStr == null || lonStr.length() == 0) return false;
        try {
            double lat = Double.parseDouble(latStr);
            double lon = Double.parseDouble(lonStr);
            if (Double.isNaN(lat) || Double.isInfinite(lat)
                    || Double.isNaN(lon) || Double.isInfinite(lon)) {
                return false;
            }
            if (lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) return false;
            /* Reject exact (0, 0) sentinel consistently with dest_hook.c. */
            if (lat == 0.0 && lon == 0.0) return false;
            return true;
        } catch (NumberFormatException e) {
            return false;
        }
    }
}
