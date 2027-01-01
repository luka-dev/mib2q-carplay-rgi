/*
 * ConsoleKeyCarPlay - per-key mapping of the console hard keys to CarPlay screens.
 *
 * While CarPlay is connected, a short press of MENU, BACK, NAV/MAP, MEDIA, TEL or RADIO does
 * the action chosen for that key in CarPlay settings -> Controls:
 *   Off          the key keeps its standard function
 *   CarPlay Home the CarPlay home screen (HID AC Home, DSICarplay BUTTON_HOME 2)
 *   Maps         maps:         the app that is navigating, else the default navigation app
 *   Media App    media:        rewritten by libcarplay_hook.so (media_nav_hook) from the active
 *                              iAP2 0x5001 PlaybackAppBundleID to that player's URL scheme /
 *                              Universal Link, falling back to nowplaying: when unknown or idle
 *   Now Playing  nowplaying:   the Now Playing screen of the active audio player
 *   Phone        mobilephone:  the in-call screen during a call, else Phone
 * music: (always Apple Music, whatever is playing) is never sent.  The phone handles the URLs
 * (iOS DashBoard -[DBDashboard _handleSessionURL:]) through DSICarplay requestUI2 and the stock
 * SWITCH_TO_TERMINAL_MODE flip that CarPlayDisclaimerSkip already uses for the TEL key.  Stock
 * dio_manager turns requestUI(2..5) into mobilephone: / maps: / music: / nowplaying: and has no
 * URL for UI_HOME 1, so Home is the HID button: dio_manager sends AC Home for button 2 while
 * CarPlay owns the screen (dio_manager.json "acHome": true on P5087 and CN P1404).
 *
 * Keys.  MENU 115, NAV 116, MEDIA 114, TEL 118 and RADIO 119 are system button models: the
 * keyboard stack (VirtualButtonHandler) calls keyPressed and keyTyped on the physical press and
 * keyReleased on the release, never keyLongTyped, and the stock listener (AbstractAppManagerCore)
 * acts in keyTyped.  The stock listener is wrapped on CarPlay connect and restored on
 * disconnect, so with CarPlay off the keys behave as standard.  BACK is no button model: on
 * the CarPlay screen it reaches CarplayDSILifecycleController.updateKey, which calls backKey().
 * So a BACK mapping applies on the CarPlay screen only, and "Off" there is CarPlay's Back.
 *
 * "Hold Key for Car Function" (default on): the action waits for the release; a key held for
 * HOLD_MS or longer does its standard function instead.  With it off the action fires on the
 * press, as it did before the per-key settings.
 *
 * While CarPlay is starting, MEDIA and RADIO act on the press even with the hold option on.  Their
 * standard functions take audio focus, and the main unit then takes main audio from the iPhone,
 * which pauses the music.  A tap must not end there because the busy HMI delivered its release
 * late (it would count as a hold) or because the device state bounced.  While the MMI itself is
 * starting, StartupKeyFilter keeps such a tap from the stock code that acts before any listener.
 * Java 1.4 / Foundation 1.1.
 */
package com.luka.carplay.input;

import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.core.CarPlayAutoPlay;
import com.luka.carplay.framework.Log;
import com.luka.carplay.telephony.CarPlayDisclaimerSkip;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.model.ButtonListener;
import de.audi.atip.hmi.model.ButtonModel;
import de.audi.atip.hmi.model.RgiButtonAccess;
import java.util.Timer;
import java.util.TimerTask;

public final class ConsoleKeyCarPlay {

    private static final String TAG = "ConsoleKey";

    public static final int KEY_MENU = 0, KEY_BACK = 1, KEY_NAV = 2, KEY_MEDIA = 3, KEY_TEL = 4,
                            KEY_RADIO = 5, KEY_COUNT = 6;
    public static final int ACTION_OFF = 0, ACTION_HOME = 1, ACTION_MAPS = 2, ACTION_MEDIA = 3,
                            ACTION_NOWPLAYING = 4, ACTION_PHONE = 5, ACTION_COUNT = 6;
    /** A key held this long does its standard function (with the hold option on). */
    public static final long HOLD_MS = 600L;

    /** Not a phone URL: the requester turns it into the HID home button. */
    public static final String URL_HOME = "home:";
    private static final String[] ACTION_URL = { null, URL_HOME, "maps:", "media:", "nowplaying:", "mobilephone:" };
    // DSICarplay UI ids: HOME 1, PHONE 2, NAVIGATION 3, MEDIA_NOWPLAYING 5.  MEDIA 4 is music:, unused.
    private static final int[] ACTION_UI = { 0, 1, 3, 5, 5, 2 };

    /** System button models (ICoreSystemModelBank HK_*_VIRTUAL_BUTTON); BACK has none. */
    private static final int[] MODEL = { 115, 0, 116, 114, 118, 119 };
    private static final String[] NAME = { "MENU", "BACK", "NAV", "MEDIA", "TEL", "RADIO" };
    private static final int[] DEFAULT_ACTION = {
        ACTION_OFF, ACTION_OFF, ACTION_MAPS, ACTION_MEDIA, ACTION_PHONE, ACTION_NOWPLAYING };

    /** What a key event leads to. */
    public static final int DO_STOCK = 0, DO_ACTION = 1, DO_WAIT = 2;

    /** Supplied by CarplayDSILifecycleController; forwards to DSICarplay.requestUI. */
    public interface UiRequester { void open(int ui); }
    private static volatile UiRequester requester;

    /** Optional, preferred over UiRequester: forwards the URL to DSICarplay.requestUI2 and can
     *  hold it until CarPlay owns the screen.  URL_HOME is the HID home button instead. */
    public interface UrlRequester { void open(String url); }
    private static volatile UrlRequester urlRequester;

    /** Reports whether CarPlay currently owns the HMI screen (MENU only remaps there). */
    public interface ScreenChecker { boolean isCarPlayOnScreen(); }
    private static volatile ScreenChecker screenChecker;

    /** Resets cached screen ownership / pending URL on session disconnect even if DSICarplay stays registered. */
    public interface ScreenResetter { void reset(); }
    private static volatile ScreenResetter screenResetter;

    private static final Object LOCK = new Object();
    private static final Wrapper[] installed = new Wrapper[KEY_COUNT];
    private static Timer holdTimer;
    private static StartupKeyFilter startupFilter;
    /** A key held during MMI startup arrives as a tap; its next keyTyped this soon is the car's. */
    private static final long HELD_IN_STARTUP_MS = 5000L;
    /** Own lock: StartupKeyFilter gets here with the HMI event queue locked, LOCK may post to it. */
    private static final long[] heldInStartupMs = new long[KEY_COUNT];

    private ConsoleKeyCarPlay() {}

    public static void setUiRequester(UiRequester r) { requester = r; }
    public static void setUrlRequester(UrlRequester r) { urlRequester = r; }
    public static void setScreenChecker(ScreenChecker c) { screenChecker = c; }
    public static void setScreenResetter(ScreenResetter r) { screenResetter = r; }

    public static void resetScreenOwnership() {
        ScreenResetter r = screenResetter;
        if (r != null) r.reset();
    }

    private static TimerTask scheduleHoldLocked(Wrapper wrapper, int seq, long delayMs) {
        try {
            if (holdTimer == null) holdTimer = new Timer(true);
            TimerTask task = wrapper.newHoldTask(seq);
            holdTimer.schedule(task, delayMs);
            return task;
        } catch (Throwable e) {
            try { if (holdTimer != null) holdTimer.cancel(); } catch (Throwable ignored) {}
            holdTimer = null;
            try {
                holdTimer = new Timer(true);
                TimerTask retryTask = wrapper.newHoldTask(seq);
                holdTimer.schedule(retryTask, delayMs);
                return retryTask;
            } catch (Throwable e2) {
                try { if (holdTimer != null) holdTimer.cancel(); } catch (Throwable ignored) {}
                holdTimer = null;
                Log.w(TAG, "scheduleHold failed: " + e2);
                return null;
            }
        }
    }

    public static boolean validKey(int key) { return key >= 0 && key < KEY_COUNT; }
    public static boolean validAction(int action) { return action >= 0 && action < ACTION_COUNT; }
    public static String keyName(int key) { return validKey(key) ? NAME[key] : "?"; }

    /** The key of a system button model, or -1. */
    public static int keyOfModel(int model) {
        for (int i = 0; i < KEY_COUNT; i++) if (MODEL[i] != 0 && MODEL[i] == model) return i;
        return -1;
    }

    /** The action of a key that was never set.  The two switches these settings replace carry
     *  over: "Console Keys Open CarPlay" off left all four keys standard, and "RADIO Key Opens
     *  Radio" gave RADIO back to the radio and Now Playing to MEDIA. */
    public static int defaultAction(int key, boolean legacyConsoleKeys, boolean legacyRadioStock) {
        if (!validKey(key)) return ACTION_OFF;
        if (key == KEY_MENU || key == KEY_BACK) return ACTION_OFF;
        if (!legacyConsoleKeys) return ACTION_OFF;
        if (legacyRadioStock && key == KEY_RADIO) return ACTION_OFF;
        if (legacyRadioStock && key == KEY_MEDIA) return ACTION_NOWPLAYING;
        return DEFAULT_ACTION[key];
    }

    /** The requestUI URL of an action, null for Off. */
    public static String urlFor(int action) { return validAction(action) ? ACTION_URL[action] : null; }

    /** The DSICarplay UI id nearest to an action, or 0 (UI_UNKNOWN). */
    public static int uiFor(int action) { return validAction(action) ? ACTION_UI[action] : 0; }

    /** Asks the phone for the screen of an action; false when nothing could be sent. */
    public static boolean perform(int action) {
        String url = urlFor(action);
        if (url == null) return false;
        UrlRequester u = urlRequester;
        if (u != null) { u.open(url); return true; }
        UiRequester r = requester;
        if (r != null) { r.open(ACTION_UI[action]); return true; }
        return false;
    }

    /** Opens an arbitrary CarPlay URL (e.g. "app:com.spotify.client") via DSICarplay requestUI2. */
    public static boolean openUrl(String url, IFrameworkAccess fw) {
        if (url == null || url.length() == 0) return false;
        UrlRequester u = urlRequester;
        if (u == null) {
            Log.w(TAG, "openUrl(" + url + ") skipped: urlRequester is null");
            return false;
        }
        /* Capture screen ownership BEFORE u.open(url): a fast requestUI(1) / requestUI2
         * response from dio_manager can flip screenOwnedByDevice to true before u.open()
         * returns, which must not skip the MMI HMI switch to the CarPlay widget. */
        ScreenChecker sc = screenChecker;
        boolean onScreen = sc != null && sc.isCarPlayOnScreen();
        u.open(url);
        if (!onScreen) {
            if (fw != null) {
                CarPlayDisclaimerSkip.press(fw, "applinks preset");
            } else {
                Log.w(TAG, "openUrl(" + url + "): CarPlay off-screen but framework is null; cannot switch HMI");
            }
        }
        return true;
    }

    /** Whether a key's CarPlay mapping applies right now.  MENU only remaps while
     *  CarPlay owns the screen; source keys also switch into CarPlay from MMI. */
    public static boolean isKeyActive(int key, boolean appActive, boolean screenOwned) {
        if (!appActive || !validKey(key)) return false;
        return key != KEY_MENU || screenOwned;
    }

    /** Keys whose standard function takes audio focus away from CarPlay. */
    static boolean takesAudio(int key) { return key == KEY_MEDIA || key == KEY_RADIO; }

    /** On the press: the stock function, our action now, or wait for the release. */
    public static int onPress(int action, boolean active, boolean holdForStock) {
        if (!active || !validAction(action) || action == ACTION_OFF) return DO_STOCK;
        return holdForStock ? DO_WAIT : DO_ACTION;
    }

    /** On the release of a waiting key. */
    public static int onRelease(long heldMs) {
        return heldMs >= HOLD_MS ? DO_STOCK : DO_ACTION;
    }

    /** What a MEDIA or RADIO press during MMI startup leads to; same rules as keyTyped(). */
    static int onStartupPress(int key) {
        synchronized (heldInStartupMs) { heldInStartupMs[key] = 0L; }
        boolean starting = CarPlayApp.isStarting();
        return onPress(CarPlaySettingsUi.keyAction(key), starting || CarPlayApp.isActive(),
                       !starting && CarPlaySettingsUi.isKeyHoldStock());
    }

    static void noteHeldInStartup(int key) {
        synchronized (heldInStartupMs) { heldInStartupMs[key] = System.currentTimeMillis(); }
        CarPlayAutoPlay.noteCarSourceKey();
    }

    private static boolean takeHeldInStartup(int key) {
        synchronized (heldInStartupMs) {
            long at = heldInStartupMs[key];
            heldInStartupMs[key] = 0L;
            long age = System.currentTimeMillis() - at;
            return at != 0L && age >= 0L && age < HELD_IN_STARTUP_MS;
        }
    }

    /** HMI thread: the CarPlay action of a tap that StartupKeyFilter kept from the stock code. */
    static void openFromStartup(int key) {
        Wrapper w;
        synchronized (LOCK) { w = installed[key]; }
        if (w != null) w.open(CarPlaySettingsUi.keyAction(key));
    }

    private static void installStartupFilter(IFrameworkAccess fw) {
        synchronized (LOCK) { if (startupFilter != null) return; }
        StartupKeyFilter f = new StartupKeyFilter();
        try {
            fw.getHMIService().getEventDispatcherAdmin().addEventFilter(f);
            synchronized (LOCK) { startupFilter = f; }
        } catch (Throwable t) { Log.w(TAG, "startup key filter not installed: " + t); }
    }

    private static void removeStartupFilter(IFrameworkAccess fw) {
        StartupKeyFilter f;
        synchronized (LOCK) { f = startupFilter; }
        if (f == null || fw == null) return;
        try {
            fw.getHMIService().getEventDispatcherAdmin().removeEventFilter(f);
            synchronized (LOCK) { if (startupFilter == f) startupFilter = null; }
        } catch (Throwable t) { Log.w(TAG, "startup key filter not removed: " + t); }
    }

    public static synchronized void install(IFrameworkAccess fw) {
        if (fw == null) return;
        installStartupFilter(fw);
        int wrapped = 0, models = 0;
        synchronized (LOCK) {
            for (int i = 0; i < KEY_COUNT; i++) {
                if (MODEL[i] == 0) continue;
                models++;
                try {
                    Object model = fw.getHMIService().getModel(MODEL[i]);
                    if (!(model instanceof ButtonModel)) continue;
                    ButtonModel bm = (ButtonModel) model;
                    ButtonListener stock = RgiButtonAccess.getListener(bm);
                    if (stock instanceof Wrapper) { installed[i] = (Wrapper) stock; wrapped++; continue; }
                    Wrapper w = new Wrapper(stock, i, fw);
                    bm.setButtonListener(w);
                    installed[i] = w;
                    wrapped++;
                } catch (Throwable t) { Log.w(TAG, "wrap " + NAME[i] + " failed: " + t); }
            }
        }
        Log.i(TAG, "installed " + wrapped + "/" + models + " button wrappers");
    }

    /** True when CarPlay currently owns the centre HMI screen. */
    public static boolean isCarPlayOnScreen() {
        ScreenChecker sc = screenChecker;
        return sc != null && sc.isCarPlayOnScreen();
    }

    /** Re-request CarPlay screen ownership (e.g. after a native MMI popup closes). */
    public static boolean resumeCarPlayScreen() {
        UiRequester r = requester;
        if (r == null) return false;
        r.open(0);
        return true;
    }

    /** Trigger the stock NAV console key action (opens native Audi Navigation), bypassing CarPlay diversion. */
    public static boolean openStockNav() {
        return openStockNav(null);
    }

    /** Trigger stock NAV, falling back to HMI model lookup when console key wrappers are not installed. */
    public static boolean openStockNav(IFrameworkAccess fw) {
        ButtonListener stock = null;
        synchronized (LOCK) {
            Wrapper w = installed[KEY_NAV];
            if (w != null) stock = w.stock;
        }
        if (stock == null && fw != null) {
            try {
                Object model = fw.getHMIService().getModel(MODEL[KEY_NAV]);
                if (model instanceof ButtonModel) {
                    ButtonListener cur = RgiButtonAccess.getListener((ButtonModel) model);
                    stock = (cur instanceof Wrapper) ? ((Wrapper) cur).stock : cur;
                }
            } catch (Throwable t) {
                Log.w(TAG, "openStockNav lookup failed: " + t);
            }
        }
        if (stock == null) return false;
        try {
            stock.keyTyped(MODEL[KEY_NAV], 0, 0);
            return true;
        } catch (Throwable t) {
            Log.w(TAG, "openStockNav failed: " + t);
            return false;
        }
    }

    public static synchronized void uninstall(IFrameworkAccess fw) {
        removeStartupFilter(fw);
        synchronized (LOCK) {
            for (int i = 0; i < KEY_COUNT; i++) {
                Wrapper w = installed[i];
                installed[i] = null;
                if (w == null) continue;
                w.cancelWait();
                if (fw == null) continue;
                try {
                    Object model = fw.getHMIService().getModel(MODEL[i]);
                    if (model instanceof ButtonModel
                            && RgiButtonAccess.getListener((ButtonModel) model) == w) {
                        ((ButtonModel) model).setButtonListener(w.stock);
                    }
                } catch (Throwable t) { Log.w(TAG, "unwrap " + NAME[i] + " failed: " + t); }
            }
        }
    }

    static final class Wrapper implements ButtonListener {
        final ButtonListener stock;
        final int key;
        final IFrameworkAccess fw;
        private boolean waiting;
        private long pressMs;
        private int holdSeq, waitId, waitCode, waitTerminal;
        private TimerTask holdTask;

        Wrapper(ButtonListener stock, int key, IFrameworkAccess fw) {
            this.stock = stock; this.key = key; this.fw = fw;
        }

        void cancelWait() {
            waiting = false;
            holdSeq++;
            if (holdTask != null) { holdTask.cancel(); holdTask = null; }
        }

        TimerTask newHoldTask(final int seq) {
            return new TimerTask() {
                public void run() {
                    try {
                        int id, code, terminal;
                        synchronized (LOCK) {
                            if (!waiting || holdSeq != seq) return;
                            waiting = false;
                            holdTask = null;
                            id = waitId;
                            code = waitCode;
                            terminal = waitTerminal;
                        }
                        stockTyped(id, code, terminal);
                    } catch (Throwable t) {
                        Log.w(TAG, "hold timer failed: " + t);
                    }
                }
            };
        }

        public void keyPressed(int id, int code, int terminal) {
            synchronized (LOCK) {
                cancelWait();
                pressMs = System.currentTimeMillis();
            }
            if (stock != null) stock.keyPressed(id, code, terminal);
        }

        public void keyLongTyped(int id, int code, int terminal) {
            /* If the HMI already fired a long-press while we waited, release must not
             * fire a second stock tap or CarPlay action after it. */
            synchronized (LOCK) {
                cancelWait();
            }
            if (takesAudio(key) && terminal == 0) CarPlayAutoPlay.noteCarSourceKey();
            if (stock != null) stock.keyLongTyped(id, code, terminal);
        }

        public void keyTyped(int id, int code, int terminal) {
            try {
                ScreenChecker sc = screenChecker;
                boolean screenOwned = sc == null || sc.isCarPlayOnScreen();
                int action = CarPlaySettingsUi.keyAction(key);
                boolean starting = takesAudio(key) && CarPlayApp.isStarting();
                int what = onPress(action,
                                   terminal == 0 && isKeyActive(key, starting || CarPlayApp.isActive(), screenOwned),
                                   !starting && CarPlaySettingsUi.isKeyHoldStock());
                if (takesAudio(key) && terminal == 0 && takeHeldInStartup(key)) what = DO_STOCK;
                /* Verbose only: times the press against the phone's playback state. */
                Log.i(TAG, NAME[key] + " press active=" + CarPlayApp.isActive() + " starting=" + starting
                    + " screen=" + screenOwned + " -> "
                    + (what == DO_STOCK ? "car" : what == DO_WAIT ? "wait for release" : "CarPlay"));
                if (what == DO_WAIT) {
                    boolean scheduled;
                    synchronized (LOCK) {
                        cancelWait();
                        waiting = true;
                        waitId = id;
                        waitCode = code;
                        waitTerminal = terminal;
                        holdTask = scheduleHoldLocked(this, holdSeq, HOLD_MS);
                        scheduled = (holdTask != null);
                        if (!scheduled) {
                            waiting = false;
                            holdSeq++;
                        }
                    }
                    if (scheduled) return;
                }
                if (what == DO_ACTION) { open(action); return; }
            } catch (Throwable t) { Log.w(TAG, "key divert failed: " + t); }
            stockTyped(id, code, terminal);
        }

        public void keyReleased(int id, int code, int terminal) {
            boolean stockTyped = false;
            boolean doAction = false;
            try {
                synchronized (LOCK) {
                    if (holdTask != null) { holdTask.cancel(); holdTask = null; }
                    if (waiting) {
                        waiting = false;
                        holdSeq++;
                        if (onRelease(System.currentTimeMillis() - pressMs) == DO_STOCK) {
                            stockTyped = true;
                        } else {
                            doAction = true;
                        }
                    }
                }
                if (doAction) open(CarPlaySettingsUi.keyAction(key));
            } catch (Throwable t) { Log.w(TAG, "key release failed: " + t); }
            if (stockTyped) stockTyped(id, code, terminal);
            if (stock != null) stock.keyReleased(id, code, terminal);
        }

        /** The key does its car function; MEDIA / RADIO on the front unit also ends Auto-Play Music. */
        private void stockTyped(int id, int code, int terminal) {
            if (takesAudio(key) && terminal == 0) CarPlayAutoPlay.noteCarSourceKey();
            if (stock != null) stock.keyTyped(id, code, terminal);
        }

        private void open(int action) {
            if (!perform(action)) return;
            CarPlayDisclaimerSkip.press(fw, "console key");
        }
    }
}
