/*
 * "CarPlay settings" entry in Connection manager -> Options (drawer 2500001) and
 * submenu screen 2500140 (cMOPTABOUTCARPLAY) with:
 *   1. Spatial Audio      (checkbox -> KEY_SPATIAL 1001, spatial=0|1, CMD_SPATIAL; external amp only)
 *   2. UpMix              (3-choice: Off | Normal | Intense -> KEY_UPMIX 1000, upmix=0..2, CMD_UPMIX; external amp only)
 *   3. CarPlay on Cluster (checkbox: On | Off -> KEY_ALTSCREEN 1002, altscreen=0|1, CMD_ALT_CFG)
 *   4. Position           (3-choice: Left | Center | Right -> KEY_ALT_LAYOUT 1004, alt_layout=0..2, CMD_ALT_CFG)
 *   5. Route Guidance     (checkbox: On | Off -> KEY_RGI_ENABLED 1005, rgi=0|1; unlocks rows 6..8)
 *   6. CarPlay Map Cards  (2-choice: Hide when guiding | Always show -> KEY_ALT_URL 1003, alt_url=0|1, CMD_ALT_CFG)
 *   7. Turn Preview       (2-choice: Always next turn | Straight arrow when far -> KEY_RGI_FAR 1006, rgi_far=0|1)
 *   8. Cockpit Turn Card  (2-choice: Always visible | Auto-hide when far -> KEY_RGI_VC 1007, rgi_vc=0|1)
 * Each row carries a native MMI Infoline hint shown on focus.
 *
 * Stored in the stock HMI persistence (IStorageAccess, namespace 1009) and flushed
 * to flash on every write through FlushValuesDict.register().
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.connectivity;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.core.AltScreenModule;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.framework.Log;
import com.luka.carplay.input.ConsoleKeyCarPlay;
import com.luka.carplay.input.CursorPad;
import com.luka.carplay.rgd.RouteGuidance;
import com.luka.carplay.tone.SoundControlUi;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.IDrawerContextConnectivity;
import de.audi.atip.hmi.event.EventDispatcher;
import de.audi.atip.hmi.event.RunnableEvent;
import de.audi.atip.hmi.model.ChoiceModel;
import de.audi.atip.hmi.model.HMIModel;
import de.audi.atip.hmi.model.listener.DefaultChoiceListener;
import de.audi.atip.hmi.view.HMIView;
import de.audi.atip.hmi.view.IDrawerController;
import de.audi.atip.hmi.view.Screen;
import de.audi.atip.interapp.audio.AmplifierListener;
import de.audi.atip.model.ConnectivityModelBank;
import de.audi.atip.storage.IStorageAccess;
import de.audi.tghu.connectivity.hmi.evohigh.ConnectivityScreenFactory;
import de.audi.tghu.connectivity.hmi.evohigh.FontFactory;
import de.audi.tghu.storage.FlushValuesDict;
import de.esolutions.hmi.widgets.audi.base.AbstractScreenWidget;
import de.esolutions.hmi.widgets.audi.base.AbstractWidget;
import de.esolutions.hmi.widgets.audi.base.widgets.AbstractWidgetController;
import de.esolutions.hmi.widgets.audi.evo.PropertyObject;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.AbstractRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.CompositeRendererHigh;
import de.esolutions.hmi.widgets.audi.base.StringUtility;
import de.esolutions.hmi.widgets.audi.evo.widgets.DrawerController;
import de.esolutions.hmi.widgets.audi.evo.widgets.LabelController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.InfolineController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.InfolineTimerController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MultiLineMenuItemController;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.util.List;

public final class CarPlaySettingsUi {
    private static final String TAG = "CarPlaySettings";
    private static final int NAMESPACE = 1009;     // the Sound app's own (WirelessChargingReminder: 1009/1)
    private static final int KEY_UPMIX       = 1000;
    private static final int KEY_SPATIAL     = 1001;
    private static final int KEY_ALTSCREEN   = 1002;
    private static final int KEY_ALT_URL     = 1003;
    private static final int KEY_ALT_LAYOUT  = 1004;
    private static final int KEY_RGI_ENABLED = 1005;
    private static final int KEY_RGI_FAR     = 1006;
    /* 1007 is reserved for rgi_vc (see the header).  Sound -> "Sound processing": the amplifier takes the command and forgets
     * it over a power cycle, and the stock tone app keeps no copy, so the choice lives here. */
    private static final int KEY_SOUND_PROCESSING = 1008;
    private static final int KEY_CURSOR_MAGNET    = 1009;
    private static final int KEY_WIRELESS_CARPLAY = 1010;
    private static final int KEY_USB_CARPLAY      = 1011;
    private static final int KEY_AUTO_CONNECT     = 1012;
    private static final int KEY_CONSOLE_KEYS     = 1013;
    private static final int KEY_TOUCHPAD_MODE    = 1014;
    private static final int KEY_BT_CARPLAY_GUARD = 1015;

    public static final int LEVEL_OFF = 0;
    public static final int LEVEL_NORMAL = 1;
    public static final int LEVEL_INTENSE = 2;
    private static final int NORMAL = LEVEL_NORMAL, COUNT = 3;
    public static final int CHOICE_OFF = 0;
    public static final int CHOICE_NORMAL = 1;
    public static final int CHOICE_INTENSE = 2;
    public static final int SPATIAL_OFF = 0;
    public static final int SPATIAL_ON = 1;
    private static final int SPATIAL_DEFAULT = SPATIAL_ON;

    public static final int ALTSCREEN_OFF = 0;
    public static final int ALTSCREEN_ON = 1;
    public static final int ALTSCREEN_DEFAULT = ALTSCREEN_ON;

    public static final int ALT_URL_MAP_WHEN_RGI = 0;
    public static final int ALT_URL_CARDS_ALWAYS = 1;
    public static final int ALT_URL_DEFAULT = ALT_URL_MAP_WHEN_RGI;

    public static final int ALT_LAYOUT_LEFT = 0;
    public static final int ALT_LAYOUT_CENTER = 1;
    public static final int ALT_LAYOUT_RIGHT = 2;
    public static final int ALT_LAYOUT_DEFAULT = ALT_LAYOUT_RIGHT;

    public static final int RGI_ENABLED_OFF = 0;
    public static final int RGI_ENABLED_ON = 1;
    public static final int RGI_ENABLED_DEFAULT = RGI_ENABLED_ON;

    public static final int RGI_FAR_NEXT = 0;
    public static final int RGI_FAR_STRAIGHT = 1;
    public static final int RGI_FAR_DEFAULT = RGI_FAR_NEXT;

    public static final int CURSOR_MAGNET_OFF = 0;
    public static final int CURSOR_MAGNET_ON = 1;
    public static final int CURSOR_MAGNET_DEFAULT = CURSOR_MAGNET_ON;

    public static final int WIRELESS_CARPLAY_DEFAULT = 1;
    public static final int USB_CARPLAY_DEFAULT      = 1;
    public static final int AUTO_CONNECT_DEFAULT     = 1;
    public static final int BT_CARPLAY_GUARD_DEFAULT = 1;

    public static final int CONSOLE_KEYS_OFF = 0;
    public static final int CONSOLE_KEYS_ON = 1;
    public static final int CONSOLE_KEYS_DEFAULT = CONSOLE_KEYS_ON;

    /* Touch-cursor build: what the MMI touchpad drives on the CarPlay screen (combo index). */
    public static final int TOUCHPAD_MODE_CURSOR = 0;   // free cursor, knob press clicks
    public static final int TOUCHPAD_MODE_DPAD = 1;     // swipe = focus movement (TouchpadController)
    public static final int TOUCHPAD_MODE_DEFAULT = TOUCHPAD_MODE_CURSOR;

    public static final String SETTINGS_FILE = "/tmp/carplay_settings"; // hook/audio/audio_hook.h (SPA_SETTINGS_FILE)

    public static final int MODEL_SPATIAL          = 2500500;     // module 25, index 500
    public static final int MODEL_UPMIX            = 2500501;     // module 25, index 501
    public static final int MODEL_ALTSCREEN        = 2500502;     // module 25, index 502
    public static final int MODEL_ALT_URL          = 2500503;     // module 25, index 503
    public static final int MODEL_ALT_LAYOUT       = 2500504;     // module 25, index 504
    public static final int MODEL_RGI_ENABLED      = 2500505;     // module 25, index 505
    public static final int MODEL_RGI_FAR          = 2500506;     // module 25, index 506
    public static final int MODEL_CURSOR_MAGNET    = 2500507;     // module 25, index 507
    public static final int MODEL_WIRELESS_CARPLAY = 2500508;     // module 25, index 508
    public static final int MODEL_USB_CARPLAY      = 2500509;     // module 25, index 509
    public static final int MODEL_AUTO_CONNECT     = 2500510;     // module 25, index 510
    public static final int MODEL_CONSOLE_KEYS     = 2500511;     // module 25, index 511
    public static final int MODEL_TOUCHPAD_MODE    = 2500512;     // module 25, index 512
    public static final int MODEL_BT_CARPLAY_GUARD = 2500513;     // module 25, index 513

    private static final int INDEX_SPATIAL          = MODEL_SPATIAL % 100000;
    private static final int INDEX_UPMIX            = MODEL_UPMIX % 100000;
    private static final int INDEX_ALTSCREEN        = MODEL_ALTSCREEN % 100000;
    private static final int INDEX_ALT_URL          = MODEL_ALT_URL % 100000;
    private static final int INDEX_ALT_LAYOUT       = MODEL_ALT_LAYOUT % 100000;
    private static final int INDEX_RGI_ENABLED      = MODEL_RGI_ENABLED % 100000;
    private static final int INDEX_RGI_FAR          = MODEL_RGI_FAR % 100000;
    private static final int INDEX_CURSOR_MAGNET    = MODEL_CURSOR_MAGNET % 100000;
    private static final int INDEX_WIRELESS_CARPLAY = MODEL_WIRELESS_CARPLAY % 100000;
    private static final int INDEX_USB_CARPLAY      = MODEL_USB_CARPLAY % 100000;
    private static final int INDEX_AUTO_CONNECT     = MODEL_AUTO_CONNECT % 100000;
    private static final int INDEX_CONSOLE_KEYS     = MODEL_CONSOLE_KEYS % 100000;
    private static final int INDEX_TOUCHPAD_MODE    = MODEL_TOUCHPAD_MODE % 100000;
    private static final int INDEX_BT_CARPLAY_GUARD = MODEL_BT_CARPLAY_GUARD % 100000;

    private static final int DRAWER_CM_OPT        = 2500001;
    private static final int SCREEN_ABOUT_CARPLAY = 2500140;
    private static final int EVENT_ABOUT_CARPLAY  = 2500228; // SMEventConnectivity.RD_CM_OPT_ABOUT_CAR_PLAY
    private static final int EVENT_WLAN_SETTINGS  = 2500073; // SMEventConnectivity.RD_CM_OPT_WLAN_SETTINGS

    private static final int INTERNAL_ID_OPT_CARPLAY      = 2500271;
    private static final int INTERNAL_ID_SPATIAL          = 2509910;
    private static final int INTERNAL_ID_UPMIX            = 2509911;
    private static final int INTERNAL_ID_ALTSCREEN        = 2509912;
    private static final int INTERNAL_ID_ALT_LAYOUT       = 2509913;
    private static final int INTERNAL_ID_RGI_ENABLED      = 2509914;
    private static final int INTERNAL_ID_ALT_URL          = 2509915;
    private static final int INTERNAL_ID_RGI_FAR          = 2509916;
    private static final int INTERNAL_ID_CURSOR_MAGNET    = 2509917;
    private static final int INTERNAL_ID_WIRELESS_CARPLAY = 2509918;
    private static final int INTERNAL_ID_USB_CARPLAY      = 2509919;
    private static final int INTERNAL_ID_AUTO_CONNECT     = 2509920;
    private static final int INTERNAL_ID_CONSOLE_KEYS     = 2509921;
    private static final int INTERNAL_ID_TOUCHPAD_MODE    = 2509922;
    private static final int INTERNAL_ID_BT_CARPLAY_GUARD = 2509923;
    private static final int INTERNAL_ID_SEC_CONNECTION   = 2509930;
    private static final int INTERNAL_ID_SEC_AUDIO        = 2509931;
    private static final int INTERNAL_ID_SEC_CLUSTER      = 2509932;
    private static final int INTERNAL_ID_SEC_CONTROLS     = 2509933;

    // HMIConnectivityEvoHigh string table slots 1500..1544 (text ids 2501500..2501544)
    public static final int TEXT_TITLE                  = 2501500;
    public static final int TEXT_SPATIAL                = 2501501;
    public static final int TEXT_SPATIAL_HINT           = 2501502;
    public static final int TEXT_UPMIX                  = 2501503;
    public static final int TEXT_UPMIX_OFF              = 2501504;
    public static final int TEXT_UPMIX_NORMAL           = 2501505;
    public static final int TEXT_UPMIX_INTENSE          = 2501506;
    public static final int TEXT_UPMIX_HINT             = 2501507;
    public static final int TEXT_ALTSCREEN              = 2501508;
    public static final int TEXT_ALTSCREEN_HINT         = 2501509;
    public static final int TEXT_ALT_LAYOUT             = 2501510;
    public static final int TEXT_ALT_LAYOUT_LEFT        = 2501511;
    public static final int TEXT_ALT_LAYOUT_CENTER      = 2501512;
    public static final int TEXT_ALT_LAYOUT_RIGHT       = 2501513;
    public static final int TEXT_ALT_LAYOUT_HINT        = 2501514;
    public static final int TEXT_RGI_ENABLED            = 2501515;
    public static final int TEXT_RGI_ENABLED_HINT       = 2501516;
    public static final int TEXT_ALT_URL                = 2501517;
    public static final int TEXT_ALT_URL_MAP_WHEN_RGI   = 2501518;
    public static final int TEXT_ALT_URL_CARDS_ALWAYS   = 2501519;
    public static final int TEXT_ALT_URL_HINT           = 2501520;
    public static final int TEXT_RGI_FAR                = 2501521;
    public static final int TEXT_RGI_FAR_NEXT           = 2501522;
    public static final int TEXT_RGI_FAR_STRAIGHT       = 2501523;
    public static final int TEXT_RGI_FAR_HINT           = 2501524;
    public static final int TEXT_CURSOR_MAGNET          = 2501525;
    public static final int TEXT_CURSOR_MAGNET_HINT     = 2501526;
    public static final int TEXT_WIRELESS_CARPLAY       = 2501527;
    public static final int TEXT_WIRELESS_CARPLAY_HINT  = 2501528;
    public static final int TEXT_USB_CARPLAY            = 2501529;
    public static final int TEXT_USB_CARPLAY_HINT       = 2501530;
    public static final int TEXT_AUTO_CONNECT           = 2501531;
    public static final int TEXT_AUTO_CONNECT_HINT      = 2501532;
    public static final int TEXT_CONSOLE_KEYS           = 2501533;
    public static final int TEXT_CONSOLE_KEYS_HINT      = 2501534;
    public static final int TEXT_TOUCHPAD_MODE          = 2501535;
    public static final int TEXT_TOUCHPAD_MODE_CURSOR   = 2501536;
    public static final int TEXT_TOUCHPAD_MODE_DPAD     = 2501537;
    public static final int TEXT_TOUCHPAD_MODE_HINT     = 2501538;
    public static final int TEXT_BT_CARPLAY_GUARD       = 2501539;
    public static final int TEXT_BT_CARPLAY_GUARD_HINT  = 2501540;
    public static final int TEXT_SECTION_CONNECTION     = 2501541;
    public static final int TEXT_SECTION_AUDIO          = 2501542;
    public static final int TEXT_SECTION_CLUSTER        = 2501543;
    public static final int TEXT_SECTION_CONTROLS       = 2501544;
    private static final int TEXT_LAST                  = TEXT_SECTION_CONTROLS;

    private static final String[] FALLBACK_TEXTS = new String[]{
        "CarPlay settings",
        "Spatial Audio",
        "Play multichannel 5.1 audio in supported apps",
        "UpMix",
        "Off",
        "Normal",
        "Intense",
        "Expand stereo audio into 5.1 surround sound",
        "Maps on Cluster",
        "Show CarPlay maps on the instrument cluster",
        "Maneuver Cards Position",
        "Left",
        "Center",
        "Right",
        "Choose where turn cards and arrival time appear on the map",
        "Route Guidance",
        "Show turn-by-turn directions on the cluster and Head-Up Display",
        "Map Cards during Guidance",
        "Hidden",
        "Shown",
        "Hide CarPlay turn cards on the map when Route Guidance is active",
        "Guidance Maneuver Preview",
        "Always next maneuver",
        "Follow road when far",
        "Show the next turn in advance, or a straight arrow until you get closer",
        "Cursor Snapping",
        "Gently snap the touchpad cursor onto CarPlay buttons and icons",
        "Wireless CarPlay",
        "Allow wireless CarPlay connections (first connected phone stays active)",
        "USB CarPlay",
        "Allow wired CarPlay over USB (uncheck to use USB for charging only)",
        "Auto-Connect CarPlay",
        "Automatically connect the last used iPhone when entering the vehicle",
        "Console Keys Open CarPlay",
        "Tap NAV, MEDIA, TEL or RADIO to jump to the matching CarPlay screen",
        "Touchpad Mode",
        "Cursor",
        "D-pad",
        "Move a cursor and press the knob to click, or swipe to move the selection",
        "CarPlay-Only Bluetooth",
        "Block Bluetooth audio and hands-free for CarPlay phones unless CarPlay is unavailable",
        "Connection",
        "Audio",
        "Cluster & Navigation",
        "Controls"
    };

    private static final int[] SUBMENU_BITMAPS = new int[]{39, 39, 39, 39};
    private static final int[] COMBO_BITMAPS = createComboBitmaps();

    private static volatile IFrameworkAccess fw;
    private static volatile int amplifier = -1;
    private static volatile ChoiceModel spatialModel;
    private static volatile ChoiceModel upmixModel;
    private static volatile ChoiceModel altScreenModel;
    private static volatile ChoiceModel altUrlModel;
    private static volatile ChoiceModel altLayoutModel;
    private static volatile ChoiceModel rgiEnabledModel;
    private static volatile ChoiceModel rgiFarModel;
    private static volatile ChoiceModel cursorMagnetModel;
    private static volatile ChoiceModel wirelessCarPlayModel;
    private static volatile ChoiceModel usbCarPlayModel;
    private static volatile ChoiceModel autoConnectModel;
    private static volatile ChoiceModel consoleKeysModel;
    private static volatile ChoiceModel touchpadModeModel;
    private static volatile ChoiceModel btCarPlayGuardModel;

    private static volatile MenuItemController spatialMenuItem;
    private static volatile MenuItemController upmixMenuItem;
    private static volatile MenuItemController altLayoutMenuItem;
    private static volatile MenuItemController altUrlMenuItem;
    private static volatile MenuItemController rgiFarMenuItem;
    private static volatile MenuItemController cursorMagnetMenuItem;

    private static volatile int pendingSpatial         = SPATIAL_DEFAULT;
    private static volatile int pendingUpmixChoice     = CHOICE_NORMAL;
    private static volatile int pendingAltScreen       = ALTSCREEN_DEFAULT;
    private static volatile int pendingAltUrl          = ALT_URL_DEFAULT;
    private static volatile int pendingAltLayout       = ALT_LAYOUT_DEFAULT;
    private static volatile int pendingRgiEnabled      = RGI_ENABLED_DEFAULT;
    private static volatile int pendingRgiFar          = RGI_FAR_DEFAULT;
    private static volatile int pendingCursorMagnet    = CURSOR_MAGNET_DEFAULT;
    private static volatile int pendingWirelessCarPlay = WIRELESS_CARPLAY_DEFAULT;
    private static volatile int pendingUsbCarPlay      = USB_CARPLAY_DEFAULT;
    private static volatile int pendingAutoConnect     = AUTO_CONNECT_DEFAULT;
    private static volatile int pendingConsoleKeys     = CONSOLE_KEYS_DEFAULT;
    private static volatile int pendingTouchpadMode    = TOUCHPAD_MODE_DEFAULT;
    private static volatile int pendingBtCarPlayGuard  = BT_CARPLAY_GUARD_DEFAULT;

    private static volatile int currentSpatial         = SPATIAL_DEFAULT;
    private static volatile int currentLevel           = LEVEL_NORMAL;
    private static volatile int currentAltScreen       = ALTSCREEN_DEFAULT;
    private static volatile int currentAltUrl          = ALT_URL_DEFAULT;
    private static volatile int currentAltLayout       = ALT_LAYOUT_DEFAULT;
    private static volatile int currentRgiEnabled      = RGI_ENABLED_DEFAULT;
    private static volatile int currentRgiFar          = RGI_FAR_DEFAULT;
    private static volatile int currentCursorMagnet    = CURSOR_MAGNET_DEFAULT;
    private static volatile int currentWirelessCarPlay = WIRELESS_CARPLAY_DEFAULT;
    private static volatile int currentUsbCarPlay      = USB_CARPLAY_DEFAULT;
    private static volatile int currentAutoConnect     = AUTO_CONNECT_DEFAULT;
    private static volatile int currentConsoleKeys     = CONSOLE_KEYS_DEFAULT;
    private static volatile int currentTouchpadMode    = TOUCHPAD_MODE_DEFAULT;
    private static volatile int currentBtCarPlayGuard  = BT_CARPLAY_GUARD_DEFAULT;

    private CarPlaySettingsUi() {}

    /** Map 3-state hook level (0..2) to 3-choice UI index (0=Off, 1=Normal, 2=Intense). */
    public static int levelToChoice(int level) {
        if (level <= LEVEL_OFF) return CHOICE_OFF;
        if (level >= LEVEL_INTENSE) return CHOICE_INTENSE;
        return CHOICE_NORMAL;
    }

    /** Map 3-choice UI index (0=Off, 1=Normal, 2=Intense) to 3-state hook level (0, 1, 2). */
    public static int choiceToLevel(int choice) {
        if (choice <= CHOICE_OFF) return LEVEL_OFF;
        if (choice >= CHOICE_INTENSE) return LEVEL_INTENSE;
        return LEVEL_NORMAL;
    }

    /** BASIC_2CH, BASIC_4CH, STANDARD_6CH: the head unit's internal amplifier, stereo route only. */
    public static boolean internalAmp(int type) {
        return type == 1 || type == 2 || type == 3;
    }

    /** Unknown (-1), audio management (0), and internal amps cannot enable these controls.
     *  Neither can a unit whose hook was told to bypass: the rows would store values and send
     *  commands that change nothing in the sound. */
    public static boolean available() {
        return amplifier > 3 && hookProcessesAudio();
    }

    /** The startup script the installer writes; its AUDIO_EXTERNAL_AMP line is the hook's
     *  hardware policy (hook/audio/audio_hook.c, spa_audio_config_init_once). */
    public static final String STARTUP_FILE = "/mnt/app/root/hooks/carplay_startup.sh";
    /** -1 = not read yet, 0 = the hook bypasses all sample processing, 1 = it processes. */
    private static volatile int hookPolicy = -1;

    private static boolean hookProcessesAudio() {
        int policy = hookPolicy;
        if (policy < 0) {
            policy = readHookPolicy(STARTUP_FILE) ? 1 : 0;
            hookPolicy = policy;
            if (policy == 0) Log.w(TAG, "hook amplifier policy is bypass (" + STARTUP_FILE
                + "); audio controls stay disabled");
        }
        return policy == 1;
    }

    /** The hook's own reading of the line: only "=1" turns processing on, a missing line is
     *  bypass.  The runtime AmplifierListener and the installer's one-time E2P read can
     *  disagree (a slow RCC at install time leaves 0 on a B&amp;O car); the hook obeys the
     *  script, so the menu must too.  An unreadable script proves nothing: amplifier alone. */
    public static boolean readHookPolicy(String path) {
        FileInputStream in = null;
        try {
            in = new FileInputStream(path);
            byte[] buf = new byte[65536];
            int n = 0, r;
            while (n < buf.length && (r = in.read(buf, n, buf.length - n)) > 0) n += r;
            String text = new String(buf, 0, n, "ISO-8859-1");
            String key = "export AUDIO_EXTERNAL_AMP=";
            int at = text.startsWith(key) ? 0 : text.indexOf("\n" + key);
            if (at < 0) return false;
            at = text.indexOf('=', at) + 1;
            return at < text.length() && text.charAt(at) == '1';
        } catch (Throwable t) {
            return true;
        } finally {
            try { if (in != null) in.close(); } catch (Throwable t) { /* nothing to do */ }
        }
    }

    public static boolean isAltScreenEnabled() {
        return currentAltScreen == ALTSCREEN_ON;
    }

    public static int getAltUrlMode() {
        return currentAltUrl;
    }

    public static int getAltLayout() {
        return currentAltLayout;
    }

    public static boolean isRgiEnabled() {
        return currentRgiEnabled == RGI_ENABLED_ON;
    }

    public static boolean isRgiFarStraight() {
        return currentRgiFar == RGI_FAR_STRAIGHT;
    }

    public static boolean isCursorMagnetEnabled() {
        return currentCursorMagnet == CURSOR_MAGNET_ON;
    }

    public static boolean isWirelessCarPlayEnabled() {
        return currentWirelessCarPlay != 0;
    }

    public static boolean isUsbCarPlayEnabled() {
        return currentUsbCarPlay != 0;
    }

    public static boolean isAutoConnectEnabled() {
        return currentAutoConnect != 0;
    }

    public static boolean isBtCarPlayGuardEnabled() {
        return currentBtCarPlayGuard != 0;
    }

    public static boolean isConsoleKeysEnabled() {
        return currentConsoleKeys == CONSOLE_KEYS_ON;
    }

    /** True when the MMI touchpad should drive the cursor; false = DPAD focus movement. */
    public static boolean isTouchpadCursorMode() {
        return currentTouchpadMode == TOUCHPAD_MODE_CURSOR;
    }

    public static boolean sendCursorMagnetToHook() {
        return CarplayBus.getInstance().sendBinary(
            CarplayBus.CMD_CURSOR_MAGNET, new byte[]{(byte) currentCursorMagnet});
    }

    /** Send active AltScreen enable, URL policy, and card placement to the C hook. */
    public static boolean sendAltConfigToHook() {
        byte[] payload = new byte[]{
            (byte) currentAltScreen,
            (byte) currentAltUrl,
            (byte) currentAltLayout
        };
        return CarplayBus.getInstance().sendBinary(CarplayBus.CMD_ALT_CFG, payload);
    }

    /** HMI boot (CarPlayApp.startTransport): stored settings -> /tmp files and UI models. Never throws. */
    public static void boot(IFrameworkAccess framework) {
        try {
            fw = framework;
            try {
                FlushValuesDict.register(NAMESPACE, KEY_UPMIX);
                FlushValuesDict.register(NAMESPACE, KEY_SPATIAL);
                FlushValuesDict.register(NAMESPACE, KEY_ALTSCREEN);
                FlushValuesDict.register(NAMESPACE, KEY_ALT_URL);
                FlushValuesDict.register(NAMESPACE, KEY_ALT_LAYOUT);
                FlushValuesDict.register(NAMESPACE, KEY_RGI_ENABLED);
                FlushValuesDict.register(NAMESPACE, KEY_RGI_FAR);
                FlushValuesDict.register(NAMESPACE, KEY_SOUND_PROCESSING);
                FlushValuesDict.register(NAMESPACE, KEY_CURSOR_MAGNET);
                FlushValuesDict.register(NAMESPACE, KEY_WIRELESS_CARPLAY);
                FlushValuesDict.register(NAMESPACE, KEY_USB_CARPLAY);
                FlushValuesDict.register(NAMESPACE, KEY_AUTO_CONNECT);
                FlushValuesDict.register(NAMESPACE, KEY_CONSOLE_KEYS);
                FlushValuesDict.register(NAMESPACE, KEY_TOUCHPAD_MODE);
                FlushValuesDict.register(NAMESPACE, KEY_BT_CARPLAY_GUARD);
            } catch (Throwable t) {
                Log.w(TAG, "flush key not registered: " + t);
            }
            try {
                framework.getBundleCxt().registerService(AmplifierListener.class.getName(), new AmplifierListener() {
                    public void updateAmplifier(int type) {
                        amplifier = type;
                        SoundControlUi.updateAmplifier(type);
                        requestAudioRowsEnabledState();
                        Log.i(TAG, "amplifier " + type + (available() ? " (audio controls enabled)" : " (audio controls disabled)"));
                    }
                }, null);
            } catch (Throwable t) {
                Log.w(TAG, "amplifier not watched, audio controls remain disabled until detected: " + t);
            }
            currentLevel = read();
            currentSpatial = readSpatial();
            currentAltScreen = readBounded(KEY_ALTSCREEN, ALTSCREEN_DEFAULT, 0, 1);
            currentAltUrl = readBounded(KEY_ALT_URL, ALT_URL_DEFAULT, 0, 1);
            currentAltLayout = readBounded(KEY_ALT_LAYOUT, ALT_LAYOUT_DEFAULT, 0, 2);
            currentRgiEnabled = readBounded(KEY_RGI_ENABLED, RGI_ENABLED_DEFAULT, 0, 1);
            currentRgiFar = readBounded(KEY_RGI_FAR, RGI_FAR_DEFAULT, 0, 1);
            currentCursorMagnet = readBounded(KEY_CURSOR_MAGNET, CURSOR_MAGNET_DEFAULT, 0, 1);
            currentWirelessCarPlay = readBounded(KEY_WIRELESS_CARPLAY, WIRELESS_CARPLAY_DEFAULT, 0, 1);
            currentUsbCarPlay = readBounded(KEY_USB_CARPLAY, USB_CARPLAY_DEFAULT, 0, 1);
            currentAutoConnect = readBounded(KEY_AUTO_CONNECT, AUTO_CONNECT_DEFAULT, 0, 1);
            currentConsoleKeys = readBounded(KEY_CONSOLE_KEYS, CONSOLE_KEYS_DEFAULT, 0, 1);
            currentTouchpadMode = readBounded(KEY_TOUCHPAD_MODE, TOUCHPAD_MODE_DEFAULT, 0, 1);
            currentBtCarPlayGuard = readBounded(KEY_BT_CARPLAY_GUARD, BT_CARPLAY_GUARD_DEFAULT, 0, 1);
            writeSettingsFile();
            show(currentSpatial, levelToChoice(currentLevel));
            showAltScreen(currentAltScreen);
            showAltUrl(currentAltUrl);
            showAltLayout(currentAltLayout);
            showRgiEnabled(currentRgiEnabled);
            showRgiFar(currentRgiFar);
            showCursorMagnet(currentCursorMagnet);
            showWirelessCarPlay(currentWirelessCarPlay);
            showUsbCarPlay(currentUsbCarPlay);
            showAutoConnect(currentAutoConnect);
            showConsoleKeys(currentConsoleKeys);
            showTouchpadMode(currentTouchpadMode);
            showBtCarPlayGuard(currentBtCarPlayGuard);
            try {
                if (currentConsoleKeys == CONSOLE_KEYS_ON && CarPlayApp.isActive()) ConsoleKeyCarPlay.install(fw);
                else ConsoleKeyCarPlay.uninstall(fw);
            } catch (Throwable t) { Log.w(TAG, "console keys boot sync: " + t); }
            if (CarPlayApp.TOUCH_CURSOR_ENABLED) {
                CursorPad.setCvMagnetEnabled(currentCursorMagnet == CURSOR_MAGNET_ON);
                sendCursorMagnetToHook();
                CursorPad.touchpadModeChanged();
            }
            syncMenuEnabledStates();
            sendAltConfigToHook();
            Log.i(TAG, "boot level=" + currentLevel + " (choice=" + levelToChoice(currentLevel)
                + "), spatial=" + currentSpatial + ", altscreen=" + currentAltScreen
                + ", alt_url=" + currentAltUrl + ", alt_layout=" + currentAltLayout
                + ", rgi=" + currentRgiEnabled + ", rgi_far=" + currentRgiFar
                + ", cursor_magnet=" + currentCursorMagnet
                + ", console_keys=" + currentConsoleKeys
                + ", touchpad_mode=" + (currentTouchpadMode == TOUCHPAD_MODE_CURSOR ? "cursor" : "dpad"));
        } catch (Throwable t) {
            Log.w(TAG, "boot failed: " + t);
        }
    }

    /** The user picked a 3-choice option (0=Off, 1=Normal, 2=Intense) in the UpMix combo box. */
    public static void selectChoice(int choice) {
        select(choiceToLevel(choice));
    }

    /** The user picked a level (0..2) for UpMix (HMI thread). */
    public static void select(int level) {
        if (level < 0 || level >= COUNT) return;
        currentLevel = level;
        storeKey(KEY_UPMIX, level);
        writeSettingsFile();
        boolean sent = CarplayBus.getInstance().sendBinary(CarplayBus.CMD_UPMIX, new byte[]{(byte) level});
        Log.i(TAG, "selected upmix " + level + (sent ? "" : " (bus down: the hook takes it from the file at its next start)"));
    }

    /** The user toggled Spatial Audio (0=Off, 1=On) in the CarPlay settings checkbox (HMI thread). */
    public static void selectSpatial(int enable) {
        if (enable != SPATIAL_OFF && enable != SPATIAL_ON) return;
        currentSpatial = enable;
        storeKey(KEY_SPATIAL, enable);
        writeSettingsFile();
        boolean sent = CarplayBus.getInstance().sendBinary(CarplayBus.CMD_SPATIAL, new byte[]{(byte) enable});
        Log.i(TAG, "selected spatial " + enable + (sent ? "" : " (bus down: the hook takes it from the file at its next start)"));
    }

    /** The user toggled CarPlay on Cluster (0=Off, 1=On). */
    public static void selectAltScreen(int enable) {
        if (enable != ALTSCREEN_OFF && enable != ALTSCREEN_ON) return;
        currentAltScreen = enable;
        storeKey(KEY_ALTSCREEN, enable);
        writeSettingsFile();
        syncMenuEnabledStates();
        boolean sent = sendAltConfigToHook();
        AltScreenModule.onSettingsChanged();
        Log.i(TAG, "selected altscreen " + enable + (sent ? "" : " (bus down)"));
    }

    /** The user picked CarPlay Map Cards policy (0=Hide when guiding, 1=Always show). */
    public static void selectAltUrl(int mode) {
        if (mode != ALT_URL_MAP_WHEN_RGI && mode != ALT_URL_CARDS_ALWAYS) return;
        currentAltUrl = mode;
        storeKey(KEY_ALT_URL, mode);
        writeSettingsFile();
        boolean sent = sendAltConfigToHook();
        Log.i(TAG, "selected alt_url " + mode + (sent ? "" : " (bus down)"));
    }

    /** The user picked Position (0=Left, 1=Center, 2=Right). */
    public static void selectAltLayout(int layout) {
        if (layout < ALT_LAYOUT_LEFT || layout > ALT_LAYOUT_RIGHT) return;
        currentAltLayout = layout;
        storeKey(KEY_ALT_LAYOUT, layout);
        writeSettingsFile();
        boolean sent = sendAltConfigToHook();
        Log.i(TAG, "selected alt_layout " + layout + (sent ? "" : " (bus down)"));
    }

    /** The user toggled Route Guidance (0=Off, 1=On), unlocking/locking the RGI sub-settings. */
    public static void selectRgiEnabled(int enable) {
        if (enable != RGI_ENABLED_OFF && enable != RGI_ENABLED_ON) return;
        currentRgiEnabled = enable;
        storeKey(KEY_RGI_ENABLED, enable);
        writeSettingsFile();
        syncMenuEnabledStates();
        RouteGuidance.onRgiSettingsChanged();
        AltScreenModule.onSettingsChanged();
        Log.i(TAG, "selected rgi " + enable);
    }

    /** The user picked Guidance Maneuver Preview (0=Always next maneuver, 1=Follow road when far). */
    public static void selectRgiFar(int mode) {
        if (mode != RGI_FAR_NEXT && mode != RGI_FAR_STRAIGHT) return;
        currentRgiFar = mode;
        storeKey(KEY_RGI_FAR, mode);
        writeSettingsFile();
        RouteGuidance.onRgiSettingsChanged();
        Log.i(TAG, "selected rgi_far " + mode);
    }

    /** The user toggled Cursor Snapping (Tier 2 CV magnetism: 1=On default, 0=Off). */
    public static void selectCursorMagnet(int enable) {
        if (enable != CURSOR_MAGNET_OFF && enable != CURSOR_MAGNET_ON) return;
        currentCursorMagnet = enable;
        storeKey(KEY_CURSOR_MAGNET, enable);
        writeSettingsFile();
        CursorPad.setCvMagnetEnabled(enable == CURSOR_MAGNET_ON);
        boolean sent = sendCursorMagnetToHook();
        Log.i(TAG, "selected cursor_magnet " + enable + (sent ? "" : " (bus down)"));
    }

    public static void selectWirelessCarPlay(int enable) {
        int v = enable != 0 ? 1 : 0;
        currentWirelessCarPlay = v;
        storeKey(KEY_WIRELESS_CARPLAY, v);
        writeSettingsFile();
        try { CarPlayBtProfileGuard.onSettingsChanged(); } catch (Throwable t) { /* ignore */ }
        Log.i(TAG, "selected wireless_carplay " + v);
    }

    public static void selectUsbCarPlay(int enable) {
        int v = enable != 0 ? 1 : 0;
        currentUsbCarPlay = v;
        storeKey(KEY_USB_CARPLAY, v);
        writeSettingsFile();
        Log.i(TAG, "selected usb_carplay " + v);
    }

    public static void selectAutoConnect(int enable) {
        int v = enable != 0 ? 1 : 0;
        currentAutoConnect = v;
        storeKey(KEY_AUTO_CONNECT, v);
        writeSettingsFile();
        Log.i(TAG, "selected auto_connect " + v);
    }

    public static void selectBtCarPlayGuard(int enable) {
        int v = enable != 0 ? 1 : 0;
        currentBtCarPlayGuard = v;
        storeKey(KEY_BT_CARPLAY_GUARD, v);
        writeSettingsFile();
        try { CarPlayBtProfileGuard.onSettingsChanged(); } catch (Throwable t) { /* ignore */ }
        Log.i(TAG, "selected bt_carplay_guard " + v);
    }

    /** The user picked the Touchpad Mode (0=Cursor, 1=D-pad).  Applies to the running session. */
    public static void selectTouchpadMode(int mode) {
        if (mode != TOUCHPAD_MODE_CURSOR && mode != TOUCHPAD_MODE_DPAD) return;
        currentTouchpadMode = mode;
        storeKey(KEY_TOUCHPAD_MODE, mode);
        try { CursorPad.touchpadModeChanged(); }
        catch (Throwable t) { Log.w(TAG, "touchpad mode sync: " + t); }
        syncMenuEnabledStates();
        Log.i(TAG, "selected touchpad_mode " + (mode == TOUCHPAD_MODE_CURSOR ? "cursor" : "dpad"));
    }

    /** The user toggled the console hard-key -> CarPlay mapping (0=Off, 1=On). */
    public static void selectConsoleKeys(int enable) {
        if (enable != CONSOLE_KEYS_OFF && enable != CONSOLE_KEYS_ON) return;
        currentConsoleKeys = enable;
        storeKey(KEY_CONSOLE_KEYS, enable);
        try {
            if (enable == CONSOLE_KEYS_ON && CarPlayApp.isActive()) ConsoleKeyCarPlay.install(fw);
            else ConsoleKeyCarPlay.uninstall(fw);
        } catch (Throwable t) { Log.w(TAG, "console keys sync: " + t); }
        Log.i(TAG, "selected console keys " + enable);
    }

    static void syncMenuEnabledStates() {
        try {
            boolean clusterOn = (currentAltScreen == ALTSCREEN_ON);
            boolean rgiOn = (currentRgiEnabled == RGI_ENABLED_ON);
            MenuItemController layoutItem = altLayoutMenuItem;
            if (layoutItem != null) layoutItem.setEnabled(clusterOn);
            MenuItemController urlItem = altUrlMenuItem;
            if (urlItem != null) urlItem.setEnabled(clusterOn && rgiOn);
            MenuItemController farItem = rgiFarMenuItem;
            if (farItem != null) farItem.setEnabled(rgiOn);
            /* Cursor Snapping only means something while the pad drives the cursor. */
            MenuItemController magnetItem = cursorMagnetMenuItem;
            if (magnetItem != null) magnetItem.setEnabled(currentTouchpadMode == TOUCHPAD_MODE_CURSOR);
        } catch (Throwable t) { /* ignore */ }
    }

    /** Amplifier callbacks may arrive outside the HMI event thread. Read the latest
     * state when dispatched so queued notifications cannot restore stale availability. */
    static void requestAudioRowsEnabledState() {
        try {
            if (spatialMenuItem == null && upmixMenuItem == null) return;
            IFrameworkAccess f = fw;
            if (f == null || f.getHMIService() == null) return;
            EventDispatcher dispatcher = f.getHMIService().getEventDispatcher();
            if (dispatcher == null) return;
            if (dispatcher.isDispatchThread()) {
                syncAudioRowsEnabledState();
            } else {
                dispatcher.postEvent(new RunnableEvent(new Runnable() {
                    public void run() { syncAudioRowsEnabledState(); }
                }));
            }
        } catch (Throwable t) {
            Log.w(TAG, "audio controls update could not be scheduled: " + t);
        }
    }

    /** HMI thread only. Native disabled controls retain their value, focus and bindings. */
    static void syncAudioRowsEnabledState() {
        try {
            boolean enabled = available();
            MenuItemController spatial = spatialMenuItem;
            MenuItemController upmix = upmixMenuItem;
            if (spatial != null) spatial.setEnabled(enabled);
            if (upmix != null) upmix.setEnabled(enabled);
        } catch (Throwable t) {
            Log.w(TAG, "audio controls update failed: " + t);
        }
    }

    /** Sound processing as the owner left it: 1 = on (the amplifier's own default), 0 = off. */
    public static int storedSoundProcessing() {
        return readBounded(KEY_SOUND_PROCESSING, 1, 0, 1);
    }

    public static void storeSoundProcessing(int on) {
        storeKey(KEY_SOUND_PROCESSING, on != 0 ? 1 : 0);
    }

    private static void storeKey(int key, int val) {
        try {
            IFrameworkAccess f = fw;
            if (f != null) f.getStorageMgr().setInt(NAMESPACE, key, val);
            else Log.w(TAG, "key " + key + " not stored: no framework yet");
        } catch (Throwable t) {
            Log.w(TAG, "store key " + key + " failed: " + t);
        }
    }

    private static int read() {
        return readBounded(KEY_UPMIX, NORMAL, 0, COUNT - 1);
    }

    private static int readSpatial() {
        return readBounded(KEY_SPATIAL, SPATIAL_DEFAULT, 0, 1);
    }

    private static int readBounded(int key, int def, int min, int max) {
        try {
            IFrameworkAccess f = fw;
            IStorageAccess s = f != null ? f.getStorageMgr() : null;
            int v = s != null ? s.getInt(NAMESPACE, key, def) : def;
            return (v >= min && v <= max) ? v : def;
        } catch (Throwable t) {
            return def;
        }
    }

    /** Format /tmp/carplay_settings as PPS-style key=value lines. */
    public static String formatSettings(int spatial, int upmix, int altscreen, int altUrl,
                                        int altLayout, int rgiEnabled, int rgiFar) {
        return "spatial=" + spatial
             + "\nupmix=" + upmix
             + "\naltscreen=" + altscreen
             + "\nalt_url=" + altUrl
             + "\nalt_layout=" + altLayout
             + "\nrgi=" + rgiEnabled
             + "\nrgi_far=" + rgiFar + "\n";
    }

    public static String formatSettings(int spatial, int upmix) {
        return "spatial=" + spatial + "\nupmix=" + upmix + "\n";
    }

    private static void writeSettingsFile() {
        String content = formatSettings(currentSpatial, currentLevel, currentAltScreen,
            currentAltUrl, currentAltLayout, currentRgiEnabled, currentRgiFar)
            + "cursor_magnet=" + currentCursorMagnet + "\n"
            + "wireless_carplay=" + currentWirelessCarPlay + "\n"
            + "usb_carplay=" + currentUsbCarPlay + "\n"
            + "auto_connect=" + currentAutoConnect + "\n"
            + "bt_carplay_guard=" + currentBtCarPlayGuard + "\n";
        byte[] bytes;
        try {
            bytes = content.getBytes("UTF-8");
        } catch (Throwable t) {
            Log.w(TAG, "cannot encode " + SETTINGS_FILE + ": " + t);
            return;
        }
        java.io.File tmp = new java.io.File(SETTINGS_FILE + ".tmp");
        java.io.File dst = new java.io.File(SETTINGS_FILE);
        FileOutputStream out = null;
        try {
            out = new FileOutputStream(tmp);
            out.write(bytes);
            out.flush();
            out.close();
            out = null;
            if (tmp.renameTo(dst)) {
                return;
            }
        } catch (Throwable t) {
            Log.w(TAG, "atomic write " + tmp + " failed: " + t);
        } finally {
            try { if (out != null) out.close(); } catch (Throwable t) { /* ignore */ }
        }
        try {
            out = new FileOutputStream(dst);
            out.write(bytes);
            out.flush();
        } catch (Throwable t) {
            Log.w(TAG, "cannot write " + SETTINGS_FILE + ": " + t);
        } finally {
            try { if (out != null) out.close(); } catch (Throwable t) { /* nothing to do */ }
        }
    }

    private static int[] createComboBitmaps() {
        int[] b = new int[44];
        for (int i = 0; i < 42; i++) b[i] = 127;
        b[42] = 129;
        b[43] = 332;
        return b;
    }

    public static ConnectivityModelBank newBank() { return new Bank(); }

    public static ConnectivityScreenFactory newFactory(IFrameworkAccess fw) { return new Factory(fw); }

    /** Reflect active Spatial Audio (0/1) and UpMix choice (0..2) in the UI models. */
    public static void show(int spatial, int upmixChoice) {
        showSpatial(spatial);
        showUpmixChoice(upmixChoice);
    }

    public static void showSpatial(int spatial) {
        try {
            int v = spatial != 0 ? 1 : 0;
            pendingSpatial = v;
            ChoiceModel m = spatialModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showUpmixChoice(int choice) {
        try {
            int c = (choice >= 0 && choice <= 2) ? choice : 1;
            pendingUpmixChoice = c;
            ChoiceModel m = upmixModel;
            if (m != null) m.setValue(c);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showAltScreen(int enable) {
        try {
            int v = enable != 0 ? 1 : 0;
            pendingAltScreen = v;
            ChoiceModel m = altScreenModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showAltUrl(int mode) {
        try {
            int v = mode != 0 ? 1 : 0;
            pendingAltUrl = v;
            ChoiceModel m = altUrlModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showAltLayout(int layout) {
        try {
            int v = (layout >= 0 && layout <= 2) ? layout : ALT_LAYOUT_DEFAULT;
            pendingAltLayout = v;
            ChoiceModel m = altLayoutModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showRgiEnabled(int enable) {
        try {
            int v = enable != 0 ? 1 : 0;
            pendingRgiEnabled = v;
            ChoiceModel m = rgiEnabledModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showRgiFar(int mode) {
        try {
            int v = mode != 0 ? 1 : 0;
            pendingRgiFar = v;
            ChoiceModel m = rgiFarModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showCursorMagnet(int enable) {
        try {
            int v = enable != 0 ? 1 : 0;
            pendingCursorMagnet = v;
            ChoiceModel m = cursorMagnetModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showWirelessCarPlay(int enable) {
        try {
            int v = enable != 0 ? 1 : 0;
            pendingWirelessCarPlay = v;
            ChoiceModel m = wirelessCarPlayModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showUsbCarPlay(int enable) {
        try {
            int v = enable != 0 ? 1 : 0;
            pendingUsbCarPlay = v;
            ChoiceModel m = usbCarPlayModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showAutoConnect(int enable) {
        try {
            int v = enable != 0 ? 1 : 0;
            pendingAutoConnect = v;
            ChoiceModel m = autoConnectModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showConsoleKeys(int enable) {
        try {
            int v = enable != 0 ? 1 : 0;
            pendingConsoleKeys = v;
            ChoiceModel m = consoleKeysModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showTouchpadMode(int mode) {
        try {
            int v = mode == TOUCHPAD_MODE_DPAD ? TOUCHPAD_MODE_DPAD : TOUCHPAD_MODE_CURSOR;
            pendingTouchpadMode = v;
            ChoiceModel m = touchpadModeModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showBtCarPlayGuard(int enable) {
        try {
            int v = enable != 0 ? 1 : 0;
            pendingBtCarPlayGuard = v;
            ChoiceModel m = btCarPlayGuardModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    static final class Bank extends ConnectivityModelBank {
        private static final int[] EXTRA_MODELS = new int[]{
            MODEL_SPATIAL, MODEL_UPMIX, MODEL_ALTSCREEN, MODEL_ALT_URL,
            MODEL_ALT_LAYOUT, MODEL_RGI_ENABLED, MODEL_RGI_FAR, MODEL_CURSOR_MAGNET,
            MODEL_WIRELESS_CARPLAY, MODEL_USB_CARPLAY, MODEL_AUTO_CONNECT, MODEL_CONSOLE_KEYS,
            MODEL_TOUCHPAD_MODE, MODEL_BT_CARPLAY_GUARD
        };

        Bank() {
            int need = INDEX_BT_CARPLAY_GUARD + 1;
            if (this.models.length < need) {
                HMIModel[] grown = new HMIModel[need];
                System.arraycopy(this.models, 0, grown, 0, this.models.length);
                this.models = grown;
            }
            int origLen = this.modelIDs.length;
            int[] ids = new int[origLen + EXTRA_MODELS.length];
            System.arraycopy(this.modelIDs, 0, ids, 0, origLen);
            for (int k = 0; k < EXTRA_MODELS.length; k++) {
                ids[origLen + k] = EXTRA_MODELS[k];
            }
            this.modelIDs = ids;
        }

        protected synchronized void createModel(int i) {
            if (i == INDEX_SPATIAL) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_SPATIAL);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            if (!available()) return;
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            selectSpatial(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingSpatial);
                this.models[i] = m;
                spatialModel = m;
                return;
            }
            if (i == INDEX_UPMIX) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_UPMIX);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            if (!available()) return;
                            m.setValue(value);
                            selectChoice(value);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingUpmixChoice);
                this.models[i] = m;
                upmixModel = m;
                return;
            }
            if (i == INDEX_ALTSCREEN) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_ALTSCREEN);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            selectAltScreen(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingAltScreen);
                this.models[i] = m;
                altScreenModel = m;
                return;
            }
            if (i == INDEX_ALT_URL) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_ALT_URL);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            selectAltUrl(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingAltUrl);
                this.models[i] = m;
                altUrlModel = m;
                return;
            }
            if (i == INDEX_ALT_LAYOUT) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_ALT_LAYOUT);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = (value >= 0 && value <= 2) ? value : ALT_LAYOUT_DEFAULT;
                            m.setValue(v);
                            selectAltLayout(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingAltLayout);
                this.models[i] = m;
                altLayoutModel = m;
                return;
            }
            if (i == INDEX_RGI_ENABLED) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_RGI_ENABLED);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            selectRgiEnabled(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingRgiEnabled);
                this.models[i] = m;
                rgiEnabledModel = m;
                return;
            }
            if (i == INDEX_RGI_FAR) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_RGI_FAR);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            selectRgiFar(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingRgiFar);
                this.models[i] = m;
                rgiFarModel = m;
                return;
            }
            if (i == INDEX_CURSOR_MAGNET) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_CURSOR_MAGNET);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            selectCursorMagnet(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingCursorMagnet);
                this.models[i] = m;
                cursorMagnetModel = m;
                return;
            }
            if (i == INDEX_WIRELESS_CARPLAY) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_WIRELESS_CARPLAY);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            selectWirelessCarPlay(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingWirelessCarPlay);
                this.models[i] = m;
                wirelessCarPlayModel = m;
                return;
            }
            if (i == INDEX_USB_CARPLAY) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_USB_CARPLAY);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            selectUsbCarPlay(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingUsbCarPlay);
                this.models[i] = m;
                usbCarPlayModel = m;
                return;
            }
            if (i == INDEX_AUTO_CONNECT) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_AUTO_CONNECT);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            selectAutoConnect(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingAutoConnect);
                this.models[i] = m;
                autoConnectModel = m;
                return;
            }
            if (i == INDEX_CONSOLE_KEYS) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_CONSOLE_KEYS);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            selectConsoleKeys(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingConsoleKeys);
                this.models[i] = m;
                consoleKeysModel = m;
                return;
            }
            if (i == INDEX_TOUCHPAD_MODE) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_TOUCHPAD_MODE);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = value == TOUCHPAD_MODE_DPAD ? TOUCHPAD_MODE_DPAD : TOUCHPAD_MODE_CURSOR;
                            m.setValue(v);
                            selectTouchpadMode(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingTouchpadMode);
                this.models[i] = m;
                touchpadModeModel = m;
                return;
            }
            if (i == INDEX_BT_CARPLAY_GUARD) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_BT_CARPLAY_GUARD);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            selectBtCarPlayGuard(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingBtCarPlayGuard);
                this.models[i] = m;
                btCarPlayGuardModel = m;
                return;
            }
            super.createModel(i);
        }
    }

    static final class Factory extends ConnectivityScreenFactory {
        Factory(IFrameworkAccess fw) { super(fw); }

        public IDrawerController[] getOptionDrawers(int terminal) {
            IDrawerController[] drawers = super.getOptionDrawers(terminal);
            if (drawers != null) {
                for (int i = 0; i < drawers.length; i++) {
                    if (drawers[i] instanceof DrawerController
                            && ((DrawerController) drawers[i]).getID() == DRAWER_CM_OPT) {
                        try { patchOptionDrawer((DrawerController) drawers[i], terminal); }
                        catch (Throwable t) { /* leave stock drawer on error */ }
                    }
                }
            }
            return drawers;
        }

        protected Screen createScreen(int id, int terminal) {
            Screen s = super.createScreen(id, terminal);
            if (id == SCREEN_ABOUT_CARPLAY) {
                try { buildCarPlaySettingsScreen(s, terminal); }
                catch (Throwable t) { Log.w(TAG, "settings screen construction failed: " + t); }
            } else if (id == SmartphoneTransportIcons.SCREEN_CM_MAIN) {
                try { SmartphoneTransportIcons.install(s); }
                catch (Throwable t) { Log.w(TAG, "cMMAIN transport icons failed: " + t); }
            }
            return s;
        }

        public String getText(int id) {
            String s = super.getText(id);
            if ((s == null || s.length() == 0) && id >= TEXT_TITLE && id <= TEXT_LAST) {
                return FALLBACK_TEXTS[id - TEXT_TITLE];
            }
            return s;
        }

        public int getTextStatus(int id) {
            int st = super.getTextStatus(id);
            if (st == 0 && id >= TEXT_TITLE && id <= TEXT_LAST) {
                return 8;
            }
            return st;
        }

        private void patchOptionDrawer(DrawerController drawer, int terminal) {
            Object main = drawer.getDrawerMain();
            if (!(main instanceof AbstractWidgetController)) return;
            AbstractWidgetController mainCtrl = (AbstractWidgetController) main;
            if (mainCtrl.getChildrenSize() == 0) return;
            AbstractWidget first = mainCtrl.getChild(0);
            if (!(first instanceof MenuController)) return;
            MenuController menu = (MenuController) first;

            MenuItemController oldCarPlayItem = null;
            MenuItemController refSubmenuItem = null;
            List children = menu.getChildren();
            for (int i = 0; i < children.size(); i++) {
                Object child = children.get(i);
                if (child instanceof MenuItemController) {
                    MenuItemController mi = (MenuItemController) child;
                    if (mi.getEvent() == EVENT_ABOUT_CARPLAY) {
                        oldCarPlayItem = mi;
                    } else if (mi.getEvent() == EVENT_WLAN_SETTINGS) {
                        refSubmenuItem = mi;
                    }
                }
            }

            MenuItemController item = new MenuItemController();
            CompositeRendererHigh r = new CompositeRendererHigh(item);
            item.setRenderer(r);
            item.setBitmaps(refSubmenuItem != null && refSubmenuItem.getBitmapIndices() != null
                    ? refSubmenuItem.getBitmapIndices() : SUBMENU_BITMAPS);
            r.setFonts(refSubmenuItem != null && refSubmenuItem.getRenderer() instanceof AbstractRendererHigh
                    && ((AbstractRendererHigh) refSubmenuItem.getRenderer()).getFonts() != null
                    ? ((AbstractRendererHigh) refSubmenuItem.getRenderer()).getFonts()
                    : FontFactory.getFonts(0, terminal, this.getFramework()));
            item.setEvent(EVENT_ABOUT_CARPLAY);
            item.setLabelId(TEXT_TITLE);
            item.setGlassplateInsetsBottom(6);
            item.setGlassplateInsetsTop(7);
            item.setInternalID(INTERNAL_ID_OPT_CARPLAY);
            item.setType(MenuItemController.TYPE_SUBMENU);
            item.setWidgetID(1);

            if (refSubmenuItem != null) {
                int idx = menu.getChildren().indexOf(refSubmenuItem);
                menu.addWithPosition(item, idx + 1);
            } else {
                menu.add(item);
            }
            if (oldCarPlayItem != null) {
                menu.remove(oldCarPlayItem);
            }

            PropertyObject[] props = drawer.getPropertyObjects();
            if (props != null) {
                PropertyObject newProp = new PropertyObject(
                    item,
                    1,
                    -2,
                    -2,
                    new int[]{IDrawerContextConnectivity.CONTEXT_CONNECTIVITY_CONNECTIVITY},
                    null,
                    null,
                    null,
                    null
                );
                boolean replaced = false;
                PropertyObject[] updated = new PropertyObject[props.length];
                for (int i = 0; i < props.length; i++) {
                    if (oldCarPlayItem != null && props[i] != null && props[i].getWidget() == oldCarPlayItem) {
                        updated[i] = newProp;
                        replaced = true;
                    } else {
                        updated[i] = props[i];
                    }
                }
                if (!replaced) {
                    PropertyObject[] grown = new PropertyObject[props.length + 1];
                    System.arraycopy(updated, 0, grown, 0, updated.length);
                    grown[grown.length - 1] = newProp;
                    updated = grown;
                }
                drawer.setPropertyObjects(updated);
            }
        }

        private MenuItemController createCheckboxItem(int terminal, int modelId, int labelId,
                                                      int hintId, int internalId) {
            MenuItemController item = new MenuItemController();
            CompositeRendererHigh r = new CompositeRendererHigh(item);
            item.setRenderer(r);
            r.setFonts(FontFactory.getFonts(0, terminal, this.getFramework()));
            item.setModelID(modelId);
            item.setMapping(new int[][]{{0}, {1}});
            item.setLabelId(labelId);
            item.setInfolineTextIdEnabled(hintId);
            item.setHasInfolineDisclaimer(false);
            item.setGlassplateInsetsBottom(6);
            item.setGlassplateInsetsTop(7);
            item.setInternalID(internalId);
            item.setType(MenuItemController.TYPE_CHECKBOX);
            item.setWidgetID(1);
            return item;
        }

        private MenuItemController createComboItem(int terminal, int modelId, int labelId,
                                                   int[] choiceTextIds, int hintId, int internalId) {
            MenuItemController item = new MenuItemController();
            CompositeRendererHigh r = new CompositeRendererHigh(item);
            item.setRenderer(r);
            item.setBitmaps(COMBO_BITMAPS);
            r.setFonts(FontFactory.getFonts(3, terminal, this.getFramework()));
            item.setModelID(modelId);
            item.setLabelId(labelId);
            item.setTextIds(choiceTextIds);
            item.setInfolineTextIdEnabled(hintId);
            item.setHasInfolineDisclaimer(false);
            item.setGlassplateInsetsBottom(6);
            item.setGlassplateInsetsTop(7);
            item.setInternalID(internalId);
            item.setType(MenuItemController.TYPE_COMBO_BOX);
            item.setWidgetID(1);
            return item;
        }

        private MenuItemController createSectionHeaderItem(int terminal, int labelId,
                                                           int internalId, boolean addTopGap) {
            MenuItemController item = new MenuItemController();
            CompositeRendererHigh r = new CompositeRendererHigh(item);
            item.setRenderer(r);
            r.setFonts(FontFactory.getFonts(1, terminal, this.getFramework()));
            item.setLabelId(labelId);
            item.setHasInfolineDisclaimer(false);
            item.setGlassplateInsetsTop(addTopGap ? 14 : 4);
            item.setGlassplateInsetsBottom(2);
            if (addTopGap) {
                item.topGap = 16;
            }
            item.setFocusable(false);
            item.setEnabled(false);
            item.setInternalID(internalId);
            item.setType(MenuItemController.TYPE_LABEL);
            item.setWidgetID(1);
            return item;
        }

        private void buildCarPlaySettingsScreen(Screen s, int terminal) {
            AbstractScreenWidget screen = (AbstractScreenWidget) s;
            updateScreenTitle(screen, TEXT_TITLE);

            Object mainArea = screen.getMainArea();
            if (!(mainArea instanceof AbstractWidgetController)) return;
            AbstractWidgetController mainCtrl = (AbstractWidgetController) mainArea;
            MenuController menu = null;
            for (int i = 0; i < mainCtrl.getChildrenSize(); i++) {
                if (mainCtrl.getChild(i) instanceof MenuController) {
                    menu = (MenuController) mainCtrl.getChild(i);
                    break;
                }
            }
            if (menu == null) return;

            // Remove stock static "About CarPlay" multiline text item
            List children = menu.getChildren();
            for (int i = children.size() - 1; i >= 0; i--) {
                Object c = children.get(i);
                if (c instanceof MultiLineMenuItemController || c instanceof MenuItemController) {
                    menu.remove((AbstractWidget) c);
                }
            }

            InfolineTimerController timer = menu.getInfolineTimer();
            if (timer != null) {
                timer.setStartTimerAutomatically(true);
            }
            InfolineController infoline = menu.getInfoline();
            if (infoline != null && infoline.getInfolineRenderer() != null) {
                infoline.getInfolineRenderer().setAutoWrap(StringUtility.WRAP_MODE_STANDARD);
            }

            int pos = 0;

            // --- Section 1: Connection ---
            menu.addWithPosition(createSectionHeaderItem(terminal, TEXT_SECTION_CONNECTION,
                INTERNAL_ID_SEC_CONNECTION, false), pos++);

            MenuItemController wirelessItem = createCheckboxItem(terminal, MODEL_WIRELESS_CARPLAY,
                TEXT_WIRELESS_CARPLAY, TEXT_WIRELESS_CARPLAY_HINT, INTERNAL_ID_WIRELESS_CARPLAY);
            registerScreenView(screen, MODEL_WIRELESS_CARPLAY, wirelessItem);
            menu.addWithPosition(wirelessItem, pos++);

            MenuItemController usbItem = createCheckboxItem(terminal, MODEL_USB_CARPLAY,
                TEXT_USB_CARPLAY, TEXT_USB_CARPLAY_HINT, INTERNAL_ID_USB_CARPLAY);
            registerScreenView(screen, MODEL_USB_CARPLAY, usbItem);
            menu.addWithPosition(usbItem, pos++);

            MenuItemController autoItem = createCheckboxItem(terminal, MODEL_AUTO_CONNECT,
                TEXT_AUTO_CONNECT, TEXT_AUTO_CONNECT_HINT, INTERNAL_ID_AUTO_CONNECT);
            registerScreenView(screen, MODEL_AUTO_CONNECT, autoItem);
            menu.addWithPosition(autoItem, pos++);

            MenuItemController btGuardItem = createCheckboxItem(terminal, MODEL_BT_CARPLAY_GUARD,
                TEXT_BT_CARPLAY_GUARD, TEXT_BT_CARPLAY_GUARD_HINT, INTERNAL_ID_BT_CARPLAY_GUARD);
            registerScreenView(screen, MODEL_BT_CARPLAY_GUARD, btGuardItem);
            menu.addWithPosition(btGuardItem, pos++);

            // --- Section 2: Audio ---
            // Always retain the audio rows and their persisted values. Availability
            // only controls native enabled state, never the screen's widget tree.
            menu.addWithPosition(createSectionHeaderItem(terminal, TEXT_SECTION_AUDIO,
                INTERNAL_ID_SEC_AUDIO, true), pos++);

            MenuItemController spatialItem = createCheckboxItem(terminal, MODEL_SPATIAL,
                TEXT_SPATIAL, TEXT_SPATIAL_HINT, INTERNAL_ID_SPATIAL);
            spatialItem.setEnabled(false);
            registerScreenView(screen, MODEL_SPATIAL, spatialItem);
            menu.addWithPosition(spatialItem, pos++);
            spatialMenuItem = spatialItem;

            MenuItemController upmixItem = createComboItem(terminal, MODEL_UPMIX,
                TEXT_UPMIX, new int[]{TEXT_UPMIX_OFF, TEXT_UPMIX_NORMAL, TEXT_UPMIX_INTENSE},
                TEXT_UPMIX_HINT, INTERNAL_ID_UPMIX);
            upmixItem.setEnabled(false);
            registerScreenView(screen, MODEL_UPMIX, upmixItem);
            menu.addWithPosition(upmixItem, pos++);
            upmixMenuItem = upmixItem;

            // --- Section 3: Cluster & Navigation ---
            menu.addWithPosition(createSectionHeaderItem(terminal, TEXT_SECTION_CLUSTER,
                INTERNAL_ID_SEC_CLUSTER, true), pos++);

            MenuItemController altScreenItem = createCheckboxItem(terminal, MODEL_ALTSCREEN,
                TEXT_ALTSCREEN, TEXT_ALTSCREEN_HINT, INTERNAL_ID_ALTSCREEN);
            registerScreenView(screen, MODEL_ALTSCREEN, altScreenItem);
            menu.addWithPosition(altScreenItem, pos++);

            MenuItemController altLayoutItem = createComboItem(terminal, MODEL_ALT_LAYOUT,
                TEXT_ALT_LAYOUT, new int[]{TEXT_ALT_LAYOUT_LEFT, TEXT_ALT_LAYOUT_CENTER, TEXT_ALT_LAYOUT_RIGHT},
                TEXT_ALT_LAYOUT_HINT, INTERNAL_ID_ALT_LAYOUT);
            registerScreenView(screen, MODEL_ALT_LAYOUT, altLayoutItem);
            menu.addWithPosition(altLayoutItem, pos++);
            altLayoutMenuItem = altLayoutItem;

            MenuItemController rgiEnabledItem = createCheckboxItem(terminal, MODEL_RGI_ENABLED,
                TEXT_RGI_ENABLED, TEXT_RGI_ENABLED_HINT, INTERNAL_ID_RGI_ENABLED);
            registerScreenView(screen, MODEL_RGI_ENABLED, rgiEnabledItem);
            menu.addWithPosition(rgiEnabledItem, pos++);

            MenuItemController altUrlItem = createComboItem(terminal, MODEL_ALT_URL,
                TEXT_ALT_URL, new int[]{TEXT_ALT_URL_MAP_WHEN_RGI, TEXT_ALT_URL_CARDS_ALWAYS},
                TEXT_ALT_URL_HINT, INTERNAL_ID_ALT_URL);
            registerScreenView(screen, MODEL_ALT_URL, altUrlItem);
            menu.addWithPosition(altUrlItem, pos++);
            altUrlMenuItem = altUrlItem;

            MenuItemController rgiFarItem = createComboItem(terminal, MODEL_RGI_FAR,
                TEXT_RGI_FAR, new int[]{TEXT_RGI_FAR_NEXT, TEXT_RGI_FAR_STRAIGHT},
                TEXT_RGI_FAR_HINT, INTERNAL_ID_RGI_FAR);
            registerScreenView(screen, MODEL_RGI_FAR, rgiFarItem);
            menu.addWithPosition(rgiFarItem, pos++);
            rgiFarMenuItem = rgiFarItem;

            // --- Section 4: Controls ---
            menu.addWithPosition(createSectionHeaderItem(terminal, TEXT_SECTION_CONTROLS,
                INTERNAL_ID_SEC_CONTROLS, true), pos++);

            if (CarPlayApp.TOUCH_CURSOR_ENABLED) {
                MenuItemController touchpadModeItem = createComboItem(terminal, MODEL_TOUCHPAD_MODE,
                    TEXT_TOUCHPAD_MODE, new int[]{TEXT_TOUCHPAD_MODE_CURSOR, TEXT_TOUCHPAD_MODE_DPAD},
                    TEXT_TOUCHPAD_MODE_HINT, INTERNAL_ID_TOUCHPAD_MODE);
                registerScreenView(screen, MODEL_TOUCHPAD_MODE, touchpadModeItem);
                menu.addWithPosition(touchpadModeItem, pos++);

                MenuItemController cursorMagnetItem = createCheckboxItem(terminal, MODEL_CURSOR_MAGNET,
                    TEXT_CURSOR_MAGNET, TEXT_CURSOR_MAGNET_HINT, INTERNAL_ID_CURSOR_MAGNET);
                registerScreenView(screen, MODEL_CURSOR_MAGNET, cursorMagnetItem);
                menu.addWithPosition(cursorMagnetItem, pos++);
                cursorMagnetMenuItem = cursorMagnetItem;
            }

            MenuItemController consoleKeysItem = createCheckboxItem(terminal, MODEL_CONSOLE_KEYS,
                TEXT_CONSOLE_KEYS, TEXT_CONSOLE_KEYS_HINT, INTERNAL_ID_CONSOLE_KEYS);
            registerScreenView(screen, MODEL_CONSOLE_KEYS, consoleKeysItem);
            menu.addWithPosition(consoleKeysItem, pos++);

            syncAudioRowsEnabledState();
            syncMenuEnabledStates();
        }

        private static void updateScreenTitle(AbstractScreenWidget screen, int titleTextId) {
            for (int i = 0; i < screen.getChildrenSize(); i++) {
                AbstractWidget child = screen.getChild(i);
                if (child.getRole() == 2 && child instanceof AbstractWidgetController) {
                    AbstractWidgetController titleArea = (AbstractWidgetController) child;
                    if (titleArea.getChildrenSize() > 0
                            && titleArea.getChild(0) instanceof AbstractWidgetController) {
                        AbstractWidgetController titleBar = (AbstractWidgetController) titleArea.getChild(0);
                        for (int j = 0; j < titleBar.getChildrenSize(); j++) {
                            AbstractWidget w = titleBar.getChild(j);
                            if (w instanceof LabelController && w.getRole() == 0) {
                                ((LabelController) w).setTextIds(new int[]{titleTextId});
                                return;
                            }
                        }
                    }
                }
            }
        }

        private static void registerScreenView(AbstractScreenWidget screen, int modelId, HMIView item) {
            int[] ids = screen.getViewIDs();
            if (ids == null) ids = new int[0];
            HMIView[][] views = new HMIView[ids.length + 1][];
            int[] nids = new int[ids.length + 1];
            int o = 0;
            boolean placed = false;
            for (int k = 0; k < ids.length; k++) {
                if (!placed && ids[k] > modelId) {
                    nids[o] = modelId;
                    views[o++] = new HMIView[]{item};
                    placed = true;
                }
                nids[o] = ids[k];
                views[o++] = screen.findViews(ids[k]);
            }
            if (!placed) {
                nids[o] = modelId;
                views[o] = new HMIView[]{item};
            }
            screen.setViews(nids, views);
        }
    }
}
