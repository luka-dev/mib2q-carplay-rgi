/*
 * ConsoleKeyCarPlay - a tap on a console hard key jumps to CarPlay while it is connected.
 *
 * NAV/MAP (button model 116) opens navigation, MEDIA (114) opens the active audio player's
 * app window (library/tabs), RADIO (119) opens CarPlay Now Playing, and TEL (118) opens the
 * phone, through a DSICarplay requestUI2 URL and the stock SWITCH_TO_TERMINAL_MODE flip that
 * CarPlayDisclaimerSkip already uses for the TEL key.  The phone handles the URL (iOS
 * DashBoard -[DBDashboard _handleSessionURL:]):
 *   maps:         the app that is navigating, else the default navigation app
 *   media:        rewritten by libcarplay_hook.so (media_nav_hook) from the active iAP2 0x5001
 *                 PlaybackAppBundleID to that player's URL scheme / Universal Link, falling
 *                 back to nowplaying: when unknown or idle
 *   nowplaying:   the Now Playing screen of the active audio player
 *   mobilephone:  the in-call screen during a call, else Phone
 *   music:        always Apple Music, whatever is playing; no key sends it directly.
 * Stock dio_manager turns requestUI(2..5) into mobilephone: / maps: / music: / nowplaying:.
 * The HMI fires keyTyped on press (and never keyLongTyped for these keys), so the tap is
 * diverted there; keyPressed / keyReleased still reach stock.  The stock listener is wrapped
 * on CarPlay connect and restored on disconnect, so with CarPlay off the keys behave as
 * standard.  The feature is gated by the "Console Keys Open CarPlay" setting (default on).
 * "RADIO Key Opens Radio" (default off) leaves RADIO with the stock listener, for drivers who
 * listen to the radio while CarPlay is connected (#130).  MEDIA then takes over Now Playing,
 * the screen with the playback controls; the player's library is one tap back from there.
 * Java 1.4 / Foundation 1.1.
 */
package com.luka.carplay.input;

import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.framework.Log;
import com.luka.carplay.telephony.CarPlayDisclaimerSkip;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.model.ButtonListener;
import de.audi.atip.hmi.model.ButtonModel;
import de.audi.atip.hmi.model.RgiButtonAccess;

public final class ConsoleKeyCarPlay {

    private static final String TAG = "ConsoleKey";

    // DSICarplay UI ids: PHONE 2, NAVIGATION 3, MEDIA_NOWPLAYING 5.  MEDIA 4 is music:, unused.
    private static final int UI_PHONE = 2, UI_NAVIGATION = 3, UI_MEDIA_NOWPLAYING = 5;
    private static final String URL_PHONE = "mobilephone:", URL_NAVIGATION = "maps:",
                                URL_MEDIA = "media:", URL_NOWPLAYING = "nowplaying:";

    private static final int MODEL_RADIO = 119, MODEL_MEDIA = 114;
    private static final int[]    MODEL  = { 116, MODEL_MEDIA, 118, MODEL_RADIO };   // NAV, MEDIA, TEL, RADIO
    private static final int[]    SCREEN = { UI_NAVIGATION, UI_MEDIA_NOWPLAYING, UI_PHONE, UI_MEDIA_NOWPLAYING };
    private static final String[] URL    = { URL_NAVIGATION, URL_MEDIA, URL_PHONE, URL_NOWPLAYING };

    /** Supplied by CarplayDSILifecycleController; forwards to DSICarplay.requestUI. */
    public interface UiRequester { void open(int ui); }
    private static volatile UiRequester requester;

    /** Optional, preferred over UiRequester: forwards the URL to DSICarplay.requestUI2 and can
     *  hold it until CarPlay owns the screen. */
    public interface UrlRequester { void open(String url); }
    private static volatile UrlRequester urlRequester;

    private static final Object LOCK = new Object();
    private static final Wrapper[] installed = new Wrapper[MODEL.length];

    private ConsoleKeyCarPlay() {}

    public static void setUiRequester(UiRequester r) { requester = r; }
    public static void setUrlRequester(UrlRequester r) { urlRequester = r; }

    private static int indexOf(int model) {
        for (int i = 0; i < MODEL.length; i++) if (MODEL[i] == model) return i;
        return -1;
    }

    /** The requestUI URL a console key sends, or null for a key this class does not handle. */
    public static String urlFor(int model) {
        int i = indexOf(model);
        return i < 0 ? null : URL[i];
    }

    /** The URL under the RADIO-key option: with RADIO back on the radio, MEDIA opens Now Playing. */
    public static String urlFor(int model, boolean radioKeyStock) {
        return radioKeyStock && model == MODEL_MEDIA ? URL_NOWPLAYING : urlFor(model);
    }

    /** The DSICarplay UI id for the same screen, or 0 (UI_UNKNOWN). */
    public static int uiFor(int model) {
        int i = indexOf(model);
        return i < 0 ? 0 : SCREEN[i];
    }

    /** Asks the phone for the screen of a console key; false when nothing could be sent. */
    public static boolean requestScreen(int model) { return requestScreen(model, false); }

    public static boolean requestScreen(int model, boolean radioKeyStock) {
        int i = indexOf(model);
        if (i < 0) return false;
        UrlRequester u = urlRequester;
        if (u != null) { u.open(urlFor(model, radioKeyStock)); return true; }
        UiRequester r = requester;
        if (r != null) { r.open(SCREEN[i]); return true; }
        return false;
    }

    /** Whether a tap on this key goes to CarPlay under the given settings. */
    public static boolean diverts(int model, boolean consoleKeys, boolean radioKeyStock) {
        return consoleKeys && indexOf(model) >= 0 && !(model == MODEL_RADIO && radioKeyStock);
    }

    public static void install(IFrameworkAccess fw) {
        if (fw == null) return;
        int wrapped = 0;
        synchronized (LOCK) {
            for (int i = 0; i < MODEL.length; i++) {
                try {
                    Object model = fw.getHMIService().getModel(MODEL[i]);
                    if (!(model instanceof ButtonModel)) continue;
                    ButtonModel bm = (ButtonModel) model;
                    ButtonListener stock = RgiButtonAccess.getListener(bm);
                    if (stock instanceof Wrapper) { installed[i] = (Wrapper) stock; wrapped++; continue; }
                    Wrapper w = new Wrapper(stock, MODEL[i], fw);
                    bm.setButtonListener(w);
                    installed[i] = w;
                    wrapped++;
                } catch (Throwable t) { Log.w(TAG, "wrap " + MODEL[i] + " failed: " + t); }
            }
        }
        Log.i(TAG, "installed " + wrapped + "/" + MODEL.length + " button wrappers");
    }

    public static void uninstall(IFrameworkAccess fw) {
        synchronized (LOCK) {
            for (int i = 0; i < MODEL.length; i++) {
                Wrapper w = installed[i];
                installed[i] = null;
                if (w == null || fw == null) continue;
                try {
                    Object model = fw.getHMIService().getModel(MODEL[i]);
                    if (model instanceof ButtonModel
                            && RgiButtonAccess.getListener((ButtonModel) model) == w) {
                        ((ButtonModel) model).setButtonListener(w.stock);
                    }
                } catch (Throwable t) { Log.w(TAG, "unwrap " + MODEL[i] + " failed: " + t); }
            }
        }
    }

    static final class Wrapper implements ButtonListener {
        final ButtonListener stock;
        final int model;
        final IFrameworkAccess fw;

        Wrapper(ButtonListener stock, int model, IFrameworkAccess fw) {
            this.stock = stock; this.model = model; this.fw = fw;
        }

        public void keyPressed(int id, int key, int terminal)   { if (stock != null) stock.keyPressed(id, key, terminal); }
        public void keyReleased(int id, int key, int terminal)  { if (stock != null) stock.keyReleased(id, key, terminal); }
        public void keyLongTyped(int id, int key, int terminal) { if (stock != null) stock.keyLongTyped(id, key, terminal); }

        public void keyTyped(int id, int key, int terminal) {
            try {
                boolean radioKeyStock = CarPlaySettingsUi.isRadioKeyStock();
                if (terminal == 0 && CarPlayApp.isActive()
                        && diverts(model, CarPlaySettingsUi.isConsoleKeysEnabled(), radioKeyStock)) {
                    requestScreen(model, radioKeyStock);
                    CarPlayDisclaimerSkip.press(fw, "console key");
                    return;
                }
            } catch (Throwable t) { Log.w(TAG, "key divert failed: " + t); }
            if (stock != null) stock.keyTyped(id, key, terminal);
        }
    }
}
