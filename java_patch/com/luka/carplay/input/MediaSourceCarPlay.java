/*
 * MediaSourceCarPlay - CarPlay as one more entry of the source popup of Audi's Media.
 *
 * With Media on the screen the MEDIA key opens a popup with the icon of the current source, every
 * further tap moves to the next source, and the one that is shown when the popup's timer runs out
 * (1.5 s) or the knob is pressed gets activated.  The stock ToggleSourceHandler only knows its own
 * source slots, so MediaSourcePatch lets this class see its two entry points first.
 *
 * CarPlay comes right after the source the popup opened on, so two taps reach it from any source,
 * and again after each full round.  While it is shown the stock handler keeps its own position;
 * the next tap continues there.  Choosing CarPlay does what the MEDIA key does elsewhere: it opens
 * the CarPlay player and gives the audio back to the iPhone.  Without a running CarPlay session
 * the popup is entirely stock.
 *
 * A MEDIA hold while CarPlay has the audio only offers the sources ("selection").  Stock Media
 * requests the audio focus as soon as it is on the screen; that request is held back, so the music
 * goes on.  CarPlay is then the current source: the popup opens on it, it comes before the
 * source that Media played last, and staying on it goes back to where the driver was.  Choosing
 * another source requests the audio focus in the stock code.  Should the driver leave the popup for
 * Media's own screen, the request is made up for.
 *
 * Every hook returns false to let the stock method run, also after any failure.
 * Java 1.4 / Foundation 1.1.
 */
package com.luka.carplay.input;

import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.core.CarPlayAudioFocusPolicy;
import com.luka.carplay.framework.Log;
import de.audi.app.media.evo.source.SourceHMIHandler;
import de.audi.app.media.evo.source.ToggleSourceHandler;
import de.audi.atip.hmi.model.HMIResourceLocator;
import de.audi.atip.hmi.modelaccess.ResourceLocatorModelGUI;
import java.io.File;

public final class MediaSourceCarPlay {
    private static final String TAG = "MediaSource";

    /** Action proxy methods of the stock handler. */
    static final int AP_TOGGLE = 34, AP_ENTERED = 33;
    static final int MODEL_ICON = 200293, MODEL_TIMER = 200294, MODEL_KNOB = 200295;

    static final String ICON_PATH = "/mnt/app/eso/hmi/lsd/images/carplay_source.png";
    /** Stock icon of the online sources, should the image be missing. */
    static final int ICON_FALLBACK = 43;

    /** The source the popup opened on: CarPlay follows it. */
    private static Object start;
    private static boolean shown;
    /** CarPlay is the current source and comes before the source the popup opened on. */
    private static boolean before;
    private static int stockIconId;
    private static String stockIconUri;

    /** The popup's stock time is 1.5 s; the first look after a hold gets longer. */
    static final int FIRST_LOOK_MS = 3000;
    /** Media and its popup must have appeared by then. */
    static final long OPENING_MS = 4000L;
    private static boolean selecting, popupSeen, fromCarPlayScreen;
    private static long selectingMs;
    /** The popup is entered before the MMI names it as its screen, so one look at another screen
     *  does not mean that it was left (car log: 6 ms after it was entered). */
    static final long GONE_MS = 900L;
    private static long goneSinceMs;
    private static SourceHMIHandler heldBack;

    private MediaSourceCarPlay() {}

    /** MEDIA was held while CarPlay has the audio. */
    static synchronized void beginSelection(boolean carPlayOnScreen) {
        selecting = true;
        popupSeen = false;
        fromCarPlayScreen = carPlayOnScreen;
        selectingMs = System.currentTimeMillis();
        heldBack = null;
        goneSinceMs = 0L;
        SourceSelectionAudio.begin();
        Log.w(TAG, "source selection, CarPlay keeps the audio");
    }

    static synchronized boolean isSelecting() { return selecting; }

    /** The popup of this selection was entered (it may be over already). */
    static synchronized boolean isPopupSeen() { return popupSeen; }

    private static void endSelection() {
        selecting = false;
        heldBack = null;
        SourceSelectionAudio.end();
    }

    /** In SourceHMIHandler when Media comes to the screen: true = do not request the audio focus. */
    public static synchronized boolean frontAudio(boolean front, SourceHMIHandler h) {
        try {
            if (front || !selecting || h.getTerminal().getTerminalID() != 0) return front;
            heldBack = h;
            Log.w(TAG, "Media opened without taking the audio");
            return true;
        } catch (Throwable t) { return front; }
    }

    /** HMI thread, while a selection may be running; false when it is over. */
    static boolean checkSelection(int screen) {
        SourceHMIHandler h;
        synchronized (MediaSourceCarPlay.class) {
            if (!selecting) return false;
            if (screen == ConsoleKeyCarPlay.SCREEN_MEDIA_SOURCES) {
                popupSeen = true;
                goneSinceMs = 0L;
                return true;
            }
            long now = System.currentTimeMillis(), since = now - selectingMs;
            if (!popupSeen && since >= 0L && since < OPENING_MS) return true;
            if (popupSeen) {
                if (goneSinceMs == 0L || now < goneSinceMs) goneSinceMs = now;
                if (now - goneSinceMs < GONE_MS) return true;
            }
            h = heldBack;
            endSelection();
        }
        if (h != null && screen / 100000 == 2) {
            Log.w(TAG, "source popup left for Media's own screen, Media takes the audio");
            try { h.getTerminal().getAudioManager().requestAudioFocus(); }
            catch (Throwable t) { Log.w(TAG, "audio focus: " + t); }
        }
        return false;
    }

    /** Start of ToggleSourceHandler.actionProxyCallPerformed(); slot is the focused stock source. */
    public static synchronized boolean onAction(ToggleSourceHandler h, int method, Object slot) {
        try {
            if (h.getTerminal().getTerminalID() != 0) return false;
            if (method == AP_ENTERED) {             /* stock focuses the active source and sets its icon */
                shown = false;
                start = null;
                before = false;
                return false;
            }
            if (method != AP_TOGGLE) return false;
            if (shown) {
                if (!before) { leave(h); return false; }
                if (start != null) leave(h);           /* the stock handler is on this source already */
                restartTimer(h, 0);
                return true;
            }
            if (!CarPlayApp.isActive() || before) return false;
            if (start == null) start = slot;
            if (slot != null && !slot.equals(start)) return false;
            show(h, 0);
            return true;
        } catch (Throwable t) {
            shown = false;
            Log.w(TAG, "source popup: " + t);
            return false;
        }
    }

    /** End of the stock actionProxyCallPerformed(); slot is its focused source by then. */
    public static synchronized void afterAction(ToggleSourceHandler h, int method, Object slot) {
        try {
            if (h.getTerminal().getTerminalID() != 0 || shown || !CarPlayApp.isActive()) return;
            if (method == AP_ENTERED && selecting) {
                popupSeen = true;
                before = true;
                start = slot;
                show(h, FIRST_LOOK_MS);
            } else if (method == AP_TOGGLE && before && (slot == null || slot.equals(start))) {
                show(h, 0);
            }
        } catch (Throwable t) { Log.w(TAG, "source popup: " + t); }
    }

    /** Start of ToggleSourceHandler.keyTyped(): the popup's timer ran out or the knob was pressed. */
    public static boolean onChosen(ToggleSourceHandler h, int model) {
        if (model != MODEL_TIMER && model != MODEL_KNOB) return false;
        try {
            int terminal = h.getTerminal().getTerminalID();
            boolean stay;
            synchronized (MediaSourceCarPlay.class) {
                if (terminal != 0) return false;
                endSelection();
                if (!shown) return false;
                /* Only if the audio never left; otherwise the music must be started again. */
                stay = before && fromCarPlayScreen && CarPlayAudioFocusPolicy.carAudioApp() < 0;
                shown = false;
                before = false;
                start = null;
            }
            h.getChoiceModel(MODEL_TIMER).fireEvent(terminal);      /* closes the popup */
            boolean opened = CarPlayApp.isActive()
                && (stay ? ConsoleKeyCarPlay.backToCarPlay() : ConsoleKeyCarPlay.openFromSourceMenu());
            Log.w(TAG, "CarPlay chosen in the source popup, opened=" + opened);
            return true;
        } catch (Throwable t) {
            Log.w(TAG, "source popup choice: " + t);
            return false;
        }
    }

    /** As the stock handler does it: a changed value starts the timer again; 0 is its own time. */
    private static void restartTimer(ToggleSourceHandler h, int ms) {
        h.getChoiceModel(MODEL_TIMER).setValue(-1);
        h.getChoiceModel(MODEL_TIMER).setValue(ms);
    }

    private static void show(ToggleSourceHandler h, int ms) {
        HMIResourceLocator now = ((ResourceLocatorModelGUI)
            h.getResourceLocatorModel(MODEL_ICON)).getResourceLocator();
        stockIconId = now == null ? -1 : now.getResourceID();
        stockIconUri = now == null ? null : now.getResourceURI();
        boolean image = new File(ICON_PATH).exists();
        h.getResourceLocatorModel(MODEL_ICON).setResourceLocator(image ? -1 : ICON_FALLBACK, image ? ICON_PATH : null);
        shown = true;
        restartTimer(h, ms);
        Log.i(TAG, "source popup shows CarPlay");
    }

    /** The stock handler goes on from its own source; with a single one it would not set the icon. */
    private static void leave(ToggleSourceHandler h) {
        shown = false;
        h.getResourceLocatorModel(MODEL_ICON).setResourceLocator(stockIconId, stockIconUri);
    }
}
