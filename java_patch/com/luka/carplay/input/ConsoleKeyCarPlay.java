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
 * MEDIA and RADIO with the hold option on:
 *   - a hold always shows the car's Media / Radio.  If the MMI falls back to CarPlay right after
 *     (it does when the iPhone's report from before the switch arrives late: stock then follows
 *     it with ScreenChange), the car function is repeated.  The audio focus is gone by then, so
 *     without that the music would just stop;
 *   - Audi's Media opens on its last source, usually the player.  So a MEDIA hold then presses the
 *     key once more, which brings up the source popup, as a tap in Media does.  CarPlay keeps the
 *     audio until another source is chosen there (MediaSourceCarPlay);
 *   - while the car's own Media / Radio is showing, a tap is the standard key, which steps through
 *     the sources there (MediaSourceCarPlay adds CarPlay to them), and a hold goes back to CarPlay;
 *   - a tap follows what is playing: while the car's Media / Radio has the audio, its key opens
 *     that, as it would without CarPlay.  Not while CarPlay starts or is about to get the audio;
 *   - opening CarPlay while the car has the audio also gives the audio back to the iPhone.
 *
 * Their standard functions take audio focus, and the main unit then takes main audio from the
 * iPhone, which pauses the music.  So a tap must not count as a hold because the busy HMI
 * delivered its release late: StartupKeyFilter notes when the key really went down and up.
 * Without those times, MEDIA and RADIO act on the press while CarPlay is starting.  While the MMI
 * itself is starting, StartupKeyFilter also keeps a tap from the stock code that acts before any
 * listener.
 * Java 1.4 / Foundation 1.1.
 */
package com.luka.carplay.input;

import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.core.CarPlayAudioFocusPolicy;
import com.luka.carplay.core.CarPlayAutoPlay;
import com.luka.carplay.core.CarPlayWakeResume;
import com.luka.carplay.framework.Log;
import com.luka.carplay.telephony.CarPlayDisclaimerSkip;
import com.luka.carplay.telephony.GatedPhoneService;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.event.RunnableEvent;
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

    /** Gives main audio back to the iPhone and resumes it if the car has it; else does nothing. */
    public interface MusicReturner { void returnMusic(); }
    private static volatile MusicReturner musicReturner;

    /** The CarPlay screen of the terminal mode application. */
    static final int SCREEN_CARPLAY = 3200000;
    /** A screen id is module * 100000 + n. */
    private static final int MODULE_TUNER = 1, MODULE_MEDIA = 2, MODULE_TV = 26;
    /** When to look whether the car's screen stayed after a hold, and how often to repeat it. */
    private static final long[] CAR_CHECK_MS = { 1000L, 2000L, 3500L };
    private static final int CAR_REPEATS = 2;
    /** Media's popup while a source loads, and its source popup. */
    static final int SCREEN_MEDIA_LOADING = 200009, SCREEN_MEDIA_SOURCES = 200070;
    /** When to look for Media's own screen after a hold, to open the source popup on it. */
    private static final long SOURCES_FIRST_MS = 200L, SOURCES_EVERY_MS = 150L, SOURCES_LIMIT_MS = 5000L;
    /** While CarPlay fades out (about 160 ms in a car log) the next screen can still be replaced. */
    private static final long SOURCES_EARLY_MS = 20L, SOURCES_AGAIN_MS = 500L;
    /** The car's screen may take this long to appear; taps already belong to it. */
    private static final long CAR_OPENING_MS = 1500L;
    private static volatile int carSeq;
    private static volatile long carOpenedMs;
    private static volatile int carOpenedKey = -1;

    private static final Object LOCK = new Object();
    private static final Wrapper[] installed = new Wrapper[KEY_COUNT];
    private static Timer holdTimer;
    private static StartupKeyFilter startupFilter;
    /** A key held during MMI startup arrives as a tap; its next keyTyped this soon is the car's. */
    private static final long HELD_IN_STARTUP_MS = 5000L;
    /** Own lock: StartupKeyFilter gets here with the HMI event queue locked, LOCK may post to it. */
    private static final long[] heldInStartupMs = new long[KEY_COUNT];
    /** Real key times as StartupKeyFilter sees them arrive; same lock as heldInStartupMs. */
    private static final long[] downMs = new long[KEY_COUNT];
    private static final long[] eventMs = new long[KEY_COUNT];
    private static final long[] lastHeldMs = new long[KEY_COUNT];
    private static final boolean[] isDown = new boolean[KEY_COUNT];
    private static final long TIMES_VALID_MS = 10000L;

    private ConsoleKeyCarPlay() {}

    public static void setUiRequester(UiRequester r) { requester = r; }
    public static void setUrlRequester(UrlRequester r) { urlRequester = r; }
    public static void setScreenChecker(ScreenChecker c) { screenChecker = c; }
    public static void setScreenResetter(ScreenResetter r) { screenResetter = r; }
    public static void setMusicReturner(MusicReturner r) { musicReturner = r; }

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

    /** Whether a finished press is for the car.  On the car's own screen for that key it is the
     *  other way round: a tap is the standard key and a hold goes back to CarPlay. */
    static boolean isForCar(boolean held, boolean onCarScreen) { return held != onCarScreen; }

    /** As above, and a tap elsewhere also goes to the car while that key's source is playing. */
    static boolean isForCar(int key, boolean held, boolean onCarScreen) {
        return isForCar(held, onCarScreen) || (!held && isCarPlaying(key));
    }

    /** Applications as the MMI's audio focus names them. */
    private static final int APP_TUNER = 1, APP_MEDIA = 2, APP_TV = 38;
    /** After CarPlay was opened with the music the audio focus may still be the car's this long. */
    private static final long MUSIC_RETURN_MS = 8000L;
    private static volatile long musicReturnMs;

    /** The car's own source behind this key has the audio, and CarPlay is not about to take it. */
    static boolean isCarPlaying(int key) {
        if (!takesAudio(key)) return false;
        int app = CarPlayAudioFocusPolicy.carAudioApp();
        if (key == KEY_MEDIA ? app != APP_MEDIA && app != APP_TV : app != APP_TUNER) return false;
        long since = System.currentTimeMillis() - musicReturnMs;
        if (musicReturnMs != 0L && since >= 0L && since < MUSIC_RETURN_MS) return false;
        return !CarPlayApp.isStarting() && !CarPlayAutoPlay.isPending();
    }

    /** Any thread, HMI event queue locked: the key went down or up just now. */
    static void noteKeyTime(int key, boolean down) {
        synchronized (heldInStartupMs) {
            long now = System.currentTimeMillis();
            if (down) {
                downMs[key] = now;
            } else {
                lastHeldMs[key] = isDown[key] ? now - downMs[key] : 0L;
            }
            isDown[key] = down;
            eventMs[key] = now;
        }
    }

    private static void forgetKeyTimes() {
        synchronized (heldInStartupMs) {
            for (int i = 0; i < KEY_COUNT; i++) { isDown[i] = false; eventMs[i] = 0L; }
        }
    }

    private static boolean timesKnown(int key) {
        synchronized (heldInStartupMs) {
            long age = System.currentTimeMillis() - eventMs[key];
            return eventMs[key] != 0L && age >= 0L && age < TIMES_VALID_MS;
        }
    }

    /** ms until a key that is still down counts as held, 0 = it does, -1 = it is up already. */
    private static long untilHeld(int key) {
        synchronized (heldInStartupMs) {
            if (!isDown[key]) return -1L;
            return Math.max(0L, HOLD_MS - (System.currentTimeMillis() - downMs[key]));
        }
    }

    private static long realHeldMs(int key) {
        synchronized (heldInStartupMs) { return lastHeldMs[key]; }
    }

    private static int currentScreen(IFrameworkAccess fw) {
        if (fw == null) return 0;
        try {
            return fw.getHMIService().getScreenManager(0).getCurrentScreenId();
        } catch (Throwable t) { return 0; }
    }

    /** The screen a running screen change leads to, else the current one. */
    private static int targetScreen(IFrameworkAccess fw) {
        if (fw == null) return 0;
        try {
            return fw.getHMIService().getScreenManager(0).getTargetScreenData().getId();
        } catch (Throwable t) { return currentScreen(fw); }
    }

    /** The car's own Media (or TV) / Radio is showing, or a hold has just asked for it. */
    static boolean isOnCarScreen(int key, IFrameworkAccess fw) {
        if (!takesAudio(key)) return false;
        long since = System.currentTimeMillis() - carOpenedMs;
        if (carOpenedKey == key && since >= 0L && since < CAR_OPENING_MS) return true;
        int module = currentScreen(fw) / 100000;
        return key == KEY_MEDIA ? module == MODULE_MEDIA || module == MODULE_TV : module == MODULE_TUNER;
    }

    private static void runOnHmi(IFrameworkAccess fw, Runnable r) {
        try {
            if (fw != null) {
                fw.getHMIService().getEventDispatcher().postEvent(new RunnableEvent(true, r));
                return;
            }
        } catch (Throwable t) { Log.w(TAG, "HMI thread not reached: " + t); }
        r.run();
    }

    /** What a MEDIA or RADIO press during MMI startup leads to; same rules as keyTyped(). */
    static int onStartupPress(int key) {
        synchronized (heldInStartupMs) { heldInStartupMs[key] = 0L; }
        return onPress(CarPlaySettingsUi.keyAction(key), CarPlayApp.isStarting() || CarPlayApp.isActive(),
                       CarPlaySettingsUi.isKeyHoldStock());
    }

    static boolean isOnCarScreen(int key) {
        Wrapper w;
        synchronized (LOCK) { w = installed[key]; }
        return w != null && isOnCarScreen(key, w.fw);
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

    /** HMI thread: CarPlay was chosen among the car's media sources; always with the music. */
    static boolean openFromSourceMenu() {
        Wrapper w;
        synchronized (LOCK) { w = installed[KEY_MEDIA]; }
        if (w == null) return false;
        int action = CarPlaySettingsUi.keyAction(KEY_MEDIA);
        w.open(action == ACTION_MEDIA ? ACTION_MEDIA : ACTION_NOWPLAYING);
        return true;
    }

    /** HMI thread: back to the CarPlay screen that was showing; the audio never left. */
    static boolean backToCarPlay() {
        Wrapper w;
        synchronized (LOCK) { w = installed[KEY_MEDIA]; }
        if (w == null) return false;
        carSeq++;
        carOpenedKey = -1;
        CarPlayDisclaimerSkip.press(w.fw, "source popup");
        return true;
    }

    /** Any thread: shows CarPlay on the screen of an action, or as it was left for ACTION_OFF. */
    public static boolean openAfterWake(final int action) {
        final Wrapper w;
        synchronized (LOCK) { w = installed[KEY_MEDIA]; }
        if (w == null) return false;
        runOnHmi(w.fw, new Runnable() {
            public void run() {
                carSeq++;
                carOpenedKey = -1;
                musicReturnMs = System.currentTimeMillis();
                ScreenChecker sc = screenChecker;
                boolean onScreen = sc != null && sc.isCarPlayOnScreen();
                perform(action);
                if (!onScreen) CarPlayDisclaimerSkip.press(w.fw, "MMI back on");
            }
        });
        return true;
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
        forgetKeyTimes();
        carSeq++;
        carOpenedKey = -1;
        musicReturnMs = 0L;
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
        private boolean onCarScreen;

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
                        final int id, code, terminal;
                        final boolean fromCar;
                        synchronized (LOCK) {
                            if (!waiting || holdSeq != seq) return;
                            if (takesAudio(key) && timesKnown(key)) {
                                long left = untilHeld(key);
                                if (left < 0L) { holdTask = null; return; }  /* up: its release decides */
                                if (left > 0L) { holdTask = scheduleHoldLocked(Wrapper.this, seq, left); return; }
                            }
                            waiting = false;
                            holdTask = null;
                            id = waitId;
                            code = waitCode;
                            terminal = waitTerminal;
                            fromCar = onCarScreen;
                        }
                        runOnHmi(fw, new Runnable() {
                            public void run() { act(true, fromCar, id, code, terminal); }
                        });
                    } catch (Throwable t) {
                        Log.w(TAG, "hold timer failed: " + t);
                    }
                }
            };
        }

        /** A finished tap or hold. */
        private void act(boolean held, boolean fromCar, int id, int code, int terminal) {
            boolean car = isForCar(key, held, fromCar);
            if (takesAudio(key)) {
                Log.w(TAG, NAME[key] + (held ? " held" : " tapped") + (fromCar ? " in the car's own screen" : "")
                    + " -> " + (car ? "car" : "CarPlay") + ", screen=" + currentScreen(fw)
                    + ", car audio app=" + CarPlayAudioFocusPolicy.carAudioApp());
            }
            if (!car) { open(CarPlaySettingsUi.keyAction(key)); return; }
            if (held && key == KEY_MEDIA && CarPlayApp.isActive()
                    && CarPlayAudioFocusPolicy.isHoldingFocusForPhone()) {
                ScreenChecker sc = screenChecker;
                MediaSourceCarPlay.beginSelection(sc != null && sc.isCarPlayOnScreen());
                watchSelection();
            }
            stockTyped(id, code, terminal);
            if (held && takesAudio(key)) keepCarScreen(id, code, terminal);
        }

        /** A hold must not end on the CarPlay screen: look a few times and repeat it if it did. */
        void keepCarScreen(final int id, final int code, final int terminal) {
            final int seq = ++carSeq;
            carOpenedKey = key;
            carOpenedMs = System.currentTimeMillis();
            if (fw == null) return;
            if (key == KEY_MEDIA) openSourcesOnce(seq, id, code, terminal);
            final int[] repeats = new int[1];
            for (int i = 0; i < CAR_CHECK_MS.length; i++) {
                try {
                    synchronized (LOCK) {
                        if (holdTimer == null) holdTimer = new Timer(true);
                        holdTimer.schedule(new TimerTask() {
                            public void run() {
                                if (carSeq != seq) return;
                                runOnHmi(fw, new Runnable() {
                                    public void run() { checkCarScreen(seq, repeats, id, code, terminal); }
                                });
                            }
                        }, CAR_CHECK_MS[i]);
                    }
                } catch (Throwable t) { Log.w(TAG, "car screen check not scheduled: " + t); }
            }
        }

        /** Media must not stay on the screen without the audio once the source popup is gone. */
        private void watchSelection() {
            try {
                synchronized (LOCK) {
                    if (holdTimer == null) holdTimer = new Timer(true);
                    holdTimer.schedule(new TimerTask() {
                        public void run() {
                            final TimerTask task = this;
                            runOnHmi(fw, new Runnable() {
                                public void run() {
                                    if (!MediaSourceCarPlay.checkSelection(currentScreen(fw))) task.cancel();
                                }
                            });
                        }
                    }, 500L, 500L);
                }
            } catch (Throwable t) { Log.w(TAG, "source selection not watched: " + t); }
        }

        /**
         * Waits for Media's screen, then presses MEDIA there once; any further key press ends it.
         * From CarPlay the press comes as soon as Media's screen is the next one: the MMI then goes to
         * the source popup directly.  Otherwise it draws all of Media's screen first, which left the
         * display black for half a second (car log).  Should the popup not come, the press is repeated.
         */
        private void openSourcesOnce(final int seq, final int id, final int code, final int terminal) {
            final long until = System.currentTimeMillis() + SOURCES_LIMIT_MS;
            final boolean[] done = new boolean[1];
            final boolean early = MediaSourceCarPlay.isSelecting();
            final long[] earlyMs = new long[1];
            try {
                synchronized (LOCK) {
                    if (holdTimer == null) holdTimer = new Timer(true);
                    holdTimer.schedule(new TimerTask() {
                        public void run() {
                            if (done[0] || carSeq != seq || System.currentTimeMillis() > until) { cancel(); return; }
                            runOnHmi(fw, new Runnable() {
                                public void run() {
                                    if (done[0] || carSeq != seq) return;
                                    int screen = currentScreen(fw);
                                    if (early && (earlyMs[0] != 0L || screen / 100000 != MODULE_MEDIA)) {
                                        if (MediaSourceCarPlay.isPopupSeen()) { done[0] = true; return; }
                                        if (earlyMs[0] == 0L) {
                                            int next = targetScreen(fw);
                                            if (next / 100000 != MODULE_MEDIA || next == SCREEN_MEDIA_LOADING
                                                    || next == SCREEN_MEDIA_SOURCES
                                                    || GatedPhoneService.hasActiveCalls()) return;
                                            earlyMs[0] = System.currentTimeMillis();
                                            Log.w(TAG, "MEDIA hold: source popup instead of screen " + next);
                                            stockTyped(id, code, terminal);
                                            return;
                                        }
                                        long since = System.currentTimeMillis() - earlyMs[0];
                                        if (since >= 0L && since < SOURCES_AGAIN_MS) return;
                                    }
                                    if (screen / 100000 != MODULE_MEDIA || screen == SCREEN_MEDIA_LOADING) return;
                                    done[0] = true;
                                    if (screen == SCREEN_MEDIA_SOURCES || GatedPhoneService.hasActiveCalls()) return;
                                    Log.w(TAG, "MEDIA hold: opening the source popup, screen=" + screen);
                                    stockTyped(id, code, terminal);
                                }
                            });
                        }
                    }, early ? SOURCES_EARLY_MS : SOURCES_FIRST_MS, early ? SOURCES_EARLY_MS : SOURCES_EVERY_MS);
                }
            } catch (Throwable t) { Log.w(TAG, "source popup not scheduled: " + t); }
        }

        private void checkCarScreen(int seq, int[] repeats, int id, int code, int terminal) {
            if (carSeq != seq || currentScreen(fw) != SCREEN_CARPLAY) return;
            if (repeats[0] >= CAR_REPEATS || GatedPhoneService.hasActiveCalls()) return;
            repeats[0]++;
            Log.w(TAG, NAME[key] + " hold ended on the CarPlay screen, opening the car's again (" + repeats[0] + ")");
            stockTyped(id, code, terminal);
        }

        public void keyPressed(int id, int code, int terminal) {
            if (terminal == 0) {
                carSeq++;     /* the driver goes on: stop watching the last hold */
                CarPlayWakeResume.noteDriverInput();
            }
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
                boolean fromCar = isOnCarScreen(key, fw);
                boolean heldInStartup = false;
                int what = onPress(action,
                                   terminal == 0 && isKeyActive(key, starting || CarPlayApp.isActive(), screenOwned),
                                   (!starting || timesKnown(key)) && CarPlaySettingsUi.isKeyHoldStock());
                if (takesAudio(key) && terminal == 0 && takeHeldInStartup(key)) {
                    what = DO_STOCK;
                    heldInStartup = !fromCar;
                }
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
                        onCarScreen = fromCar;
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
                if (heldInStartup) {
                    stockTyped(id, code, terminal);
                    keepCarScreen(id, code, terminal);
                    return;
                }
            } catch (Throwable t) { Log.w(TAG, "key divert failed: " + t); }
            stockTyped(id, code, terminal);
        }

        public void keyReleased(int id, int code, int terminal) {
            try {
                boolean decide = false, held = false, fromCar = false;
                synchronized (LOCK) {
                    if (holdTask != null) { holdTask.cancel(); holdTask = null; }
                    if (waiting) {
                        waiting = false;
                        holdSeq++;
                        decide = true;
                        long ms = takesAudio(key) && timesKnown(key) ? realHeldMs(key)
                            : System.currentTimeMillis() - pressMs;
                        held = onRelease(ms) == DO_STOCK;
                        fromCar = onCarScreen;
                    }
                }
                if (decide) act(held, fromCar, id, code, terminal);
            } catch (Throwable t) { Log.w(TAG, "key release failed: " + t); }
            if (stock != null) stock.keyReleased(id, code, terminal);
        }

        /** The key does its car function; MEDIA / RADIO on the front unit also ends Auto-Play Music. */
        private void stockTyped(int id, int code, int terminal) {
            if (takesAudio(key) && terminal == 0) CarPlayAutoPlay.noteCarSourceKey();
            if (takesAudio(key)) musicReturnMs = 0L;
            if (stock != null) stock.keyTyped(id, code, terminal);
        }

        private void open(int action) {
            carSeq++;
            carOpenedKey = -1;
            if (!perform(action)) return;
            CarPlayDisclaimerSkip.press(fw, "console key");
            MusicReturner m = musicReturner;
            if (m != null && takesAudio(key) && (action == ACTION_MEDIA || action == ACTION_NOWPLAYING)) {
                musicReturnMs = System.currentTimeMillis();
                m.returnMusic();
            }
        }
    }
}
